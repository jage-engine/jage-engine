// `jage new` and project.new: a project from the engine's template (manual 39).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/post.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/markup.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

jage::test::TempDir scratch(const char* tag) {
    return jage::test::TempDir(tag, false);
}
std::string text_of(const std::string& file) {
    std::string text;
    JAGE_CHECK(p::read_text(file, text));
    return text;
}
bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }
}  // namespace

// the template's files carry the project's name, the C# project files and the asset manifest are there, and nothing that exists is overwritten
JAGE_TEST(new_project, the_template_makes_a_named_project_and_overwrites_nothing) {
    const jage::test::TempDir root_dir = scratch("template");
    const std::string& root = root_dir.path();
    const std::string orbit = p::join(root, "Orbit");
    std::string error;
    JAGE_CHECK(ed::new_project(orbit, "Orbit", "game", error));
    JAGE_CHECK(error.empty());
    const std::string project = text_of(p::join(orbit, "project.json")), game = text_of(p::join(orbit, "source/Game.cs"));
    JAGE_CHECK(has(project, "\"name\": \"Orbit\"") && has(project, "\"product_name\": \"Orbit\"") && has(project, "\"version\": \"1.0.0\"") && has(game, "namespace Orbit") && has(game, "typeof(Orbit.Game)"));
    for (const char* f : {"project.json", "AGENTS.md", "source/Game.cs", "tests/SpinTests.cs", "assets/ui/hud.xml"}) JAGE_CHECK(!has(text_of(p::join(orbit, f)), "__NAME__"));
    for (const char* f : {".gitignore", "Directory.Build.props", "source/Orbit.csproj", "tests/Orbit.Tests.csproj", "scenes/main/scene.json", "assets/input/controls.actions.json", "assets/volumes/default.volume.json", "assets/materials/default-sky.skybox.json"}) JAGE_CHECK(p::exists(p::join(orbit, f)));
    JAGE_CHECK(has(text_of(p::join(orbit, "assets.manifest.json")), "ui/hud.xml") && has(text_of(p::join(orbit, "tests/Orbit.Tests.csproj")), "../source/Orbit.csproj"));
    JAGE_CHECK(!jage::core::current_engine_pin().present || has(project, "\"commit\": \"" + std::string(jage::core::build_commit()) + "\""));
    // the refusals: a folder with a project, a name that cannot be an assembly's, a template the engine does not have
    JAGE_CHECK(!ed::new_project(orbit, "Orbit", "game", error) && has(error, "a project exists"));
    JAGE_CHECK(!ed::new_project(p::join(root, "Bad"), "2 fast", "game", error) && has(error, "letters, digits and underscores") && !p::exists(p::join(root, "Bad")));
    JAGE_CHECK(!ed::new_project(p::join(root, "None"), "None", "racing", error) && has(error, "no project template racing") && !p::exists(p::join(root, "None")));
    // a file of a repository made first stays, and the command writes nothing beside it
    const std::string kept = p::join(root, "Kept");
    JAGE_CHECK(p::create_directories(kept) && p::write_text(p::join(kept, "AGENTS.md"), "mine\n"));
    JAGE_CHECK(!ed::new_project(kept, "Kept", "game", error) && error.starts_with("exists: ") && text_of(p::join(kept, "AGENTS.md")) == "mine\n" && !p::exists(p::join(kept, "project.json")));
    // Bug: files a broken-off listing did not name were taken for the command's own, and a failure removed them
    const std::string own = p::join(root, "Own");
    JAGE_CHECK(p::create_directories(own) && p::write_text(p::join(own, "notes.txt"), "mine\n") && p::write_text(p::join(own, "plan.txt"), "mine\n"));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/Own"); });
    const bool cut = ed::new_project(own, "Own", "game", error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!cut && has(error, "to its end, so nothing was written into it") && p::exists(p::join(own, "notes.txt")) && p::exists(p::join(own, "plan.txt")) && !p::exists(p::join(own, "project.json")));
    (void)p::remove_directory(root);
}

// Bug: one folder that nobody may read, as the root of a volume has, refused the whole folder for good, and the message named the root.
JAGE_TEST(new_project, a_folder_inside_that_cannot_be_read_stays_as_it_is_and_refuses_nothing) {
    const jage::test::TempDir root_dir = scratch("closed");
    const std::string own = p::join(root_dir.path(), "Own"), closed = p::join(own, "closed"), blocked = p::join(own, "source");
    const auto untouched = [&] { return text_of(p::join(closed, "a.txt")) == "mine" && text_of(p::join(closed, "b.txt")) == "mine"; };
    JAGE_CHECK(p::create_directories(closed) && p::write_text(p::join(closed, "a.txt"), "mine") && p::write_text(p::join(closed, "b.txt"), "mine") && p::write_text(blocked, "mine"));
    // the first look breaks off and the one that takes back what was written does not: what only the second one names was there before
    static int looks = 0;
    looks = 0;
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/Own/closed") && ++looks == 1; });
    std::string error;
    const bool in_the_way = ed::new_project(own, "Own", "game", error);
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(!in_the_way && looks == 2 && has(error, blocked) && untouched() && text_of(blocked) == "mine" && !p::exists(p::join(own, "project.json")));
    JAGE_CHECK(p::remove_file(blocked));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/Own/closed"); });
    const bool made = ed::new_project(own, "Own", "game", error);
    p::detail::set_listing_fault(nullptr);
    if (!made) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made && untouched() && p::exists(p::join(own, "project.json")));
}

JAGE_TEST(new_project, editor_permission_follows_the_template_and_the_folder_choice) {
    const auto root = scratch("template-choice");
    const auto check = [&](const char* name, const std::string& from, bool existing, bool declined, bool expected) {
        const auto folder = p::join(root.path(), name);
        std::string error;
        if (existing || declined) JAGE_CHECK(p::create_directories(p::join(folder, "editor")));
        if (existing) JAGE_CHECK(p::write_text(p::join(folder, "editor/Tools.cs"), "class Tools {}"));
        if (declined) JAGE_CHECK(ed::Session::remember_extensions(folder, false));
        JAGE_CHECK(ed::new_project(folder, name, from, error));
        if (!existing) JAGE_CHECK(p::create_directories(p::join(folder, "editor")) && p::write_text(p::join(folder, "editor/Tools.cs"), "class Tools {}"));
        int asked = 0;
        ed::Session session;
        session.ask_extensions = [&](const std::string&) { ++asked; return false; };
        JAGE_CHECK(session.open_project(folder, error) && session.extensions_allowed() == expected);
        JAGE_CHECK(asked == (declined || expected ? 0 : 1));
        session.shutdown();
    };
    check("Fresh", "empty", false, false, true);
    check("Named", "game", false, false, true);
    check("Existing", "empty", true, false, false);
    check("Declined", "empty", false, true, false);
    check("Folder", p::join(JAGE_REPO_ROOT, "templates/game"), false, false, false);
}

// two new games of one name are the same files but for project.json's own id: the template's manifest gives its sources their ids
JAGE_TEST(new_project, two_new_games_are_the_same_files_with_the_templates_ids) {
    const jage::test::TempDir root_dir = scratch("same");
    const std::string& root = root_dir.path();
    const std::string a = p::join(root, "a/Same"), b = p::join(root, "b/Same");
    std::string error;
    JAGE_CHECK(ed::new_project(a, "Same", "game", error) && ed::new_project(b, "Same", "game", error));
    std::vector<std::string> files_a, files_b;
    const auto walk = [](const auto& self, const std::string& dir, const std::string& rel, std::vector<std::string>& out) -> void {
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(dir, entries));
        for (const p::FileInfo& e : entries) {
            const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
            if (r == "cache") continue;
            if (e.directory) self(self, p::join(dir, e.name), r, out);
            else out.push_back(r);
        }
    };
    walk(walk, a, "", files_a);
    walk(walk, b, "", files_b);
    JAGE_CHECK(files_a == files_b && !files_a.empty());
    for (const std::string& f : files_a) {
        std::vector<std::uint8_t> x, y;
        JAGE_CHECK(p::read_file(p::join(a, f), x) && p::read_file(p::join(b, f), y));
        if (f == "project.json") continue;
        if (x != y) std::printf("    %s differs between two new games\n", f.c_str());
        JAGE_CHECK(x == y);
    }
    // project.json differs in the project's own id alone, a new one for each game
    j::Value pa, pb;
    j::ParseError id_error;
    JAGE_CHECK(j::parse(text_of(p::join(a, "project.json")), pa, id_error) && j::parse(text_of(p::join(b, "project.json")), pb, id_error));
    const j::Value* ia = pa.find("id");
    const j::Value* ib = pb.find("id");
    JAGE_CHECK(ia != nullptr && ib != nullptr && ia->as_string().size() == 32 && ib->as_string().size() == 32 && ia->as_string() != ib->as_string());
    pa.erase("id");
    pb.erase("id");
    JAGE_CHECK(j::write(pa) == j::write(pb));
    const std::string manifest = text_of(p::join(a, "assets.manifest.json"));
    std::string shipped;
    JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "templates/game/assets.manifest.json"), shipped) && manifest == shipped);
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(manifest, doc, perr) && doc.find("entries") != nullptr && !doc.find("entries")->as_array().empty());
    std::set<std::string> paths, ids;
    for (const std::string& file : files_a)
        if (file.starts_with("assets/") && !file.ends_with("/model.settings.json")) paths.insert(file.substr(7));  // the models' settings file is no asset
    if (const auto* entries = doc.find("entries")) {
        for (const auto& entry : entries->as_array()) {
            const auto* path = entry.find("path");
            const auto* id = entry.find("id");
            JAGE_CHECK(path && paths.erase(path->as_string()) == 1);
            JAGE_CHECK(id && !id->as_string().empty() && ids.insert(id->as_string()).second);
        }
    }
    JAGE_CHECK(paths.empty());
    (void)p::remove_directory(root);
}

