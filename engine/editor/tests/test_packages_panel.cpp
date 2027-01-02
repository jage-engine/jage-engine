// The Packages page over stand-in feeds: list, check feeds, add, update, resolve, remove, restore, the open's prompt, and no feed read on the UI thread (manual 14, "Packages").
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "package_fixture.hpp"
#include "../src/editor_code.hpp"
#include "jage/assets/http.hpp"
#include "jage/build/feed.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/application.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/ui/document.hpp"

namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace http = jage::assets::http;
using namespace package_fixture;

std::string text_at(jage::ui::Element& root, std::string_view id) {
    const jage::ui::Element* e = root.find(id);
    return e == nullptr ? std::string("(no ") + std::string(id) + ")" : e->text();
}
bool click(jage::ui::Element& root, std::string_view id) {
    jage::ui::Element* e = root.find(id);
    if (e == nullptr || !e->on_click) { std::printf("    no button %s\n", std::string(id).c_str()); return false; }
    e->on_click(*e);
    return true;
}
std::string listed_version(ed::Session& s, std::string_view name) {
    const ed::CommandResult r = s.run("package.list");
    if (const j::Value* list = r.value.find("packages"))
        for (const j::Value& p : list->as_array())
            if (p.find("name")->as_string() == name) return p.find("version")->as_string();
    return r.ok ? "(not listed)" : r.error;
}
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// a folder's entries below it with their size, time and text
std::string folder_state(const std::string& folder) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(folder, entries)) return "unreadable";
    std::sort(entries.begin(), entries.end(), [](const p::FileInfo& x, const p::FileInfo& y) { return x.name < y.name; });
    std::string out;
    for (const p::FileInfo& e : entries) {
        const std::string full = p::join(folder, e.name);
        std::string text;
        if (!e.directory) (void)p::read_text(full, text);
        out += e.name + " " + std::to_string(e.size) + " " + std::to_string(e.modified_ns) + "\n" + (e.directory ? folder_state(full) : text + "\n");
    }
    return out;
}

// A batch mode a shell set leaves these tests as a person's editor runs them.
struct NoBatch {
    NoBatch() : before(p::batch_mode()) { p::set_batch_mode(false); }
    ~NoBatch() { p::set_batch_mode(before); }
    NoBatch(const NoBatch&) = delete;
    NoBatch& operator=(const NoBatch&) = delete;
    bool before;
};

// A feed folder, a store, a home with the feed configured and a game in a git repository, all below one temp folder.
struct PackageWorld {
    explicit PackageWorld(const char* name)
        : temp(name, false), dir(temp.path()), feed(p::join(dir, "feed")), home(p::join(dir, "home")), store(p::join(dir, "store")), cache(p::join(dir, "user-cache")),
          game(p::join(dir, "repo/game")), home_var("JAGE_EXPORT_HOME", home), store_var("JAGE_PACKAGES_DIR", store), cache_var("JAGE_USER_CACHE_DIR", cache) {}
    bool make(std::initializer_list<std::string> archives) {
        std::string error;
        const bool made = publish(feed, archives, home) && b::add_feed_source(home, b::FeedSource{"local", feed, {}, {}}, error) &&
                          p::create_directories(p::join(dir, "repo/.git")) && jage::scene::Project::create(game, "Game", error);
        if (!made) std::printf("    %s\n", error.c_str());
        return made;
    }
    std::vector<std::pair<std::string, std::string>> environment() const { return {{"JAGE_EXPORT_HOME", home}, {"JAGE_PACKAGES_DIR", store}, {"JAGE_USER_CACHE_DIR", cache}}; }
    const jage::test::TempDir temp;
    const std::string dir, feed, home, store, cache, game;
    const EnvVar home_var, store_var, cache_var;
};

// The page built into an offscreen document, as the editor builds it after a change.
struct Page {
    explicit Page(ed::Session& session) : s(session), panel(ed::make_panel("packages")) {}
    jage::ui::Element& rebuild() {
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
        return doc->root();
    }
    jage::ui::Element& root() { return doc->root(); }
    ed::Session& s;
    std::unique_ptr<ed::Panel> panel;
    std::unique_ptr<jage::ui::Document> doc;
};

// The one package operation that runs, 0 when none does.
std::uint64_t running_operation(ed::Session& s) {
    for (const p::OperationState& o : s.operations().list())
        if (o.group == "package" && o.stage == p::OperationState::Stage::Running) return o.id;
    return 0;
}
bool operation_ended(ed::Session& s, std::uint64_t id, p::OperationState::Stage stage) {
    p::OperationState ended;
    const bool waited = s.operations().wait(id, -1, ended) && ended.stage == stage;
    if (!waited) std::printf("    operation %llu ended %s: %s\n", static_cast<unsigned long long>(id), std::string(p::stage_name(ended.stage)).c_str(), ended.error.c_str());
    s.finish_operations();
    return waited;
}
}  // namespace