JAGE_TEST(new_project, the_editor_enables_the_framework_and_keeps_the_template_assets) {
    const jage::test::TempDir root = scratch("menus");
    const auto editor = p::join(root.path(), "editor");
    ed::Session session;
    session.autosave_enabled = false;
    j::Object args{{"folder", editor}, {"name", "Orbit"}, {"framework", true}};
    JAGE_CHECK(session.run("project.new", j::Value(std::move(args))).ok);
    JAGE_CHECK(has(text_of(p::join(editor, "project.json")), "\"framework\": true"));
    JAGE_CHECK(has(text_of(p::join(editor, "assets/ui/menus/main.xml")), "Orbit"));
    JAGE_CHECK(has(text_of(p::join(editor, "source/Menus.cs")), "namespace Orbit"));
    const auto manifest = text_of(p::join(editor, "assets.manifest.json"));
    JAGE_CHECK(has(manifest, "ui/hud.xml") && has(manifest, "ui/menus/pause.xml"));
    session.shutdown();
}

// project.new without a name takes a folder of any name, cleaned to what an assembly can be called; a name the caller gives is held to the rule
JAGE_TEST(new_project, a_folder_of_any_name_names_its_project) {
    const jage::test::TempDir root_dir = scratch("folder");
    const std::string& root = root_dir.path();
    const std::string folder = p::join(root, "my-game 2.d");
    ed::Session s;
    s.autosave_enabled = false;
    j::Object args;
    args.emplace_back("folder", j::Value(folder));
    JAGE_CHECK(s.run("project.new", j::Value(std::move(args))).ok);
    JAGE_CHECK(s.project() != nullptr && s.project()->name() == "mygame2.d");
    JAGE_CHECK(p::exists(p::join(folder, "source/mygame2.d.csproj")) && has(text_of(p::join(folder, "source/Game.cs")), "namespace mygame2.d"));
    j::Object given;
    given.emplace_back("folder", j::Value(p::join(root, "Other")));
    given.emplace_back("name", j::Value("my-game"));
    JAGE_CHECK(!s.run("project.new", j::Value(std::move(given))).ok && !p::exists(p::join(root, "Other")));
    // the empty template is the bare project, named the same way
    j::Object bare;
    bare.emplace_back("folder", j::Value(p::join(root, "42")));
    bare.emplace_back("template", j::Value("empty"));
    JAGE_CHECK(s.run("project.new", j::Value(std::move(bare))).ok && s.project()->name() == "Game" && !p::exists(p::join(root, "42/AGENTS.md")));
    s.shutdown();
    (void)p::remove_directory(root);
}

// Bug: the headline and the credits of a new game showed the code's name, so a person who typed "Käfer" read "Kfer"
JAGE_TEST(new_project, a_title_stands_as_typed_where_a_person_reads_it_and_the_code_keeps_its_own_name) {
    const jage::test::TempDir root = scratch("title");
    const auto member = [](const std::string& file, std::initializer_list<const char*> path) {
        j::Value document;
        j::ParseError wrong;
        JAGE_CHECK(j::parse(text_of(file), document, wrong));
        const j::Value* at = &document;
        for (const char* key : path) at = at != nullptr ? at->find(key) : nullptr;
        return at != nullptr && at->type() == j::Type::String ? at->as_string() : std::string("<none>");
    };
    const auto label = [](const std::string& title) { return "text=\"" + jage::ui::escape_markup(title) + "\""; };
    for (const auto& [typed, code] : {std::pair<const char*, const char*>{"K\xc3\xa4" "fer", "Kfer"}, {"2D Test", "DTest"}, {"My Game!", "MyGame"}, {"Pferde & Ponys", "PferdePonys"}}) {
        const std::string title = typed, app = p::join(root.path(), title);
        std::string error;
        const bool made = ed::new_project(app, "", "2d", error);
        if (!made) std::printf("    %s: %s\n", typed, error.c_str());
        JAGE_CHECK(made);
        if (!made) continue;
        JAGE_CHECK(member(p::join(app, "project.json"), {"name"}) == code && member(p::join(app, "project.json"), {"settings", "player", "product_name"}) == title);
        JAGE_CHECK(has(text_of(p::join(app, "assets/ui/hud.xml")), label(title)) && member(p::join(app, "assets/ui/credits.json"), {"title"}) == title);
        JAGE_CHECK(has(text_of(p::join(app, "AGENTS.md")), "# " + title + " - agent guide") && has(text_of(p::join(app, "source/Game.cs")), "namespace " + std::string(code)));
    }
    // a quote, which only Windows refuses in a folder's name, ends no text of the project's files
#ifdef _WIN32
    const std::string title = "Pferde & Ponys", quoted = title;
#else
    const std::string title = "Pferde & \"Ponys\"", quoted = "Pferde & \\\"Ponys\\\"";
#endif
    const std::string party = p::join(root.path(), "coop/" + title), menus = p::join(root.path(), "menus/" + title);
    std::string error;
    JAGE_CHECK(ed::new_project(party, "", "coop", error) && ed::new_project(menus, "", "empty", error, true));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(member(p::join(party, "project.json"), {"settings", "player", "usage", "microphone"}).starts_with(title + " sends your voice"));
    JAGE_CHECK(has(text_of(p::join(party, "source/Party.cs")), ": \"" + quoted + "\";") && has(text_of(p::join(party, "assets/ui/menus/main.xml")), label(title)));
    for (const char* file : {"assets/ui/menus/main.xml", "assets/ui/menus/loading.xml"}) JAGE_CHECK(has(text_of(p::join(menus, file)), label(title)));
    JAGE_CHECK(member(p::join(menus, "assets/ui/credits.json"), {"title"}) == title && has(text_of(p::join(menus, "source/Menus.cs")), "namespace PferdePonys"));
}

// a call that fails partway takes back what it wrote: the folder is as it was, and the next try is not refused
JAGE_TEST(new_project, a_failed_call_leaves_the_folder_as_it_was) {
    const jage::test::TempDir root_dir = scratch("half");
    const std::string& root = root_dir.path();
    const std::string half = p::join(root, "Half");
    // a file where the template wants a folder: the files sorted before it are written first, then the write fails
    JAGE_CHECK(p::create_directories(half) && p::write_text(p::join(half, "scenes"), "a file\n") && p::write_text(p::join(half, "README.md"), "mine\n"));
    std::string error;
    JAGE_CHECK(!ed::new_project(half, "Half", "game", error) && has(error, "cannot write"));
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(half, left) && left.size() == 2 && left[0].name == "README.md" && left[1].name == "scenes");
    JAGE_CHECK(p::remove_file(p::join(half, "scenes")) && ed::new_project(half, "Half", "game", error));
    JAGE_CHECK(text_of(p::join(half, "README.md")) == "mine\n" && p::exists(p::join(half, "scenes/main/scene.json")));
    // a folder the call made itself is gone with it
    JAGE_CHECK(!ed::new_project(p::join(root, "Gone"), "Gone", "racing", error) && !p::exists(p::join(root, "Gone")));
    (void)p::remove_directory(root);
}

// `jage new` prints its JSON, or a refusal's sentence as the last line of stdout (manual 02, "The tool contract")
JAGE_TEST(new_project, the_command_prints_its_result_alone_and_a_refusal_as_the_last_line_of_stdout) {
    const jage::test::TempDir root_dir = scratch("cli");
    const std::string& root = root_dir.path();
    const std::string bad = p::join(root, "Bad"), good = p::join(root, "Cli");
    p::ProcessResult r;
    const std::string_view refused[] = {"new", "2 fast", "--folder", bad};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, refused, r));
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "letters, digits and underscores") && r.stdout_text.ends_with("\n") && r.stdout_text.find('\n') + 1 == r.stdout_text.size());
    const std::string_view unknown[] = {"new", "Cli", "--folder", good, "--nope"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, unknown, r));
    JAGE_CHECK(r.exit_code == 2 && has(r.stdout_text, "unknown argument --nope") && !p::exists(good));
    const std::string_view made[] = {"new", "Cli", "--folder", good};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, made, r) && r.exit_code == 0);
    j::Value v;
    j::ParseError parse_error;
    JAGE_CHECK(j::parse(r.stdout_text, v, parse_error) && v.find("name") != nullptr && v.find("name")->as_string() == "Cli" && p::exists(p::join(good, "project.json")));
    (void)p::remove_directory(root);
}

// the templates are the folders with a descriptor and a project file, and the built-in empty, by order; project-repo is no template
JAGE_TEST(new_project, the_templates_are_the_descriptor_folders_and_the_built_in_empty) {
    const std::vector<ed::ProjectTemplate> all = ed::project_templates();
    JAGE_CHECK(all.size() >= 2);
    for (std::size_t i = 1; i < all.size(); ++i) JAGE_CHECK(all[i - 1].order < all[i].order || (all[i - 1].order == all[i].order && all[i - 1].id < all[i].id));
    const ed::ProjectTemplate *game = nullptr, *empty = nullptr;
    for (const ed::ProjectTemplate& t : all) {
        JAGE_CHECK(t.id != "project-repo");
        if (t.id == "game") game = &t;
        if (t.id == "empty") empty = &t;
        if (!t.builtin) JAGE_CHECK(p::exists(t.thumbnail) && p::exists(p::join(t.folder, "tests/play.input.json")) && p::exists(p::join(t.folder, "tests/play.expect.txt")));
    }
    JAGE_CHECK(game != nullptr && empty != nullptr);
    JAGE_CHECK(!game->builtin && game->title == "3D game" && game->order == 10 && game->has_camera && std::fabs(game->camera.pitch + 0.22689280f) < 1e-5f && game->camera.fov == 50.0f);
    JAGE_CHECK(empty->builtin && empty->folder.empty() && empty->thumbnail.empty());
}