// A package whose engine module this engine lacks: play.scene says so and the scene that is open stays the active one.
JAGE_TEST(panels, play_scene_of_a_project_whose_engine_module_is_missing_keeps_the_open_scene) {
    const NoBatch no_batch;
    PackageWorld w("play-scene-module");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    const std::string sea = p::join(w.dir, "repo/sea");
    JAGE_CHECK(write(p::join(sea, "package.json"), R"({"name":"sea","version":"1.0.0","licence":"MIT","cmake_module":"module","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})") &&
               write(p::join(sea, "module/jage_module.cmake"), "# none\n"));
    const p::ProcessResult added = cli({"package", "add", "../sea", "--project", w.game}, w.environment());
    if (added.exit_code != 0) std::printf("    %s%s\n", added.stdout_text.c_str(), added.stderr_text.c_str());
    JAGE_CHECK(added.exit_code == 0);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error) && s.run("scene.new", obj({{"name", j::Value("here")}})).ok && s.run("scene.new", obj({{"name", j::Value("cellar")}})).ok && s.save_all(error));
    JAGE_CHECK(s.run("scene.close", obj({{"name", j::Value("cellar")}})).ok && s.run("scene.activate", obj({{"name", j::Value("here")}})).ok && s.active() != nullptr && s.active()->name == "here");
    const ed::CommandResult r = s.run("play.scene", obj({{"name", j::Value("cellar")}}));
    JAGE_CHECK(!r.ok && has(r.error, "package sea 1.0.0 brings an engine module") && !s.playing() && s.active()->name == "here" && s.document("cellar") == nullptr);
}

// A file of a module this engine lacks: the project opens and plays, each with one line, and the asset list names the file and its module.
JAGE_TEST(panels, a_project_with_a_file_of_a_missing_tool_module_opens_and_plays) {
    const NoBatch no_batch;
    PackageWorld w("play-tool-module");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    const std::string tailor = p::join(w.dir, "repo/tailor");
    JAGE_CHECK(write(p::join(tailor, "package.json"), R"({"name":"tailor","version":"1.0.0","licence":"MIT","cmake_module":"module","tool_files":[{"ending":".pattern.json","name":"Sewing pattern"}]})") &&
               write(p::join(tailor, "module/jage_module.cmake"), "# none\n") && write(p::join(w.game, "assets/wear/coat.pattern.json"), "{}\n"));
    const p::ProcessResult added = cli({"package", "add", "../tailor", "--project", w.game}, w.environment());
    if (added.exit_code != 0) std::printf("    %s%s\n", added.stdout_text.c_str(), added.stderr_text.c_str());
    JAGE_CHECK(added.exit_code == 0);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    const auto lines = [&s] { return std::ranges::count_if(s.console(), [](const ed::ConsoleEntry& e) { return has(e.message, "module tailor 1.0.0 is not in this engine: 1 file waits"); }); };
    JAGE_CHECK(s.open_project(w.game, error) && lines() == 1 && s.run("asset.scan").ok);
    const ed::CommandResult listed = s.run("asset.list", obj({{"folder", j::Value("wear")}}));
    const j::Value* const files = listed.value.find("assets");
    JAGE_CHECK(listed.ok && files != nullptr && files->as_array().size() == 1);
    if (files != nullptr && files->as_array().size() == 1) {
        const j::Value& coat = files->as_array()[0];
        JAGE_CHECK(coat.find("type")->as_string() == "Sewing pattern" && coat.find("module") != nullptr && coat.find("module")->as_string() == "tailor" && !coat.find("module_held")->as_bool());
    }
    // dragged onto an object the file stands for the texture set beside it; without one it is no texture set
    jage::ui::DragData drag;
    drag.type = "assets";
    drag.items = {"wear/coat.pattern.json"};
    JAGE_CHECK(ed::texture_set_drop(s, drag).empty());
    JAGE_CHECK(write(p::join(w.game, "assets/wear/coat.textureset.json"), R"({"format":"jage-textureset","version":1,"name":"coat","maps":[]})") && s.run("asset.scan").ok);
    JAGE_CHECK(ed::texture_set_drop(s, drag) == std::vector<std::string>{"assets/wear/coat.textureset.json"});
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("here")}})).ok && s.save_all(error));
    const auto before = lines();
    const ed::CommandResult played = s.run("play.start", obj({{"compile", j::Value(false)}}));
    if (!played.ok) std::printf("    %s\n", played.error.c_str());
    JAGE_CHECK(played.ok && s.playing() && lines() == before + 1);
    (void)s.run("play.stop");
}

JAGE_TEST(panels, the_packages_page_offers_missing_editor_tools_by_name_and_purpose) {
    const NoBatch no_batch;
    PackageWorld w("editor-requirements");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(w.game, "Game", error));
    jage::scene::Project project;
    JAGE_CHECK(project.open(w.game, error));
    project.settings().set("editor_extensions", j::Value(j::Array{obj({{"name", j::Value("beds")}, {"version", j::Value("1.2.0")}, {"purpose", j::Value("Place plant beds")}})}));
    JAGE_CHECK(project.save(error));
    ed::Session s;
    s.frame_loop = s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(w.game, error));
    Page page(s);
    auto& view = page.rebuild();
    JAGE_CHECK(text_at(view, "extension-need-beds").contains("Place plant beds"));
    JAGE_CHECK(text_at(view, "extension-install-beds") == "Install 1.2.0");
    JAGE_CHECK(click(view, "extension-install-beds") && s.background_running("editor-package"));
    s.finish_background();
    JAGE_CHECK(!s.extensions_allowed() && s.run("extension.required").value.find("missing")->as_string().contains("beds"));
    auto& tool = ed::editor_code(s).installed.packages.emplace_back();
    tool.name = "garden";
    tool.version = "1.0.0";
    tool.signing = "development";
    JAGE_CHECK(text_at(page.rebuild(), "extension-version-garden").contains("development key"));
    tool.signing = "author";
    JAGE_CHECK(!text_at(page.rebuild(), "extension-version-garden").contains("development key"));
    s.frame_loop = false;
}

JAGE_TEST(panels, the_packages_page_adds_updates_and_restores_from_a_stand_in_feed) {
    const NoBatch no_batch;
    PackageWorld w("packages-page");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error));
    Page page(s);
    JAGE_CHECK(page.panel != nullptr);
    if (page.panel == nullptr) return;
    // the first view is local: no package and nothing read from a feed
    JAGE_CHECK(page.rebuild().find("packages-none") != nullptr && page.root().find("packages-available") == nullptr && s.background().empty());
    // Check feeds reads off the UI thread: the page shows the read until its finish hands the rows over
    JAGE_CHECK(click(page.root(), "packages-check"));
    JAGE_CHECK(page.rebuild().find("packages-reading") != nullptr && s.background_running("package-search"));
    s.finish_background();
    JAGE_CHECK(text_at(page.rebuild(), "packages-available-state-tone").starts_with("available, public") && page.root().find("packages-add-tone") != nullptr);
    // Add runs as an operation; without a frame loop it waits, and the page lists the package installed
    JAGE_CHECK(click(page.root(), "packages-add-tone"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "ok" && listed_version(s, "tone") == "1.0.0" && page.root().find("packages-action-error") == nullptr);
    JAGE_CHECK(text_at(page.root(), "packages-available-state-tone").starts_with("in project") && page.root().find("packages-add-tone") == nullptr);
    // the detail counts the parts of the store entry from its manifest
    JAGE_CHECK(click(page.root(), "packages-row-tone"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-assets") == "assets 1 file, 10 bytes" && text_at(page.root(), "packages-licence") == "licence MIT");
    s.finish_background();
    // Update from the selected row's detail takes the newer version the feed offers now
    JAGE_CHECK(publish(w.feed, {pack(w.dir, "tone", "1.1.0")}, w.home));
    JAGE_CHECK(click(page.rebuild(), "packages-update"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "ok" && listed_version(s, "tone") == "1.1.0");
    // a lock that went: the banner's Resolve writes it again
    JAGE_CHECK(p::remove_file(p::join(w.game, "packages.lock.json")));
    JAGE_CHECK(click(page.root(), "packages-refresh"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-lock").find("lock missing") != std::string::npos && click(page.root(), "packages-resolve"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-lock") == "Packages, lock current" && listed_version(s, "tone") == "1.1.0");
    // a store without the package: the banner's Restore installs it
    JAGE_CHECK(p::remove_directory(w.store));
    JAGE_CHECK(click(page.root(), "packages-refresh"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "missing" && click(page.root(), "packages-restore"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "ok");
    // with a frame loop an operation returns at once: the page shows it running with Cancel, and the reload follows its end
    JAGE_CHECK(click(page.root(), "packages-row-tone"));
    page.rebuild();
    s.frame_loop = true;
    JAGE_CHECK(click(page.root(), "packages-update"));
    const std::uint64_t running = running_operation(s);
    JAGE_CHECK(running != 0 && page.rebuild().find("packages-cancel-" + std::to_string(running)) != nullptr);
    const std::uint64_t before = s.packages_revision();
    JAGE_CHECK(operation_ended(s, running, p::OperationState::Stage::Succeeded));
    s.frame_loop = false;
    JAGE_CHECK(s.packages_revision() > before && page.rebuild().find("packages-cancel-" + std::to_string(running)) == nullptr);
    // Remove from the detail, a child jage package remove
    JAGE_CHECK(click(page.root(), "packages-row-tone"));
    page.rebuild();
    JAGE_CHECK(click(page.root(), "packages-remove"));
    JAGE_CHECK(page.rebuild().find("packages-none") != nullptr && page.root().find("packages-action-error") == nullptr);

    // the open's prompt: a project whose lock went opens without its packages, and project.open says so
    JAGE_CHECK(s.run("package.add", obj({{"package", j::Value("tone")}})).ok && listed_version(s, "tone") == "1.1.0");
    JAGE_CHECK(p::remove_file(p::join(w.game, "packages.lock.json")));
    const ed::CommandResult opened_without = s.run("project.open", obj({{"folder", j::Value(w.game)}}));
    const j::Value* left_out = opened_without.value.find("packages_left_out");
    JAGE_CHECK(opened_without.ok && left_out != nullptr && has(left_out->as_string(), "jage package resolve") && !s.package_prompt_dismissed);
    JAGE_CHECK(page.rebuild().find("packages-open") != nullptr && click(page.root(), "packages-open-without"));
    JAGE_CHECK(page.rebuild().find("packages-open") == nullptr && text_at(page.root(), "packages-state-tone") == "missing" && page.root().find("packages-resolve") != nullptr);
    JAGE_CHECK(s.open_project(w.game, error) && page.rebuild().find("packages-open") != nullptr && click(page.root(), "packages-open-resolve"));
    JAGE_CHECK(s.package_refusal().empty() && page.rebuild().find("packages-open") == nullptr && text_at(page.root(), "packages-state-tone") == "ok");
    JAGE_CHECK(s.assets() != nullptr && s.assets()->package_refusal().empty());
    // under JAGE_BATCH=1 the open fails with the reader's sentence and keeps the project that was open
    JAGE_CHECK(p::remove_file(p::join(w.game, "packages.lock.json")));
    const std::string open_folder = s.project_folder();
    const std::uint64_t open_revision = s.project_revision();
    p::set_batch_mode(true);
    const bool opened = s.open_project(w.game, error);
    p::set_batch_mode(false);
    JAGE_CHECK(!opened && has(error, "jage package resolve") && s.has_project() && s.project_folder() == open_folder && s.project_revision() == open_revision);
    JAGE_CHECK(s.open_project(w.game, error) && s.run("package.resolve").ok && s.package_refusal().empty());

    // the commands are MCP tools of the full surface, and the five reading commands answer what jage package <verb> --json does
    const char* const names[] = {"package.add", "package.info", "package.link", "package.list", "package.outdated", "package.remove",
                                 "package.resolve", "package.restore", "package.search", "package.unlink", "package.update", "package.verify"};
    ed::McpServer mcp(s);
    const std::string tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* name : names) JAGE_CHECK(has(tools, "\"name\":\"" + std::string(name) + "\"") && ed::channel_class(name) == ed::ChannelClass::Full);
    const std::string called = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"package.outdated","arguments":{}}})");
    JAGE_CHECK(has(called, "tone") && called.find("\"isError\":true") == std::string::npos);
    const std::string project = s.project_folder();
    const struct { std::vector<std::string_view> cli; const char* command; j::Value params; } twins[] = {
        {{"package", "list", "--project", project, "--json"}, "package.list", obj({})},
        {{"package", "search", "--project", project, "--json"}, "package.search", obj({})},
        {{"package", "info", "tone", "--project", project, "--json"}, "package.info", obj({{"package", j::Value("tone")}})},
        {{"package", "outdated", "--project", project, "--json"}, "package.outdated", obj({})},
        {{"package", "verify", "--project", project, "--json"}, "package.verify", obj({})},
    };
    for (const auto& twin : twins) {
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, twin.cli, r, {}, w.environment()) && r.exit_code == 0);
        j::Value from_cli;
        j::ParseError perr;
        JAGE_CHECK(j::parse(r.stdout_text, from_cli, perr));
        const ed::CommandResult from_editor = s.run(twin.command, twin.params);
        const bool same = from_editor.ok && j::write(from_cli) == j::write(from_editor.value);
        if (!same) std::printf("    %s differs:\n    cli    %s\n    editor %s\n", twin.command, j::write(from_cli).c_str(), from_editor.ok ? j::write(from_editor.value).c_str() : from_editor.error.c_str());
        JAGE_CHECK(same);
    }
    s.shutdown();
}