// Bug: the first Play of an empty project was black, its scene had no camera
JAGE_TEST(new_project, the_empty_project_starts_with_a_camera_and_a_sun) {
    const jage::test::TempDir root_dir = scratch("empty");
    const std::string bare = p::join(root_dir.path(), "Bare");
    std::string error;
    JAGE_CHECK(ed::new_project(bare, "Bare", "empty", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(bare, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const jage::scene::Document& doc = *s.active()->doc;
    const jage::scene::Entity *camera = doc.find_name("Camera"), *sun = doc.find_name("Sun");
    JAGE_CHECK(doc.all().size() == 2 && camera != nullptr && camera->components.contains("Camera") && camera->components.contains("Transform"));
    JAGE_CHECK(sun != nullptr && sun->components.contains("Light") && sun->components.contains("Transform"));
    s.shutdown();
    // a file of its scene that is there already is found before anything is written
    const std::string taken = p::join(root_dir.path(), "Taken");
    JAGE_CHECK(p::create_directories(p::join(taken, "scenes/main/objects")) && p::write_text(p::join(taken, "scenes/main/objects/aaaaab.json"), "mine\n"));
    JAGE_CHECK(!ed::check_new_project(taken, "Taken", "empty").ok && !p::exists(p::join(taken, "project.json")));
}

// 2d: a painted tile platformer on TileLayer2D, CharacterMotor + Body2D, Camera2D, Light2D + Occluder2D, AudioSource, HUD and tour steps (manual 39, "Template 2d")
JAGE_TEST(new_project, the_2d_template_is_an_orthographic_sprite_platformer) {
    const ed::ProjectTemplate* tpl = nullptr;
    const std::vector<ed::ProjectTemplate> all = ed::project_templates();
    for (const ed::ProjectTemplate& t : all) if (t.id == "2d") tpl = &t;
    JAGE_CHECK(tpl != nullptr);
    if (tpl == nullptr) return;
    const std::vector<std::string> want_tags{"2D", "C#"};
    JAGE_CHECK(!tpl->builtin && tpl->title == "2D platformer" && tpl->order == 15 && tpl->tags == want_tags &&
               tpl->platforms.empty() && tpl->tour.size() == 2);
    const jage::test::TempDir root_dir = scratch("2d");
    const std::string app = p::join(root_dir.path(), "Hop");
    std::string error;
    JAGE_CHECK(ed::new_project(app, "Hop", "2d", error));
    j::Value project, manifest, cam_doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text_of(p::join(app, "project.json")), project, perr));
    JAGE_CHECK(j::parse(text_of(p::join(app, "assets.manifest.json")), manifest, perr));
    JAGE_CHECK(j::parse(text_of(p::join(app, "scenes/main/objects/aaaaab.json")), cam_doc, perr));
    const j::Value* cam_parts = cam_doc.find("components");
    const j::Value* cam = cam_parts != nullptr ? cam_parts->find("Camera") : nullptr;
    const j::Value* cam2d = cam_parts != nullptr ? cam_parts->find("Camera2D") : nullptr;
    JAGE_CHECK(cam != nullptr && cam->find("orthographic") != nullptr && cam->find("orthographic")->as_bool() &&
               cam->find("clear_flags") != nullptr && cam->find("clear_flags")->as_string() == "SolidColor" &&
               cam->find("post_processing") != nullptr && !cam->find("post_processing")->as_bool());
    JAGE_CHECK(cam2d != nullptr && cam2d->find("reference_width") != nullptr && cam2d->find("reference_width")->as_int() == 320 &&
               cam2d->find("reference_height") != nullptr && cam2d->find("reference_height")->as_int() == 180 &&
               cam2d->find("target") != nullptr && cam2d->find("target")->as_string() == "aaaaaj");
    const j::Value* entries = manifest.find("entries");
    JAGE_CHECK(entries != nullptr && entries->type() == j::Type::Array);
    if (entries != nullptr && entries->type() == j::Type::Array) {
        std::vector<std::string> paths;
        for (const j::Value& e : entries->as_array()) if (const j::Value* path = e.find("path")) paths.push_back(path->as_string());
        for (const char* need : {"audio/pickup.wav", "sprites/hero.png", "sprites/platform.png", "sprites/pickup.png", "sprites/tiles.png",
                                 "tilesets/level.tileset.json", "materials/sprite.material.json", "input/controls.actions.json",
                                 "ui/hud.xml", "ui/hud.uss", "ui/credits.json", "ui/credits.xml", "ui/credits.uss"})
            JAGE_CHECK(std::find(paths.begin(), paths.end(), need) != paths.end());
    }
    // the editor's first view holds every tile and sprite of the room, in the Scene view of a 1440 x 900 window (840 x 495)
    const double high = static_cast<double>(tpl->camera.z * std::tan(tpl->camera.fov * 3.14159265f / 360.0f)), wide = high * 840.0 / 495.0;
    std::vector<p::FileInfo> objects;
    int sprites = 0, tile_layers = 0, lights_2d = 0, occluders_2d = 0, motors = 0;
    JAGE_CHECK(tpl->has_camera && !tpl->camera.orthographic && p::list_directory(p::join(app, "scenes/main/objects"), objects));
    JAGE_CHECK(8.0 < wide && 4.0 < high);
    std::function<void(const j::Value&, double, double)> walk = [&](const j::Value& node, double px, double py) {
        const j::Value* parts = node.find("components");
        double nx = px, ny = py;
        if (parts != nullptr) {
            if (const j::Value* tr = parts->find("Transform")) {
                if (const j::Value* pos = tr->find("position"); pos != nullptr && pos->type() == j::Type::Array && pos->as_array().size() >= 2) {
                    nx += pos->as_array()[0].as_double();
                    ny += pos->as_array()[1].as_double();
                }
            }
            if (const j::Value* sprite = parts->find("SpriteRenderer")) {
                ++sprites;
                const j::Array& size = sprite->find("size")->as_array();
                JAGE_CHECK(std::fabs(nx - static_cast<double>(tpl->camera.x)) + size[0].as_double() / 2 < wide &&
                           std::fabs(ny - static_cast<double>(tpl->camera.y)) + size[1].as_double() / 2 < high);
            }
            if (parts->find("TileLayer2D") != nullptr) ++tile_layers;
            if (parts->find("Light2D") != nullptr) ++lights_2d;
            if (parts->find("Occluder2D") != nullptr) ++occluders_2d;
            if (parts->find("CharacterMotor") != nullptr && parts->find("Body2D") != nullptr && parts->find("TileFocus2D") != nullptr && parts->find("AudioSource") != nullptr) ++motors;
        }
        if (const j::Value* kids = node.find("children"); kids != nullptr && kids->type() == j::Type::Array)
            for (const j::Value& k : kids->as_array()) walk(k, nx, ny);
    };
    for (const p::FileInfo& o : objects) {
        j::Value object;
        JAGE_CHECK(j::parse(text_of(p::join(app, "scenes/main/objects/" + o.name)), object, perr));
        walk(object, 0.0, 0.0);
    }
    JAGE_CHECK(sprites == 6 && tile_layers == 3 && lights_2d == 2 && occluders_2d == 1 && motors == 1);
    JAGE_CHECK(has(text_of(p::join(app, "source/Game.cs")), "namespace Hop") &&
               has(text_of(p::join(app, "tests/PlatformerTests.cs")), "namespace Hop.Tests"));
    (void)p::remove_directory(root_dir.path());
}

// An own picture put into a new 2D project comes in with the settings of the template's own sprites, in a 3D one as a texture.
JAGE_TEST(new_project, a_new_picture_in_a_2d_project_comes_in_as_the_templates_sprites_do) {
    jage::assets::Image img;
    img.width = 8; img.height = 8; img.pixels.assign(8u * 8u * 4u, 200u);
    for (const char* tpl : {"2d", "game"}) {
        const jage::test::TempDir root_dir = scratch(tpl);
        const std::string app = p::join(root_dir.path(), "Own");
        std::string error;
        JAGE_CHECK(ed::new_project(app, "Own", tpl, error) && p::create_directories(p::join(app, "assets/sprites")) && p::write_file(p::join(app, "assets/sprites/own.png"), jage::assets::encode_png(img)));
        jage::assets::Database db(app);
        JAGE_CHECK(db.open());
        db.scan();
        const auto manifest = db.manifest_snapshot();
        const jage::assets::ManifestEntry* own = manifest->find_path("sprites/own.png");
        const jage::assets::ManifestEntry* hero = manifest->find_path("sprites/hero.png");
        JAGE_CHECK(own != nullptr && (hero != nullptr) == (std::string_view(tpl) == "2d"));
        if (own == nullptr) return;
        std::printf("    %s: %s\n", tpl, j::write_line(own->settings).c_str());
        JAGE_CHECK(hero != nullptr ? j::write(own->settings) == j::write(hero->settings) : own->settings.find("sprite_mode") == nullptr);
    }
}

JAGE_TEST(new_project, an_external_portrait_template_creates_a_project_without_an_install) {
    const std::string source = p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait");
    const jage::test::TempDir root_dir = scratch("portrait");
    const std::string app = p::join(root_dir.path(), "Pocket");
    std::string error;
    ed::ProjectTemplate portrait;
    JAGE_CHECK(ed::read_template(source, portrait, error));
    JAGE_CHECK(!portrait.builtin && portrait.title == "Portrait screen" && portrait.order == 30 && portrait.platforms == std::vector<std::string>{"desktop"} && portrait.tour.size() == 2);
    JAGE_CHECK(!ed::check_new_project(app, "Pocket", "portrait").ok);
    JAGE_CHECK(ed::check_new_project(app, "Pocket", source).ok && !p::exists(app));
    JAGE_CHECK(ed::new_project(app, "Pocket", source, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(!p::exists(p::join(app, "template.json")) && !ed::check_new_project(app, "Pocket", source).ok);
    j::Value project, manifest;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text_of(p::join(app, "project.json")), project, perr) && j::parse(text_of(p::join(app, "assets.manifest.json")), manifest, perr));
    const j::Value* player = project.find("settings") != nullptr ? project.find("settings")->find("player") : nullptr;
    JAGE_CHECK(player != nullptr);
    if (player == nullptr) return;
    const auto member = [&](const char* name) { const j::Value* v = player->find(name); JAGE_CHECK(v != nullptr); return v != nullptr ? *v : j::Value(); };
    JAGE_CHECK(member("orientation").as_string() == "portrait" && member("keep_screen_on").as_bool());
    JAGE_CHECK(member("default_width").as_int() == 390 && member("default_height").as_int() == 844 && member("product_name").as_string() == "Pocket");
    const j::Value* entries = manifest.find("entries");
    JAGE_CHECK(entries != nullptr && entries->type() == j::Type::Array);
    if (entries == nullptr || entries->type() != j::Type::Array) return;
    std::vector<std::string> paths;
    for (const j::Value& e : entries->as_array()) if (const j::Value* path = e.find("path")) paths.push_back(path->as_string());
    for (const char* want : {"ui/home.xml", "ui/credits.xml", "ui/app.uss"})
        JAGE_CHECK(std::find(paths.begin(), paths.end(), want) != paths.end() && p::exists(p::join(p::join(app, "assets"), want)));
    JAGE_CHECK(has(text_of(p::join(app, "assets/ui/home.xml")), "text=\"Pocket\"") && has(text_of(p::join(app, "source/Game.cs")), "namespace Pocket"));
    ed::Session session;
    session.autosave_enabled = false;
    const auto editor = p::join(root_dir.path(), "Sample");
    j::Object args{{"folder", editor}, {"name", "Sample"}, {"template", source}};
    JAGE_CHECK(session.run("project.new", j::Value(std::move(args))).ok);
    JAGE_CHECK(has(text_of(p::join(editor, "assets/ui/home.xml")), "text=\"Sample\""));
    session.shutdown();
}

JAGE_TEST(new_project, a_template_folder_is_checked_before_copying_and_leaves_its_repository_behind) {
    const jage::test::TempDir root = scratch("folder");
    const auto source = p::join(root.path(), "templates with spaces/kit");
    const auto output = p::join(root.path(), "Output");
    JAGE_CHECK(p::create_directories(p::join(source, ".git")));
    JAGE_CHECK(p::write_text(p::join(source, ".git/config"), "private"));
    JAGE_CHECK(p::write_text(p::join(source, "project.json"), text_of(p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait/project.json"))));
    JAGE_CHECK(!ed::check_new_project(output, "Output", source).ok && !p::exists(output));
    JAGE_CHECK(p::write_text(p::join(source, "template.json"), R"({"format":"jage-template","version":1,"id":"kit","title":"Kit","description":"","order":1,"tags":[],"platforms":[]})"));
    JAGE_CHECK(p::create_directory_link(source, p::join(source, "loop")));
    JAGE_CHECK(!ed::check_new_project(output, "Output", source).ok && !p::exists(output));
    JAGE_CHECK(p::remove_link(p::join(source, "loop")));
    const auto allowed = p::join(p::resolved_path(root.path()), "projects");
    JAGE_CHECK(p::create_directories(allowed));
    const auto project = p::join(allowed, "FromFolder");
    {
        const p::ConfinementScope held({{allowed}, {}});
        JAGE_CHECK(!ed::check_new_project(project, "FromFolder", source).ok);
    }
    {
        const p::ConfinementScope held({{allowed}, {p::resolved_path(source)}});
        JAGE_CHECK(ed::check_new_project(project, "FromFolder", source).ok);
    }
    const std::string_view args[] = {"project", "new", "Output", "--folder", output, "--template", source};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 0);
    JAGE_CHECK(p::exists(p::join(output, "project.json")) && !p::exists(p::join(output, ".git")));
}

// Bug: a template folder somebody had opened in the editor passed its cache on, and with it the id by which a moved project finds its preferences.
JAGE_TEST(new_project, a_template_folder_that_was_opened_keeps_its_own_life_to_itself) {
    const jage::test::TempDir root = scratch("opened-template");
    const std::string source = p::join(root.path(), "portrait"), elsewhere = p::join(root.path(), "elsewhere");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait"), source, error));
    const auto open = [](const std::string& folder, const std::function<void(ed::Session&)>& look) {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.run("project.open", j::Value(j::Object{{"folder", j::Value(folder)}})).ok && s.has_project());
        if (s.has_project()) look(s);
        std::string why;
        JAGE_CHECK(s.save_preferences(why));
        s.shutdown();
    };
    open(source, [](ed::Session&) {});
    const std::string id = text_of(p::join(source, "cache/project-id.txt"));
    JAGE_CHECK(id.size() == 33 && jage::scripting::write_project_files(source, error));
    // the folders every project makes again stay behind, whatever they hold, and names like theirs elsewhere do not
    const auto put = [&](const char* rel) { JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(source, rel)))) && p::write_text(p::join(source, rel), "x")); };
    for (const char* rel : {"cache/recovery/documents/1/state.json", "source/bin/Game.dll", "source/obj/project.assets.json", "tools/bin/run.sh", "assets/data/builds/one.txt"}) put(rel);
    JAGE_CHECK(p::create_directories(elsewhere) && p::write_text(p::join(elsewhere, "app.txt"), "x") && p::create_directory_link(elsewhere, p::join(source, "builds")));
    const auto make = [&](const std::string& folder) {
        const bool made = ed::new_project(folder, "Harbour", source, error);
        if (!made) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(made);
        for (const char* rel : {"cache/project-id.txt", "cache/recovery", "builds", "source/bin", "source/obj"}) JAGE_CHECK(!p::exists(p::join(folder, rel)));
    };
    const std::string first = p::join(root.path(), "a/Harbour"), second = p::join(root.path(), "b/Harbour");
    make(first);
    for (const char* rel : {"tools/bin/run.sh", "assets/data/builds/one.txt"}) JAGE_CHECK(p::exists(p::join(first, rel)));
    // the second project does not take over what the first one of its name left
    open(first, [](ed::Session& s) { JAGE_CHECK(s.first_open()); });
    const std::string first_id = text_of(p::join(first, "cache/project-id.txt"));
    JAGE_CHECK(p::remove_directory(first));
    make(second);
    open(second, [](ed::Session& s) { JAGE_CHECK(s.first_open()); });
    const std::string second_id = text_of(p::join(second, "cache/project-id.txt"));
    JAGE_CHECK(first_id.size() == 33 && second_id.size() == 33 && first_id != id && second_id != id && first_id != second_id);
}