// Bug: Update sent the version picked in the menu for one package with another package's Update; after a failed restore the page kept the old states.
JAGE_TEST(panels, a_version_picked_for_one_package_never_goes_to_another_and_a_failed_restore_shows_what_it_installed) {
    const NoBatch no_batch;
    PackageWorld w("packages-pick");
    JAGE_CHECK(w.make({pack(w.dir, "bell", "1.0.0"), pack(w.dir, "tone", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error) && s.run("package.add", obj({{"package", j::Value("bell")}})).ok && s.run("package.add", obj({{"package", j::Value("tone")}})).ok);
    JAGE_CHECK(publish(w.feed, {pack(w.dir, "bell", "1.1.0"), pack(w.dir, "bell", "1.2.0"), pack(w.dir, "tone", "1.1.0"), pack(w.dir, "tone", "1.2.0")}, w.home));
    Page page(s);
    JAGE_CHECK(click(page.rebuild(), "packages-check") && click(page.rebuild(), "packages-row-tone"));
    page.rebuild();
    s.finish_background();
    // tone's menu: 1.1.0 picked and not sent
    jage::ui::Element* menu = page.rebuild().find("packages-version");
    JAGE_CHECK(menu != nullptr && menu->on_change);
    if (menu == nullptr || !menu->on_change) return;
    menu->set_selected_index(1);
    menu->on_change(*menu);
    // bell selected: its Update takes its newest candidate, and tone keeps its version
    JAGE_CHECK(click(page.rebuild(), "packages-row-bell"));
    page.rebuild();
    s.finish_background();
    JAGE_CHECK(click(page.rebuild(), "packages-update"));
    JAGE_CHECK(listed_version(s, "bell") == "1.2.0" && listed_version(s, "tone") == "1.0.0");

    // a restore that misses bell installs tone: the page lists tone installed and bell missing after the failure
    JAGE_CHECK(p::remove_directory(w.store));
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(w.feed, files));
    for (const p::FileInfo& f : files)
        if (f.name.starts_with("bell")) JAGE_CHECK(p::remove_file(p::join(w.feed, f.name)));
    JAGE_CHECK(click(page.root(), "packages-refresh"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "missing" && click(page.root(), "packages-restore"));
    JAGE_CHECK(text_at(page.rebuild(), "packages-state-tone") == "ok" && text_at(page.root(), "packages-state-bell") == "missing");
    JAGE_CHECK(has(text_at(page.root(), "packages-operation-error"), "Restore packages: "));
    s.shutdown();
}

// Bug: a feed that does not answer froze the editor: search and info ran on the UI thread, and remove, link and unlink ignored the group package.
JAGE_TEST(panels, the_packages_page_reads_no_feed_on_the_ui_thread_and_runs_one_package_change_at_a_time) {
    const NoBatch no_batch;
    PackageWorld w("packages-slow");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error) && s.run("package.add", obj({{"package", j::Value("tone")}})).ok);
    // a stand-in feed service that holds every request until the test lets it answer
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool hold = true;
        int answered = 0;
    } gate;
    http::Server slow;
    std::atomic<bool> stop{false};
    JAGE_CHECK(slow.listen("127.0.0.1", 0, nullptr, error));
    jage::test::Thread serving([&] {
        slow.run(
            [&](const http::Request&, http::Response& res) {
                std::unique_lock lock(gate.mutex);
                gate.changed.wait(lock, [&] { return !gate.hold; });
                ++gate.answered;
                res.status = 404;
            },
            [](const http::Request&, std::uint64_t, http::Response&) { return 0; }, http::ServerOptions{}, [&] { return stop.load(); });
    });
    const std::string token = p::join(w.dir, "token.txt");
    const std::string_view token_text = "stand-in-token";
    JAGE_CHECK(p::create_private(token, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(token_text.data()), token_text.size())) && b::add_feed_source(w.home, b::FeedSource{"slow", "http://127.0.0.1:" + std::to_string(slow.port()), token, {}}, error));
    const auto release = [&] {
        { const std::lock_guard lock(gate.mutex); gate.hold = false; }
        gate.changed.notify_all();
    };

    // the page's frame bound as a state: each build returns while the stand-in still holds the read it started
    Page page(s);
    s.frame_loop = true;
    JAGE_CHECK(click(page.rebuild(), "packages-check"));
    JAGE_CHECK(page.rebuild().find("packages-reading") != nullptr && s.background_running("package-search") && page.root().find("packages-available") == nullptr);
    JAGE_CHECK(click(page.root(), "packages-row-tone"));
    JAGE_CHECK(page.rebuild().find("packages-versions-reading") != nullptr && s.background_running("package-info"));
    // the palette's search reads off the UI thread too and answers at once
    const ed::CommandResult searched = s.run("package.outdated");
    JAGE_CHECK(searched.ok && searched.value.find("background") != nullptr && s.background_running("package-outdated"));
    { const std::lock_guard lock(gate.mutex); JAGE_CHECK(gate.answered == 0); }
    // an update that waits on the stand-in holds the group: Remove is refused with its title, and so is a second operation
    JAGE_CHECK(s.run("package.update", obj({{"names", j::Value(j::Array{j::Value("tone")})}})).ok);
    const std::uint64_t updating = running_operation(s);
    JAGE_CHECK(updating != 0 && click(page.root(), "packages-remove"));
    JAGE_CHECK(has(text_at(page.rebuild(), "packages-action-error"), "the package operation \"Update packages tone\" is running"));
    JAGE_CHECK(!s.run("package.resolve").ok);
    release();
    JAGE_CHECK(operation_ended(s, updating, p::OperationState::Stage::Succeeded));
    s.finish_background();
    JAGE_CHECK(text_at(page.rebuild(), "packages-available-state-tone").starts_with("in project") && page.root().find("packages-version") != nullptr);
    { const std::lock_guard lock(gate.mutex); JAGE_CHECK(gate.answered >= 4); }

    // Remove with a frame loop is an operation of the group: the page shows it with its Cancel, the group refuses beside it, its end reads the list
    JAGE_CHECK(click(page.root(), "packages-row-tone"));
    page.rebuild();
    JAGE_CHECK(click(page.root(), "packages-remove"));
    const std::uint64_t removing = running_operation(s);
    JAGE_CHECK(removing != 0 && page.rebuild().find("packages-operation-" + std::to_string(removing)) != nullptr);
    const ed::CommandResult beside = s.run("package.resolve");
    JAGE_CHECK(!beside.ok && has(beside.error, "the package operation \"Remove package tone\" is running"));
    JAGE_CHECK(operation_ended(s, removing, p::OperationState::Stage::Succeeded));
    JAGE_CHECK(page.rebuild().find("packages-none") != nullptr && page.root().find("packages-operation-error") == nullptr);

    // a git source's URL stays out of the operation's title, operation.list and the failure line
    const ed::CommandResult git = s.run("package.add", obj({{"git", j::Value("https://reader:secret-word@git.example.invalid/sound/tone.git?x=1")}}));
    const std::uint64_t adding = running_operation(s);
    JAGE_CHECK(git.ok && adding != 0);
    p::OperationState ended;
    JAGE_CHECK(s.operations().wait(adding, -1, ended) && ended.stage == p::OperationState::Stage::Failed && ended.title == "Add package from git at git.example.invalid");
    s.finish_operations();
    const ed::CommandResult listed = s.run("operation.list");
    JAGE_CHECK(listed.ok && j::write(listed.value).find("secret-word") == std::string::npos && j::write(listed.value).find("reader") == std::string::npos);
    JAGE_CHECK(text_at(page.rebuild(), "packages-operation-error").find("secret-word") == std::string::npos);
    s.frame_loop = false;
    stop = true;
    serving.join();
    s.shutdown();
}

// A project whose packages do not read opens with the Packages page in front, its prompt showing.
// Cancel of a remove that waits on a feed: the child stops before it writes, project.json and the lock stay, and the list is read again.
JAGE_TEST(panels, a_cancelled_remove_stops_before_it_writes_and_the_page_reads_the_list_again) {
    const NoBatch no_batch;
    PackageWorld w("packages-remove-cancel");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0"), pack(w.dir, "kit", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error) && s.run("package.add", obj({{"package", j::Value("tone")}})).ok && s.run("package.add", obj({{"package", j::Value("kit")}})).ok);
    // kit's store entry is gone, so the new lock reads the feeds; a stand-in feed service holds its request until the test lets it answer
    JAGE_CHECK(p::remove_directory(p::join(w.store, "kit")));
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool hold = true;
    } gate;
    http::Server slow;
    std::atomic<bool> stop{false};
    JAGE_CHECK(slow.listen("127.0.0.1", 0, nullptr, error));
    jage::test::Thread serving([&] {
        slow.run(
            [&](const http::Request&, http::Response& res) {
                std::unique_lock lock(gate.mutex);
                gate.changed.wait(lock, [&] { return !gate.hold; });
                res.status = 404;
            },
            [](const http::Request&, std::uint64_t, http::Response&) { return 0; }, http::ServerOptions{}, [&] { return stop.load(); });
    });
    const std::string token = p::join(w.dir, "token.txt");
    const std::string_view token_text = "stand-in-token";
    JAGE_CHECK(p::create_private(token, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(token_text.data()), token_text.size())) && b::add_feed_source(w.home, b::FeedSource{"slow", "http://127.0.0.1:" + std::to_string(slow.port()), token, {}}, error));
    std::string rows_before, lock_before;
    JAGE_CHECK(p::read_text(p::join(w.game, "project.json"), rows_before) && p::read_text(p::join(w.game, "packages.lock.json"), lock_before));

    s.frame_loop = true;
    const ed::CommandResult started = s.run("package.remove", obj({{"name", j::Value("tone")}}));
    const std::uint64_t removing = running_operation(s);
    JAGE_CHECK(started.ok && removing != 0);
    p::OperationState o;
    for (int i = 0; i < 600 && o.step.rfind("read feed http", 0) != 0; ++i) (void)s.operations().wait(removing, 100, o);
    JAGE_CHECK(o.step.rfind("read feed http", 0) == 0 && o.cancellable);
    const std::uint64_t listed_before = s.packages_revision();
    // Cancel closes the records; once that is seen the feed answers and the child's next record does not write, so it refuses before its step write
    JAGE_CHECK(s.operations().cancel(removing));
    for (int i = 0; i < 300 && !o.stopping; ++i) (void)s.operations().wait(removing, 100, o);
    JAGE_CHECK(o.stopping && o.stage == p::OperationState::Stage::Running);
    { const std::lock_guard lock(gate.mutex); gate.hold = false; }
    gate.changed.notify_all();
    JAGE_CHECK(operation_ended(s, removing, p::OperationState::Stage::Cancelled));
    std::string rows_after, lock_after;
    JAGE_CHECK(p::read_text(p::join(w.game, "project.json"), rows_after) && p::read_text(p::join(w.game, "packages.lock.json"), lock_after));
    JAGE_CHECK(rows_after == rows_before && lock_after == lock_before);
    JAGE_CHECK(s.packages_revision() > listed_before);
    JAGE_CHECK(listed_version(s, "tone") == "1.0.0");
    s.frame_loop = false;
    stop = true;
    serving.join();
    s.shutdown();
}