// coop: a framework template of its own menus, so --framework adds nothing and the listing says so (manual 39, "Template coop")
JAGE_TEST(new_project, the_coop_template_brings_its_menus_and_framework_adds_nothing) {
    const jage::test::TempDir root_dir = scratch("coop");
    p::ProcessResult r;
    j::Value v;
    j::ParseError perr;
    const std::string_view listing[] = {"project", "templates", "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, listing, r) && r.exit_code == 0 && j::parse(r.stdout_text, v, perr) && v.find("templates") != nullptr);
    std::string coop_folder;
    bool coop = false, game = false;
    for (const j::Value& t : v.find("templates")->as_array()) {
        const j::Value* framework = t.find("framework");
        if (t.find("id")->as_string() == "coop") { coop = framework != nullptr && framework->as_bool() && t.find("order")->as_int() == 20; coop_folder = t.find("folder")->as_string(); }
        if (t.find("id")->as_string() == "game") game = framework != nullptr && !framework->as_bool();
    }
    JAGE_CHECK(coop && game);
    for (const bool framework : {false, true}) {
        const std::string folder = p::join(root_dir.path(), framework ? "Menus" : "Plain");
        std::string error;
        JAGE_CHECK(ed::new_project(folder, "Crew", "coop", error, framework));
        if (!error.empty()) std::printf("    coop --framework %d: %s\n", framework ? 1 : 0, error.c_str());
        JAGE_CHECK(has(text_of(p::join(folder, "project.json")), "\"framework\": true") && has(text_of(p::join(folder, "assets/ui/menus/main.xml")), "Crew"));
        JAGE_CHECK(!p::exists(p::join(folder, "assets/ui/menus/starter.uss")) && !p::exists(p::join(folder, "assets/ui/menus/pause-button.xml")));
        JAGE_CHECK(!coop_folder.empty() && text_of(p::join(folder, "assets.manifest.json")) == text_of(p::join(coop_folder, "assets.manifest.json")));
        JAGE_CHECK(p::exists(p::join(folder, "source/Crew.csproj")) && has(text_of(p::join(folder, "source/Menus.cs")), "namespace Crew"));
    }
}

// a descriptor that does not hold is named with its reason, and a folder without both files is no template
JAGE_TEST(new_project, a_descriptor_that_does_not_hold_names_its_reason) {
    const jage::test::TempDir root_dir = scratch("descriptor");
    const std::string dir = p::join(root_dir.path(), "racing");
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "project.json"), "{}\n"));
    ed::ProjectTemplate t;
    std::string error;
    JAGE_CHECK(!ed::read_template(dir, t, error) && has(error, "holds no template.json and project.json"));
    const std::string good = R"({"format": "jage-template", "version": 1, "id": "racing", "title": "Racing", "order": 5, "description": "", "tags": ["3D"], "platforms": ["android"]})";
    JAGE_CHECK(p::write_text(p::join(dir, "template.json"), good) && ed::read_template(dir, t, error) && t.id == "racing" && t.platforms.size() == 1 && !t.has_camera && t.thumbnail.empty());
    const std::pair<std::string_view, std::string_view> bad[] = {
        {R"({"format": "jage-project", "version": 1})", "its format is not jage-template"},
        {R"({"format": "jage-template", "version": 2})", "its version is not 1"},
        {R"({"format": "jage-template", "version": 1, "id": "rally", "title": "R", "description": "", "order": 1, "tags": [], "platforms": []})", "its id rally is not its folder's name"},
        {R"({"format": "jage-template", "version": 1, "id": "racing", "title": "", "description": "", "order": 1, "tags": [], "platforms": []})", "its member title is no non-empty string"},
        {R"({"format": "jage-template", "version": 1, "id": "racing", "title": "R", "description": "", "order": 1, "tags": [3], "platforms": []})", "its member tags is no list of strings"},
        {R"({"format": "jage-template", "version": 1, "id": "racing", "title": "R", "description": "", "order": 1, "tags": [], "platforms": [], "editor_camera": {"x": 0}})", "its editor_camera has no number y"},
        {R"({"format": "jage-template", "version": 1, "id": "racing", "title": "R", "description": "", "order": 1, "tags": [], "platforms": [], "tour": [{"anchor": "game"}]})", "a step of its tour"},
    };
    for (const auto& [text, reason] : bad) {
        JAGE_CHECK(p::write_text(p::join(dir, "template.json"), text));
        JAGE_CHECK(!ed::read_template(dir, t, error) && has(error, reason) && has(error, "template.json: "));
    }
    // the listing leaves a folder whose descriptor does not hold out and keeps the others
    const std::string kart = p::join(root_dir.path(), "kart");
    JAGE_CHECK(p::create_directories(kart) && p::write_text(p::join(kart, "project.json"), "{}\n"));
    JAGE_CHECK(p::write_text(p::join(kart, "template.json"), R"({"format": "jage-template", "version": 1, "id": "kart", "title": "Kart", "order": 5, "description": "", "tags": [], "platforms": []})"));
    std::vector<std::string> ids;
    for (const ed::ProjectTemplate& listed : ed::project_templates(root_dir.path())) ids.push_back(listed.id);
    JAGE_CHECK((ids == std::vector<std::string>{"kart", "empty"}));
}