// Past its step write a package operation shows it in place of Cancel, operation.cancel refuses it, and operation.list says it is not cancellable.
JAGE_TEST(panels, a_package_operation_past_its_write_step_cannot_be_cancelled) {
    const NoBatch no_batch;
    const jage::test::TempDir temp("packages-committing", false);
    const std::string game = p::join(temp.path(), "game"), gate = p::join(temp.path(), "gate");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    const EnvVar gate_var("JAGE_TEST_PACKAGE_GATE", gate);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = p::executable_path();
    JAGE_CHECK(s.open_project(game, error));
    s.frame_loop = true;
    JAGE_CHECK(s.run("package.remove", obj({{"name", j::Value("tone")}})).ok);
    const std::uint64_t removing = running_operation(s);
    p::OperationState o;
    for (int i = 0; i < 300 && o.step != "write"; ++i) (void)s.operations().wait(removing, 100, o);
    JAGE_CHECK(removing != 0 && o.step == "write" && !o.cancellable);
    const std::string id = std::to_string(removing);
    Page page(s);
    JAGE_CHECK(text_at(page.rebuild(), "packages-committing-" + id) == "writing, cannot be cancelled" && page.root().find("packages-cancel-" + id) == nullptr);
    const ed::CommandResult refused = s.run("operation.cancel", obj({{"id", j::Value(removing)}}));
    JAGE_CHECK(!refused.ok && refused.error == "\"Remove package tone\" is writing the project and cannot be cancelled: it ends by itself");
    const ed::CommandResult listed = s.run("operation.list");
    bool not_cancellable = false;
    if (const j::Value* all = listed.value.find("operations"))
        for (const j::Value& op : all->as_array())
            if (op.find("id")->as_uint() == removing) not_cancellable = op.find("cancellable") != nullptr && !op.find("cancellable")->as_bool();
    JAGE_CHECK(not_cancellable);
    JAGE_CHECK(write(gate, "go"));
    JAGE_CHECK(operation_ended(s, removing, p::OperationState::Stage::Succeeded));
    s.frame_loop = false;
    s.shutdown();
}