// every template makes its project without the descriptor and the thumbnail, refuses a bad name and a folder with a project
JAGE_TEST(new_project, every_template_makes_its_project_refuses_a_bad_name_and_an_existing_project) {
    const jage::test::TempDir root_dir = scratch("every");
    const std::string& root = root_dir.path();
    for (const ed::ProjectTemplate& t : ed::project_templates()) {
        const std::string folder = p::join(root, t.id);
        std::string error;
        const ed::NewProjectCheck unused = ed::check_new_project(folder, "Tpl", t.id);
        JAGE_CHECK(unused.ok && unused.error.empty() && unused.conflicts.empty() && !p::exists(folder));
        JAGE_CHECK(ed::new_project(folder, "Tpl", t.id, error));
        if (!error.empty()) std::printf("    template %s: %s\n", t.id.c_str(), error.c_str());
        JAGE_CHECK(p::exists(p::join(folder, "project.json")) && !p::exists(p::join(folder, "template.json")) && !p::exists(p::join(folder, "template.png")));
        JAGE_CHECK(has(text_of(p::join(folder, "project.json")), "\"name\": \"Tpl\""));
        if (!t.builtin) JAGE_CHECK(text_of(p::join(folder, "assets.manifest.json")) == text_of(p::join(t.folder, "assets.manifest.json")) && p::exists(p::join(folder, "tests/play.input.json")));
        const ed::NewProjectCheck taken = ed::check_new_project(folder, "Tpl", t.id);
        JAGE_CHECK(!taken.ok && has(taken.error, "a project exists") && !taken.conflicts.empty() && taken.conflicts.front() == ".gitignore");
        for (const char* ci : {".forgejo", ".gitea", ".github", "tools"}) JAGE_CHECK(!p::exists(p::join(folder, ci)));
        JAGE_CHECK(!ed::new_project(folder, "Tpl", t.id, error) && has(error, "a project exists"));
        const ed::NewProjectCheck named = ed::check_new_project(p::join(root, t.id + "-bad"), "2 fast", t.id);
        JAGE_CHECK(!named.ok && has(named.error, "letters, digits and underscores") && !ed::new_project(p::join(root, t.id + "-bad"), "2 fast", t.id, error) && !p::exists(p::join(root, t.id + "-bad")));
    }
    // a file of a repository made first is a conflict that --check names before anything is written
    const std::string kept = p::join(root, "Kept");
    JAGE_CHECK(p::create_directories(kept) && p::write_text(p::join(kept, "AGENTS.md"), "mine\n"));
    const ed::NewProjectCheck c = ed::check_new_project(kept, "Kept", "game");
    JAGE_CHECK(!c.ok && c.conflicts.size() == 1 && c.conflicts[0] == "AGENTS.md" && c.error == "exists: " + p::join(kept, "AGENTS.md"));
    // empty keeps a .gitignore it finds: a conflict, and the file is left as it was
    const std::string ignored = p::join(root, "Ignored");
    JAGE_CHECK(p::create_directories(ignored) && p::write_text(p::join(ignored, ".gitignore"), "mine\n"));
    const ed::NewProjectCheck ig = ed::check_new_project(ignored, "Ignored", "empty");
    JAGE_CHECK(!ig.ok && ig.conflicts.size() == 1 && ig.conflicts[0] == ".gitignore");
    std::string ig_error;
    JAGE_CHECK(!ed::new_project(ignored, "Ignored", "empty", ig_error) && text_of(p::join(ignored, ".gitignore")) == "mine\n" && !p::exists(p::join(ignored, "project.json")));
    // a folder below a file is refused before anything is written
    const std::string file = p::join(root, "plain.txt");
    JAGE_CHECK(p::write_text(file, "x\n"));
    const ed::NewProjectCheck below = ed::check_new_project(p::join(file, "Game"), "Game", "game");
    JAGE_CHECK(!below.ok && has(below.error, "plain.txt is a file, not a folder"));
    const ed::NewProjectCheck unknown = ed::check_new_project(p::join(root, "None"), "None", "racing");
    JAGE_CHECK(!unknown.ok && has(unknown.error, "no project template racing: the templates are ") && has(unknown.error, "game") && has(unknown.error, "empty"));
}

// `jage new --check` answers with exit 0 and writes nothing; `jage project templates --json` lists every template
JAGE_TEST(new_project, the_check_and_the_listing_answer_with_exit_0) {
    const jage::test::TempDir root_dir = scratch("check");
    const std::string folder = p::join(root_dir.path(), "Checked");
    p::ProcessResult r;
    j::Value v;
    j::ParseError perr;
    const std::string_view args[] = {"new", "Checked", "--folder", folder, "--template", "game", "--check"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 0 && j::parse(r.stdout_text, v, perr));
    JAGE_CHECK(v.find("ok") != nullptr && v.find("ok")->as_bool() && v.find("conflicts")->as_array().empty() && !p::exists(folder));
    const std::string_view unknown[] = {"project", "new", "Checked", "--folder", folder, "--template", "racing", "--check"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, unknown, r) && r.exit_code == 0 && j::parse(r.stdout_text, v, perr));
    JAGE_CHECK(!v.find("ok")->as_bool() && has(v.find("error")->as_string(), "no project template racing") && !p::exists(folder));
    const std::string_view listing[] = {"project", "templates", "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, listing, r) && r.exit_code == 0 && j::parse(r.stdout_text, v, perr) && v.find("templates") != nullptr);
    bool game = false;
    for (const j::Value& t : v.find("templates")->as_array()) game = game || (t.find("id")->as_string() == "game" && p::exists(t.find("thumbnail")->as_string()));
    JAGE_CHECK(game);
    const std::string_view wrong[] = {"project", "templates", "--nope"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, wrong, r) && r.exit_code == 2);
}