JAGE_TEST(panels, a_project_whose_packages_do_not_read_opens_with_the_packages_page_in_front) {
    const NoBatch no_batch;
    PackageWorld w("packages-front");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    JAGE_CHECK(cli({"package", "add", "tone", "--project", w.game}, w.environment()).exit_code == 0);
    JAGE_CHECK(p::remove_file(p::join(w.game, "packages.lock.json")));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    JAGE_CHECK(app.main_window().doc->root().find("packages-open") == nullptr);
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(w.game)}})).ok && !s.package_refusal().empty());
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    JAGE_CHECK(app.main_window().doc->root().find("packages-open") != nullptr);
}

// A feed folder the caller may only read reached the jage child that adds from it as a path outside its confinement: the add failed.
JAGE_TEST(panels, a_package_added_over_mcp_from_a_feed_the_caller_may_only_read_takes_it_as_an_input) {
    const NoBatch no_batch;
    PackageWorld w("packages-read-feed");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error));
    const std::string before = folder_state(w.feed);
    ed::McpServer server(s, ed::ToolSurface::Full, {{}, {w.feed}});
    const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
                                  {"params", obj({{"name", j::Value("package.add")}, {"arguments", obj({{"package", j::Value("tone")}, {"from", j::Value(j::Array{j::Value(w.feed)})}})}})}});
    const std::string answer = server.handle(j::write(request));
    if (answer.find("\"isError\":false") == std::string::npos) std::printf("    %s\n", answer.c_str());
    JAGE_CHECK(answer.find("\"isError\":false") != std::string::npos && listed_version(s, "tone") == "1.0.0");
    JAGE_CHECK(folder_state(w.feed) == before);
}

// Bug: over MCP the package command left the .csproj behind a linked source/ alone, and the C# build its end starts wrote it a moment later.
JAGE_TEST(panels, the_csharp_build_after_an_mcp_callers_package_change_is_held_as_the_call) {
    const NoBatch no_batch;
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    PackageWorld w("packages-held");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    const std::string drive = p::join(w.dir, "drive"), csproj = p::join(drive, "Game.csproj");
    JAGE_CHECK(p::create_directories(drive) && p::write_text(csproj, "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup>\n    <AssemblyName>Game</AssemblyName>\n  </PropertyGroup>\n  <ItemGroup Label=\"JagePackages\">\n  </ItemGroup>\n</Project>\n"));
    // a new project has the folder already
    if (!p::remove_directory(p::join(w.game, "source")) || !p::create_directory_link(drive, p::join(w.game, "source"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(s.open_project(w.game, error));
    const std::string before = folder_state(drive);
    ed::McpServer server(s, ed::ToolSurface::Full, {{}, {w.feed}});
    const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
                                  {"params", obj({{"name", j::Value("package.add")}, {"arguments", obj({{"package", j::Value("tone")}, {"from", j::Value(j::Array{j::Value(w.feed)})}})}})}});
    s.frame_loop = true;
    const std::string answer = server.handle(j::write(request));
    const std::uint64_t running = running_operation(s);
    if (running == 0) std::printf("    %s\n", answer.c_str());
    JAGE_CHECK(running != 0);
    p::OperationState ended;
    JAGE_CHECK(s.operations().wait(running, -1, ended));
    if (ended.error.find("goes through the link") == std::string::npos) std::printf("    the add ended %s: %s\n", std::string(p::stage_name(ended.stage)).c_str(), ended.error.c_str());
    JAGE_CHECK(folder_state(drive) == before);
    // a later frame: the packages reload and the build starts, outside the call
    s.finish_operations();
    JAGE_CHECK(s.background_running("package-code"));
    s.finish_background();
    JAGE_CHECK(folder_state(drive) == before);
    const bool named = std::any_of(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("goes through the link") != std::string::npos; });
    if (!named) for (const ed::ConsoleEntry& e : s.console()) std::printf("    %s\n", e.message.c_str());
    JAGE_CHECK(named);
    // a person's command writes it through the link they made
    s.frame_loop = false;
    const ed::CommandResult person = s.run("package.resolve");
    if (!person.ok) std::printf("    %s\n", person.error.c_str());
    std::string text;
    JAGE_CHECK(person.ok && p::read_text(csproj, text) && text.find("JagePackages") == std::string::npos);
}