// The default scene's files (post-processing, Volume, physical sky, fixed exposure, grey ground) and its frame: the cube's faces
// read apart, shadow and sky-lit side are not black, the sky rows are sky, no scene pixel clips (manual 39, "Default look").
JAGE_TEST(new_project, the_default_scene_has_post_processing_volume_sky_and_a_settled_look) {
    const jage::test::TempDir root_dir = scratch("look");
    const std::string& root = root_dir.path();
    const std::string game = p::join(root, "LookDemo");
    std::string error;
    JAGE_CHECK(ed::new_project(game, "LookDemo", "game", error));

    j::Value manifest, cam_doc, sun_doc, ground_doc, vol_doc, scene_doc, profile_doc, sky_doc, ground_mat;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text_of(p::join(game, "assets.manifest.json")), manifest, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaaab.json")), cam_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaaac.json")), sun_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaaaf.json")), ground_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaaah.json")), vol_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/scene.json")), scene_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "assets/volumes/default.volume.json")), profile_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "assets/materials/default-sky.skybox.json")), sky_doc, perr));
    JAGE_CHECK(j::parse(text_of(p::join(game, "assets/materials/ground.material.json")), ground_mat, perr));
    const auto at = [](const j::Value& v, std::initializer_list<const char*> keys) -> const j::Value* {
        const j::Value* cur = &v;
        for (const char* k : keys) { cur = cur != nullptr ? cur->find(k) : nullptr; }
        return cur;
    };
    const auto manifest_id = [&](std::string_view path) -> std::string {
        if (const j::Value* entries = manifest.find("entries"))
            for (const j::Value& e : entries->as_array())
                if (const j::Value* ep = e.find("path"); ep != nullptr && ep->as_string() == path && e.find("id") != nullptr) return e.find("id")->as_string();
        return {};
    };
    const std::string vol_id = manifest_id("volumes/default.volume.json"), sky_id = manifest_id("materials/default-sky.skybox.json"), ground_id = manifest_id("materials/ground.material.json");
    JAGE_CHECK(!vol_id.empty() && !sky_id.empty() && !ground_id.empty());

    j::Value follow;
    JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaabb.json")), follow, perr));
    const auto* state = at(follow, {"components", "CameraState", "name"});
    JAGE_CHECK(state && state->as_string() == "Follow");

    // ambient occlusion: the tier's setting alone draws nothing, the project lists the feature
    JAGE_CHECK(ed::new_project(p::join(root, "CrewDemo"), "CrewDemo", "coop", error));
    for (const std::string& folder : {game, p::join(root, "CrewDemo")}) {
        j::Value project;
        JAGE_CHECK(j::parse(text_of(p::join(folder, "project.json")), project, perr));
        const j::Value* features = at(project, {"settings", "renderer", "features"});
        const auto named = [](const j::Value& f) { const j::Value* type = f.find("type"); return type != nullptr && type->as_string() == "AmbientOcclusion"; };
        JAGE_CHECK(features != nullptr && std::any_of(features->as_array().begin(), features->as_array().end(), named));
    }

    // the camera: post-processing, the sky as its clear, a fixed exposure at EV100 15
    const j::Value* cam = at(cam_doc, {"components", "Camera"});
    JAGE_CHECK(cam != nullptr && at(*cam, {"post_processing"}) != nullptr && at(*cam, {"post_processing"})->as_bool());
    JAGE_CHECK(cam != nullptr && at(*cam, {"clear_flags"}) != nullptr && at(*cam, {"clear_flags"})->as_string() == "Skybox");
    JAGE_CHECK(cam != nullptr && at(*cam, {"exposure_mode"}) != nullptr && at(*cam, {"exposure_mode"})->as_string() == "Fixed");
    JAGE_CHECK(cam != nullptr && at(*cam, {"ev100"}) != nullptr && at(*cam, {"ev100"})->as_double() == 15.0 && at(*cam, {"exposure_compensation"}) != nullptr && at(*cam, {"exposure_compensation"})->as_double() == 0.0);
    // the ground: the template's 0.5 grey material
    const j::Value* mats = at(ground_doc, {"components", "CsgCombine", "materials"});
    JAGE_CHECK(mats != nullptr && mats->as_array().size() == 1 && mats->as_array()[0].as_string() == ground_id);
    const j::Value* base = at(ground_mat, {"properties", "_BaseColor"});
    JAGE_CHECK(base != nullptr && base->as_array().size() == 4 && base->as_array()[0].as_double() == 0.5 && base->as_array()[1].as_double() == 0.5 && base->as_array()[2].as_double() == 0.5);
    // the global Volume: Neutral tonemapping and bloom
    const j::Value* vol = at(vol_doc, {"components", "Volume"});
    JAGE_CHECK(vol != nullptr && at(*vol, {"global"}) != nullptr && at(*vol, {"global"})->as_bool() && at(*vol, {"profile"}) != nullptr && at(*vol, {"profile"})->as_string() == vol_id);
    jage::renderer::VolumeProfile parsed_profile;
    std::string parse_err;
    JAGE_CHECK(parsed_profile.from_json(profile_doc, parse_err));
    JAGE_CHECK(parsed_profile.settings.tonemapping.mode.override && parsed_profile.settings.tonemapping.mode.value == jage::renderer::TonemappingMode::Neutral);
    JAGE_CHECK(parsed_profile.settings.bloom.intensity.override && parsed_profile.settings.bloom_active() && parsed_profile.settings.bloom.threshold.value == 1.0f);
    // the Environment: the physical sky for the skybox, ambient and reflections
    const j::Value* env = at(scene_doc, {"singletons", "Environment"});
    JAGE_CHECK(env != nullptr && at(*env, {"skybox"}) != nullptr && at(*env, {"skybox"})->as_string() == sky_id);
    JAGE_CHECK(env != nullptr && at(*env, {"ambient_mode"}) != nullptr && at(*env, {"ambient_mode"})->as_string() == "Skybox" && at(*env, {"reflection_mode"}) != nullptr && at(*env, {"reflection_mode"})->as_string() == "Skybox");
    jage::renderer::SkyboxMaterial parsed_sky;
    JAGE_CHECK(parsed_sky.from_json(sky_doc, parse_err) && parsed_sky.shader == "JAGE/PhysicalSky");
    if (cam == nullptr || env == nullptr) return;

    jage::rhi::DeviceDesc dd;
    auto dev = jage::rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == jage::rhi::Backend::Null) { (void)p::remove_directory(root); return; }
    dev.reset();
    // frames 1480 and 2080 show the cube at 30 degrees (40 + 120k) after the scene clipmap has built its levels (manual 39, "Default look")
    constexpr std::uint32_t kW = 320, kH = 180;
    const auto shot_of = [&](int frames) { return p::join(root, "default-" + std::to_string(frames) + ".png"); };
    // one run of `frames` frames, with the picture of its last frame and, by a script step, the one a run of `earlier` frames ends with
    const auto play = [&](int frames, int earlier) {
        p::ProcessResult r;
        const std::string size = std::to_string(kW) + "x" + std::to_string(kH), count = std::to_string(frames), shot = shot_of(frames), script = p::join(root, "shots.json");
        JAGE_CHECK(p::write_text(script, earlier == 0 ? std::string("[]") : "[{\"frame\": " + std::to_string(earlier) + ", \"screenshot\": " + j::write(j::Value(shot_of(earlier))) + "}]"));
        const std::string_view play_args[] = {"play", game, "--offscreen", "--frames", count, "--fixed-hz", "60", "--size", size, "--input", script, "--screenshot", shot, "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, play_args, r) && r.exit_code == 0);
        // the frame's exposure is the fixed one: start and settled are the same
        j::Value report;
        const std::size_t open = r.stdout_text.find('{'), close = r.stdout_text.rfind('}');
        JAGE_CHECK(open != std::string::npos && close != std::string::npos && j::parse(std::string_view(r.stdout_text).substr(open, close - open + 1), report, perr));
        const j::Value* ex = report.find("exposure");
        JAGE_CHECK(ex != nullptr && ex->find("ev100") != nullptr && ex->find("target_ev100") != nullptr && ex->find("auto") != nullptr);
        if (ex == nullptr || ex->find("ev100") == nullptr || ex->find("target_ev100") == nullptr || ex->find("auto") == nullptr) return;
        JAGE_CHECK(std::fabs(ex->find("ev100")->as_double() - 15.0) < 1e-3 && std::fabs(ex->find("target_ev100")->as_double() - 15.0) < 1e-3 && !ex->find("auto")->as_bool());
    };
    const auto look = [&](int frames, std::array<double, 4>& out) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(shot_of(frames), bytes));
        jage::assets::Image img;
        std::string derr;
        JAGE_CHECK(jage::assets::decode_png(bytes, img, derr) && img.width == kW && img.height == kH);
        if (img.width != kW || img.height != kH) return;

        // the camera's own projection: its position and rotation from the scene, its vertical field of view, the frame's aspect
        const j::Value* pos = at(cam_doc, {"components", "Transform", "position"});
        const j::Value* rot = at(cam_doc, {"components", "Transform", "rotation"});
        const j::Value* fov = at(*cam, {"fov"});
        JAGE_CHECK(pos != nullptr && rot != nullptr && fov != nullptr && pos->as_array().size() == 3 && rot->as_array().size() == 4);
        if (pos == nullptr || rot == nullptr || fov == nullptr || pos->as_array().size() != 3 || rot->as_array().size() != 4) return;
        const double cx = pos->as_array()[0].as_double(), cy = pos->as_array()[1].as_double(), cz = pos->as_array()[2].as_double();
        const double qx = rot->as_array()[0].as_double(), qy = rot->as_array()[1].as_double(), qz = rot->as_array()[2].as_double(), qw = rot->as_array()[3].as_double();
        const double tan_half = std::tan(fov->as_double() * 3.14159265358979323846 / 360.0), aspect = static_cast<double>(kW) / kH;
        const auto project = [&](double x, double y, double z, double& u, double& v) {
            // the inverse rotation (conjugate quaternion) takes the offset into the camera's frame, which looks down -z
            const double dx = x - cx, dy = y - cy, dz = z - cz;
            const double tx = 2 * (-qy * dz + qz * dy), ty = 2 * (-qz * dx + qx * dz), tz = 2 * (-qx * dy + qy * dx);
            const double vx = dx + qw * tx + (-qy * tz + qz * ty), vy = dy + qw * ty + (-qz * tx + qx * tz), vz = dz + qw * tz + (-qx * ty + qy * tx);
            u = (0.5 + 0.5 * vx / (-vz * tan_half * aspect)) * kW;
            v = (0.5 - 0.5 * vy / (-vz * tan_half)) * kH;
        };
        const auto srgb_lin = [](std::uint8_t c) { const double u = static_cast<double>(c) / 255.0; return u <= 0.04045 ? u / 12.92 : std::pow((u + 0.055) / 1.055, 2.4); };
        const auto luma = [&](std::uint32_t x, std::uint32_t y) {
            const std::size_t i = (static_cast<std::size_t>(y) * img.width + x) * 4u;
            return 0.2126 * srgb_lin(img.pixels[i]) + 0.7152 * srgb_lin(img.pixels[i + 1]) + 0.0722 * srgb_lin(img.pixels[i + 2]);
        };
        // the mean of a square of 2r+1 pixels around a projected point
        const auto window = [&](double x, double y, double z, int rad) {
            double u = 0, v = 0, sum = 0;
            project(x, y, z, u, v);
            std::size_t n = 0;
            for (int dy = -rad; dy <= rad; ++dy)
                for (int dx = -rad; dx <= rad; ++dx) {
                    const int px = static_cast<int>(u) + dx, py = static_cast<int>(v) + dy;
                    if (px < 0 || py < 0 || px >= static_cast<int>(kW) || py >= static_cast<int>(kH)) continue;
                    sum += luma(static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py));
                    ++n;
                }
            return n != 0 ? sum / static_cast<double>(n) : -1.0;
        };
        const j::Value* cube_pos = nullptr;
        j::Value cube_doc;
        JAGE_CHECK(j::parse(text_of(p::join(game, "scenes/main/objects/aaaaad.json")), cube_doc, perr) && (cube_pos = at(cube_doc, {"components", "Transform", "position"})) != nullptr);
        if (cube_pos == nullptr) return;
        const double ox = cube_pos->as_array()[0].as_double(), oy = cube_pos->as_array()[1].as_double(), oz = cube_pos->as_array()[2].as_double(), half = 0.75;
        const double a = 30.0 * 3.14159265358979323846 / 180.0;
        const double top = window(ox, oy + half, oz, 2);
        const double front = window(ox + half * std::sin(a), oy, oz + half * std::cos(a), 2);
        const double side = window(ox - half * std::cos(a), oy, oz + half * std::sin(a), 1);
        // the cast shadow on the ground, found along the sun's direction
        const j::Value* srot = at(sun_doc, {"components", "Transform", "rotation"});
        JAGE_CHECK(srot != nullptr && srot->as_array().size() == 4);
        if (srot == nullptr || srot->as_array().size() != 4) return;
        const double sx = srot->as_array()[0].as_double(), sy = srot->as_array()[1].as_double(), sz = srot->as_array()[2].as_double(), sw = srot->as_array()[3].as_double();
        // the light travels along the sun's -z axis; L points back at the sun
        const double lx = 2 * (sx * sz + sw * sy), ly = 2 * (sy * sz - sw * sx), lz = 1 - 2 * (sx * sx + sy * sy);
        const double k = 0.4 / ly;
        const double shadow = window(ox - half * std::cos(a) - lx * k, 0.0, oz + half * std::sin(a) - lz * k, 1);  // 0.4 m up the middle of the unlit side: right of the figure's arm
        std::printf("    frame %d: top %.3f front %.3f side %.3f shadow %.3f (linear luma after the display transform)\n", frames, top, front, side, shadow);
        out = {top, front, side, shadow};
        JAGE_CHECK(top > front * 1.2 && front > side * 1.5 && shadow < front * 0.5);
        JAGE_CHECK(top < 0.75);   // no near-white surface
        JAGE_CHECK(side > 0.035 && shadow > 0.02);  // the sky lights what the sun does not: not black
        // the sky: rows above the horizon, from the camera's pitch, away from the cube and the HUD
        double hu = 0, hv = 0;
        project(cx, cy, cz - 1.0e5, hu, hv);
        const std::uint32_t horizon = static_cast<std::uint32_t>(hv);
        JAGE_CHECK(horizon > 20 && horizon < kH / 2);
        const auto row = [&](std::uint32_t y) { double s = 0; for (std::uint32_t x = kW / 2; x < kW - 40; ++x) s += luma(x, y); return s / static_cast<double>(kW / 2 - 40); };
        const double sky_high = row(2), sky_low = row(horizon - 6);
        std::printf("    sky rows 2: %.3f, %u: %.3f (horizon at row %u)\n", sky_high, horizon - 6, sky_low, horizon);
        JAGE_CHECK(sky_high > 0.02 && sky_low > sky_high + 0.01);  // brighter toward the horizon: a sky, not a flat colour
        // the ground below the horizon has no dark band: no row reads darker than the rows 6 above and 6 below it by more than 0.015
        double band = 0;
        std::uint32_t band_row = 0;
        for (std::uint32_t y = horizon + 8; y + 6 < horizon + 30; ++y) {
            const double dip = std::min(row(y - 6), row(y + 6)) - row(y);
            if (dip > band) { band = dip; band_row = y; }
        }
        std::printf("    the ground's deepest dip below the horizon: %.4f at row %u\n", band, band_row);
        JAGE_CHECK(band < 0.015);
        // no scene pixel clips: the band below the horizon down to the HUD's bottom line
        std::size_t clipped = 0;
        for (std::uint32_t y = horizon + 2; y < kH - 24; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * img.width + x) * 4u;
                if (img.pixels[i] >= 254 || img.pixels[i + 1] >= 254 || img.pixels[i + 2] >= 254) ++clipped;
            }
        JAGE_CHECK(clipped == 0);
    };
    std::array<double, 4> settled{}, later{};
    play(2080, 1480);
    look(1480, settled);
    look(2080, later);
    for (std::size_t k = 0; k < 4; ++k) JAGE_CHECK(std::fabs(settled[k] - later[k]) < 0.02);
    // without dynamic GI the faces keep their order by the sky's hemisphere alone (frame 40 shows the cube at 30 degrees too)
    const std::string scene_file = p::join(game, "scenes/main/scene.json");
    std::string scene_text = text_of(scene_file);
    const std::size_t gi = scene_text.find("\"dynamic_gi\": true");
    JAGE_CHECK(gi != std::string::npos);
    if (gi == std::string::npos) { (void)p::remove_directory(root); return; }
    scene_text.replace(gi, 18, "\"dynamic_gi\": false");
    JAGE_CHECK(p::write_text(scene_file, scene_text));
    std::array<double, 4> no_gi{};
    play(40, 0);
    look(40, no_gi);

    // One tap selects the walker even after the player releases the key.
    const std::string input = p::join(root, "aim.json"), shot = p::join(root, "follow.png");
    JAGE_CHECK(p::write_text(input, R"([{"frame":4,"down":"R"},{"frame":9,"up":"R"}])"));
    const std::string_view args[] = {"play", game, "--offscreen", "--frames", "40", "--fixed-hz", "60", "--size", "320x180", "--input", input, "--screenshot", shot};
    p::ProcessResult run;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, run) && run.exit_code == 0);
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(shot, bytes) && jage::assets::decode_png(bytes, img, error));
    if (img.width == 320 && img.height == 180) {
        const auto* shirt = img.pixels.data() + (97 * 320 + 160) * 4;  // the figure's dark back, where the cube's orange side stands without the tap
        std::printf("    the figure's back after the tap: %u %u %u\n", shirt[0], shirt[1], shirt[2]);
        JAGE_CHECK(shirt[0] < 60 && shirt[2] > shirt[0]);
    } else JAGE_CHECK(false);
    (void)p::remove_directory(root);
}