// The operation ends after the call returned: whether the project's C# builds with the new package is the call's to say, not the frame's.
JAGE_TEST(panels, a_package_added_by_a_caller_without_project_code_builds_none) {
    const NoBatch no_batch;
    PackageWorld w("packages-no-code");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0"), pack(w.dir, "bell", "1.0.0"), pack(w.dir, "chime", "1.0.0")}));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    JAGE_CHECK(s.open_project(w.game, error) && p::create_directories(p::join(w.game, "source")) && p::write_text(p::join(w.game, "source/Game.csproj"), "no project file"));
    s.frame_loop = true;
    ed::McpServer closed(s, ed::ToolSurface::Full, {{}, {w.feed}, true}), open(s, ed::ToolSurface::Full, {{}, {w.feed}});
    const auto add = [&](ed::McpServer& server, const char* name) {
        const std::string answer = server.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
            {"params", obj({{"name", j::Value("package.add")}, {"arguments", obj({{"package", j::Value(name)}, {"from", j::Value(j::Array{j::Value(w.feed)})}})}})}})));
        if (answer.find("\"isError\":false") == std::string::npos) std::printf("    %s\n", answer.c_str());
        return operation_ended(s, running_operation(s), p::OperationState::Stage::Succeeded);
    };
    JAGE_CHECK(add(closed, "tone") && listed_version(s, "tone") == "1.0.0" && !s.background_running("package-code"));
    JAGE_CHECK(add(open, "bell") && listed_version(s, "bell") == "1.0.0" && s.background_running("package-code"));
    s.finish_background();
    // Bug: a source folder that could not be read to its end passed for one without code, and the game's C# kept the packages of before
    JAGE_CHECK(p::write_text(p::join(w.game, "source/Beside.txt"), "x"));
    p::detail::set_look_fault([](std::string_view path) { return path.ends_with("/repo/game/source/Game.csproj"); });
    const bool added = add(open, "chime"), builds = s.background_running("package-code");
    p::detail::set_look_fault(nullptr);
    JAGE_CHECK(added && builds);
    s.finish_background();
    s.shutdown();
}

// When a linked source folder is read-only to an MCP caller, both the package add and its C# build name the link and leave it untouched.
JAGE_TEST(panels, the_csharp_build_after_an_mcp_callers_package_change_names_a_readonly_link) {
    const NoBatch no_batch;
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    PackageWorld w("packages-held-ro");
    JAGE_CHECK(w.make({pack(w.dir, "tone", "1.0.0")}));
    const std::string drive = p::join(w.dir, "drive"), csproj = p::join(drive, "Game.csproj");
    JAGE_CHECK(p::create_directories(drive) && p::write_text(csproj, "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup>\n    <AssemblyName>Game</AssemblyName>\n  </PropertyGroup>\n  <ItemGroup Label=\"JagePackages\">\n  </ItemGroup>\n</Project>\n"));
    if (!p::remove_directory(p::join(w.game, "source")) || !p::create_directory_link(drive, p::join(w.game, "source"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(s.open_project(w.game, error));
    const std::string before = folder_state(drive);
    ed::McpServer server(s, ed::ToolSurface::Full, {{}, {w.feed, drive}});
    const j::Value request = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
                                  {"params", obj({{"name", j::Value("package.add")}, {"arguments", obj({{"package", j::Value("tone")}, {"from", j::Value(j::Array{j::Value(w.feed)})}})}})}});
    s.frame_loop = true;
    const std::string answer = server.handle(j::write(request));
    const std::uint64_t running = running_operation(s);
    if (running == 0) std::printf("    %s\n", answer.c_str());
    JAGE_CHECK(running != 0);
    p::OperationState ended;
    JAGE_CHECK(s.operations().wait(running, -1, ended));
    JAGE_CHECK(ended.error.find("goes through the link") != std::string::npos);
    JAGE_CHECK(folder_state(drive) == before);
    s.finish_operations();
    JAGE_CHECK(s.background_running("package-code"));
    s.finish_background();
    JAGE_CHECK(folder_state(drive) == before);
    const bool named = std::any_of(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("goes through the link") != std::string::npos; });
    JAGE_CHECK(named);
    s.frame_loop = false;
    const ed::CommandResult person = s.run("package.resolve");
    std::string text;
    JAGE_CHECK(person.ok && p::read_text(csproj, text) && text.find("JagePackages") == std::string::npos);
}