// `jage new --progress` writes one JSON record per stage (copy, project files, asset scan) and ends with the result or refusal record.
JAGE_TEST(new_project, new_progress_reports_stages_and_refusals) {
    const jage::test::TempDir root_dir = scratch("progress");
    const std::string& root = root_dir.path();
    const std::string pocket = p::join(root, "Pocket");
    p::ProcessResult r;
    const std::string_view args[] = {"new", "Pocket", "--folder", pocket, "--template", "2d", "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 0);
    std::vector<j::Value> records;
    for (std::size_t pos = 0; pos < r.stdout_text.size();) {
        const std::size_t nl = r.stdout_text.find('\n', pos);
        const std::string line = r.stdout_text.substr(pos, nl == std::string::npos ? r.stdout_text.size() - pos : nl - pos);
        if (!line.empty()) {
            j::Value rec;
            j::ParseError perr;
            JAGE_CHECK(j::parse(line, rec, perr) && rec.type() == j::Type::Object);
            records.push_back(std::move(rec));
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    JAGE_CHECK(records.size() >= 7);
    bool copy_done = false, project_files_done = false, asset_scan_done = false;
    std::vector<std::string> stage_order;
    for (std::size_t i = 0; i + 1 < records.size(); ++i) {
        const j::Value* prog = records[i].find("progress");
        JAGE_CHECK(prog != nullptr && prog->type() == j::Type::Object);
        if (prog == nullptr || prog->type() != j::Type::Object) continue;
        const j::Value* step = prog->find("step");
        const j::Value* done = prog->find("done");
        const j::Value* total = prog->find("total");
        JAGE_CHECK(step != nullptr && done != nullptr && total != nullptr);
        if (step == nullptr || done == nullptr || total == nullptr) continue;
        const std::string s = step->as_string();
        if (stage_order.empty() || stage_order.back() != s) stage_order.push_back(s);
        if (s == "copy" && total->as_int() > 0 && done->as_int() == total->as_int()) copy_done = true;
        if (s == "project files" && total->as_int() == 1 && done->as_int() == 1) project_files_done = true;
        if (s == "asset scan" && total->as_int() == 1 && done->as_int() == 1) asset_scan_done = true;
    }
    JAGE_CHECK((stage_order == std::vector<std::string>{"copy", "project files", "asset scan"}));
    JAGE_CHECK(copy_done && project_files_done && asset_scan_done);
    if (!records.empty()) {
        const j::Value& last = records.back();
        const j::Value* ok = last.find("ok");
        const j::Value* res = last.find("result");
        const j::Value* secs = last.find("seconds");
        JAGE_CHECK(ok != nullptr && ok->as_bool() && secs != nullptr && secs->is_number() && res != nullptr);
        if (res != nullptr) {
            JAGE_CHECK(res->find("project") != nullptr && res->find("project")->as_string() == p::normalize(pocket));
            JAGE_CHECK(res->find("name") != nullptr && res->find("name")->as_string() == "Pocket");
            JAGE_CHECK(res->find("template") != nullptr && res->find("template")->as_string() == "2d");
        }
    }
    JAGE_CHECK(p::exists(p::join(pocket, "project.json")) && p::exists(p::join(pocket, "assets.manifest.json")) && p::exists(p::join(pocket, "source/Pocket.csproj")));

    // `jage project new --template empty --progress` also reports the three stages and leaves out assets.manifest.json
    const std::string bare = p::join(root, "Bare");
    const std::string_view bare_args[] = {"project", "new", "Bare", "--folder", bare, "--template", "empty", "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, bare_args, r) && r.exit_code == 0);
    JAGE_CHECK(has(r.stdout_text, "\"step\":\"copy\"") && has(r.stdout_text, "\"step\":\"project files\"") && has(r.stdout_text, "\"step\":\"asset scan\""));
    JAGE_CHECK(p::exists(p::join(bare, "project.json")) && !p::exists(p::join(bare, "assets.manifest.json")));

    // a refusal under --progress exits 1 with an error record and writes nothing; --check and --progress exclude each other (exit 2)
    const std::string refused = p::join(root, "Refused");
    const std::string_view bad_args[] = {"new", "2 fast", "--folder", refused, "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, bad_args, r) && r.exit_code == 1 && !p::exists(refused));
    j::Value bad_rec;
    j::ParseError perr;
    JAGE_CHECK(j::parse(r.stdout_text, bad_rec, perr) && bad_rec.find("ok") != nullptr && !bad_rec.find("ok")->as_bool() &&
               bad_rec.find("error") != nullptr && has(bad_rec.find("error")->as_string(), "letters, digits and underscores"));
    const std::string_view both[] = {"new", "Both", "--folder", refused, "--check", "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, both, r) && r.exit_code == 2 && !p::exists(refused));
    (void)p::remove_directory(root);
}

// --framework's starter files and the new project's id go through the staging folder too: they count in the copy, and a cancel after them leaves nothing.
JAGE_TEST(new_project, the_framework_starter_is_staged_and_counted) {
    const jage::test::TempDir root_dir = scratch("progress-framework");
    std::uint64_t totals[2] = {};
    for (const bool framework : {false, true}) {
        const std::string folder = p::join(root_dir.path(), framework ? "Menus" : "Plain");
        std::string error;
        const ed::NewProjectStep step = [&](std::string_view stage, std::uint64_t, std::uint64_t total) {
            if (stage == "copy") totals[framework ? 1 : 0] = total;
            return !p::exists(folder);  // nothing stands in the target before the last step
        };
        JAGE_CHECK(ed::new_project(folder, "Crew", "game", error, step, framework) && error.empty());
        const std::string project = text_of(p::join(folder, "project.json"));
        JAGE_CHECK(has(project, "\"id\"") && has(project, "\"framework\": true") == framework);
        JAGE_CHECK(p::exists(p::join(folder, "assets/ui/menus/starter.uss")) == framework);
    }
    JAGE_CHECK(totals[0] > 0 && totals[1] > totals[0]);
    const std::string gone = p::join(root_dir.path(), "Gone");
    std::string error;
    JAGE_CHECK(!ed::new_project(gone, "Crew", "game", error, [](std::string_view stage, std::uint64_t, std::uint64_t) { return stage != "asset scan"; }, true) && !p::exists(gone));
}

// A confined call writes in its own folders alone: beside the target, or in a target that is all it has. What an ended process left there goes.
JAGE_TEST(new_project, a_confined_call_stages_in_its_own_folders) {
    const jage::test::TempDir root_dir = scratch("confined");
    JAGE_CHECK(p::create_directories(root_dir.path()));
    const std::string root = p::resolved_path(root_dir.path()), wide = p::join(root, "wide"), whole = p::join(root, "whole");
    const std::string left = p::join(wide, ".jage-new-999999999-0"), busy = p::join(wide, ".jage-new-" + std::to_string(p::current_process_id()) + "-77");
    JAGE_CHECK(p::create_directories(p::join(left, "scenes")) && p::create_directories(busy) && p::create_directories(whole));
    const auto names = [](const std::string& folder) {
        std::vector<p::FileInfo> entries;
        std::set<std::string> out;
        if (p::list_directory(folder, entries)) for (const p::FileInfo& e : entries) out.insert(e.name);
        return out;
    };
    std::string error;
    {
        const p::ConfinementScope held({{wide}, {}});
        const bool made = ed::new_project(p::join(wide, "deep/Pocket"), "Pocket", "game", error);
        std::printf("    beside: %s\n", error.c_str());
        JAGE_CHECK(made && p::exists(p::join(wide, "deep/Pocket/source/Pocket.csproj")));
    }
    JAGE_CHECK((names(wide) == std::set<std::string>{std::string(p::file_name(busy)), "deep"}) && (names(p::join(wide, "deep")) == std::set<std::string>{"Pocket"}));
    {
        const p::ConfinementScope held({{whole}, {}});
        const ed::NewProjectStep stop = [](std::string_view stage, std::uint64_t, std::uint64_t) { return stage != "asset scan"; };
        JAGE_CHECK(!ed::new_project(whole, "Whole", "game", error, stop) && names(whole).empty());
        const bool made = ed::new_project(whole, "Whole", "game", error);
        std::printf("    inside: %s\n", error.c_str());
        JAGE_CHECK(made && p::exists(p::join(whole, "source/Whole.csproj")));
    }
    const std::set<std::string> in = names(whole);
    JAGE_CHECK(std::none_of(in.begin(), in.end(), [](const std::string& n) { return n.starts_with(".jage-new-"); }) && (names(root) == std::set<std::string>{"wide", "whole"}));
}

// Cancelling a 2d run mid-copy (by ending the child tree or closing its records pipe) leaves the target folder as before.
JAGE_TEST(new_project, cancelling_a_project_mid_copy_leaves_the_folder_as_it_was) {
    const jage::test::TempDir root_dir = scratch("cancel-project");
    const std::string& root = root_dir.path();
    const std::string existing = p::join(root, "Existing");
    JAGE_CHECK(p::create_directories(p::join(existing, "notes")) && p::write_text(p::join(existing, "README.md"), "mine\n") &&
               p::write_text(p::join(existing, "notes/keep.txt"), "keep\n"));

    const auto run_and_cancel = [&](const std::string& target, const std::string& tag, const p::OperationStop& stop) {
        p::Operations ops;
        const std::string marker = p::join(root, tag + ".marker");
        std::string error;
        const p::OperationDesc desc{"Create project " + tag, p::ProgramClass::Engine, p::executable_path(), {"new-hold-copy", target, "Pocket", "2d", marker}, "new"};
        const std::uint64_t id = ops.start(desc, error, stop);
        JAGE_CHECK(id != 0);
        if (id == 0) return;
        p::OperationState state;
        for (int i = 0; i < 300 && (!p::exists(marker) || state.step != "copy"); ++i) (void)ops.wait(id, 50, state);
        JAGE_CHECK(p::exists(marker) && state.step == "copy" && state.stage == p::OperationState::Stage::Running);
        JAGE_CHECK(ops.cancel(id));
        JAGE_CHECK(ops.wait(id, 15'000, state));
        JAGE_CHECK(state.stage == p::OperationState::Stage::Cancelled);
    };

    // 1. Default cancel (child tree killed) mid-copy on an existing folder keeps a person's files and writes nothing beside them.
    run_and_cancel(existing, "kill-existing", {});
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(existing, entries) && entries.size() == 2 && !p::exists(p::join(existing, "project.json")));
    JAGE_CHECK(text_of(p::join(existing, "README.md")) == "mine\n" && text_of(p::join(existing, "notes/keep.txt")) == "keep\n");

    // 2. Graceful cancel (records pipe closed) mid-copy on the same existing folder also leaves it untouched.
    run_and_cancel(existing, "pipe-existing", p::OperationStop{true, 5000, {}});
    entries.clear();
    JAGE_CHECK(p::list_directory(existing, entries) && entries.size() == 2 && !p::exists(p::join(existing, "project.json")));
    JAGE_CHECK(text_of(p::join(existing, "README.md")) == "mine\n" && text_of(p::join(existing, "notes/keep.txt")) == "keep\n");

    // 3. Default cancel (child tree killed) mid-copy on a non-existent folder leaves neither the folder nor siblings behind.
    const std::string fresh_parent = p::join(root, "fresh");
    const std::string fresh_target = p::join(fresh_parent, "Pocket");
    JAGE_CHECK(p::create_directories(fresh_parent));
    run_and_cancel(fresh_target, "kill-fresh", {});
    entries.clear();
    JAGE_CHECK(!p::exists(fresh_target) && p::list_directory(fresh_parent, entries) && entries.empty());

    // 4. A real `jage new --progress` run into `existing` afterwards succeeds and preserves the person's files.
    p::ProcessResult after;
    const std::string_view real_args[] = {"new", "Pocket", "--folder", existing, "--template", "2d", "--progress"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, real_args, after) && after.exit_code == 0);
    JAGE_CHECK(p::exists(p::join(existing, "project.json")) && text_of(p::join(existing, "README.md")) == "mine\n" &&
               text_of(p::join(existing, "notes/keep.txt")) == "keep\n");
    (void)p::remove_directory(root);
}
