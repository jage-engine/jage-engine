#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "asset_text.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

// A deleted object's name where its scene does not reach: other scenes, prefabs, and the tracks of a sequence (manual 14, "Names in other files").
namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;
using j::Object;
using j::Value;

constexpr std::uint64_t kDoor = 0x1111222233330001ull, kWatcher = 0x1111222233330002ull, kLamp = 0x1111222233330003ull;
constexpr std::string_view kShot = "shots/ramp.sequence.json", kShotFile = "assets/shots/ramp.sequence.json";

// The member at a path of keys and indices; a null value where there is none.
const Value& at(const Value& v, std::string_view path) {
    static const Value none;
    const Value* now = &v;
    while (!path.empty()) {
        const std::string_view key = path.substr(0, path.find('/'));
        path.remove_prefix(std::min(path.size(), key.size() + 1));
        if (now->type() == j::Type::Array) {
            const std::size_t i = static_cast<std::size_t>(key.front() - '0');
            if (i >= now->as_array().size()) return none;
            now = &now->as_array()[i];
        } else {
            now = now->type() == j::Type::Object ? now->find(key) : nullptr;
            if (now == nullptr) return none;
        }
    }
    return *now;
}
std::string text(const Value& v, std::string_view path) { const Value& x = at(v, path); return x.type() == j::Type::String ? x.as_string() : std::string(); }
std::size_t size(const Value& v, std::string_view path) { const Value& x = at(v, path); return x.type() == j::Type::Array ? x.as_array().size() : 0; }
Value json(std::string_view s) {
    Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(s, v, e));
    return v;
}
Value names(std::uint64_t id) { return json("{\"group\": \"" + sc::stable_ref_text(id) + "\", \"level\": 0}"); }

std::string document_folder(const std::string& root, std::string_view name) {
    sc::Project project;
    std::string error, folder;
    JAGE_CHECK(project.open(root, error) && project.scene_path(name, "", folder, error));
    return folder;
}
// Writes a document of the project with what `fill` puts into it; kind: "scene", "prefab" or "world".
void write(const std::string& root, std::string_view name, std::string_view kind, const std::function<void(sc::Document&)>& fill) {
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    if (project.document(name) == nullptr) JAGE_CHECK(project.add_document(name, kind) && project.save(error));
    sc::Document doc;
    doc.set_name(name);
    doc.set_prefab(kind == "prefab");
    if (kind == "world") doc.set_kind(sc::DocumentKind::World);
    fill(doc);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.save_document(name, doc, issues, error));
}
// A scene whose Watcher names the object with this id.
void write_watcher(const std::string& root, std::string_view name, std::uint64_t id) {
    write(root, name, "scene", [&](sc::Document& doc) { doc.create("Watcher", {}, {}, kWatcher).components["LodMember"] = names(id); });
}
std::map<std::string, std::string> files(const std::string& root) {
    std::map<std::string, std::string> out;
    std::vector<std::string> folders{"scenes", "prefabs", "assets"};
    while (!folders.empty()) {
        const std::string folder = folders.back();
        folders.pop_back();
        std::vector<p::FileInfo> entries;
        (void)p::list_directory(p::join(root, folder), entries);
        for (const p::FileInfo& e : entries) {
            const std::string path = folder + "/" + std::string(e.name);
            if (e.directory) folders.push_back(path); else (void)p::read_text(p::join(root, path), out[path]);
        }
    }
    return out;
}

// main holds a Door and the Director of a sequence that plays two tracks on it; "other" has a Watcher that names the Door.
struct Stage {
    jage::test::TempDir dir;
    ed::Session s;
    explicit Stage(std::string_view tag, bool sequence = true) : dir(tag, false) {
        std::string error;
        s.autosave_enabled = false;
        s.install_console_sink();
        JAGE_CHECK(sc::Project::create(dir.path(), "demo", error));
        write(dir.path(), "main", "scene", [](sc::Document& doc) { doc.create("Door", {}, {}, kDoor); doc.create("Director", {}); });
        write_watcher(dir.path(), "other", kDoor);
        JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
        if (!sequence) return;
        const auto run = [&](std::string_view command, std::string_view params) {
            Value v = json(params);
            v.set("path", Value(kShot));
            const ed::CommandResult r = s.run(command, v);
            jage::test::check(r.ok, r.error);
        };
        run("sequence.new", R"({"duration_ns": 100, "frame_rate": 30})");
        run("sequence.binding.add", R"({"value": {"name": "door", "kind": "scene"}})");
        run("sequence.track.add", R"({"value": {"id": 7, "type": "property", "target": "door", "path": "Transform.position.x"}})");
        run("sequence.track.add", R"({"value": {"id": 9, "type": "transform", "target": "door"}})");
        run("sequence.director.bind", "{\"name\": \"door\", \"director\": \"" + id("Director") + "\", \"id\": \"" + id("Door") + "\"}");
        JAGE_CHECK(s.run("scene.save-all").ok);
    }
    [[nodiscard]] std::string id(std::string_view name) { const sc::Entity* e = s.active()->doc->find_name(name); return e != nullptr ? e->id.str() : std::string(); }
    ed::CommandResult remove(std::string_view name) { return s.run("entity.delete", Value(Object{{"id", Value(id(name))}})); }
    ed::CommandResult empty() { return s.run("scene.empty_dead_names"); }
    [[nodiscard]] bool save() { return s.run("scene.save").ok; }
    // What the Watcher of a document that is open names.
    [[nodiscard]] std::string named(std::string_view document) {
        const ed::OpenDocument* const d = s.document(document);
        const sc::Entity* const e = d != nullptr ? d->doc->find_name("Watcher") : nullptr;
        return e != nullptr && e->components.contains("LodMember") ? text(e->components.at("LodMember"), "group") : "not open";
    }
    [[nodiscard]] std::ptrdiff_t lines(std::string_view what) const { return std::ranges::count_if(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.contains(what); }); }
};
const std::string kDoorRef = sc::stable_ref_text(kDoor);

std::int64_t count(const ed::CommandResult& r) { return r.ok && at(r.value, "count").type() != j::Type::Null ? at(r.value, "count").as_int() : -1; }
// A project whose main scene has the instance Lamp of a prefab with a Bulb, and whose scene "near" names that bulb.
constexpr std::uint64_t kBulb = 0x4444555566660001ull;
const std::uint64_t kBulbOfLamp = sc::instance_stable_id(kLamp, kBulb);
void add_instance(sc::Document& doc, std::string_view name, std::uint64_t stable, std::string_view prefab, sc::LocalId parent = {}) {
    doc.create(name, parent, {}, stable).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{std::string(prefab), {}});
}
void write_lamp(const std::string& root) {
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    write(root, "lamp", "prefab", [](sc::Document& doc) { const sc::LocalId top = doc.create("Lamp", {}).id; doc.create("Bulb", top, {}, kBulb); });
    write(root, "main", "scene", [](sc::Document& doc) { add_instance(doc, "Lamp", kLamp, "prefabs/lamp"); });
    write_watcher(root, "near", kBulbOfLamp);
}
void unlist(const std::string& root, std::string_view name) {
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error) && project.remove_document(name) && project.save(error));
}
// The path of the object file of a document with this text in it.
std::string object_file(const std::string& root, std::string_view name, std::string_view what) {
    const std::string objects = p::join(document_folder(root, name), "objects");
    std::vector<p::FileInfo> entries;
    std::string content;
    (void)p::list_directory(objects, entries);
    for (const p::FileInfo& e : entries) if (const std::string file = p::join(objects, e.name); p::read_text(file, content) && content.contains(what)) return file;
    return {};
}
// A look in a window, held in its job until `release`.
struct HeldLook {
    ed::Session& s;
    std::atomic<bool> release{false}, reached{false};
    std::atomic<std::uint64_t> thread{0};
    explicit HeldLook(ed::Session& session) : s(session) {}
    ~HeldLook() { release = true; ed::text_refs::set_text_search_mid_hook(s, {}); }
    void arm() {
        release = reached = false;
        ed::text_refs::set_text_search_mid_hook(s, [this](std::size_t, std::size_t) {
            thread.store(p::current_thread_id(), std::memory_order_release);
            reached.store(true, std::memory_order_release);
            const jage::test::HangDeadline wait(30);
            while (wait.open() && !release.load(std::memory_order_acquire)) p::sleep_ns(1'000'000);
        });
    }
};
[[nodiscard]] bool settle(ed::Session& s, const std::function<bool()>& done) {
    const jage::test::HangDeadline wait(30);
    while (wait.open() && !done()) { s.finish_ended_background(); p::sleep_ns(1'000'000); }
    return done();
}
// scene.empty_dead_names in a window whose person says Yes; `edit` runs while the files are looked at again.
ed::CommandResult edited_after_the_yes(ed::Session& s, HeldLook& look, const std::function<void()>& edit) {
    s.ask_empty_names = [&](const std::string&) { look.arm(); return true; };
    look.release = true;
    look.reached = false;
    const ed::CommandResult asked = s.run("scene.empty_dead_names");
    JAGE_CHECK(asked.ok && asked.later && settle(s, [&] { return look.reached.load(std::memory_order_acquire) && !look.release.load(std::memory_order_acquire); }));
    edit();
    look.release = true;
    ed::CommandResult ended;
    JAGE_CHECK(settle(s, [&] { return asked.later && asked.later(s, ended); }));
    s.ask_empty_names = nullptr;
    return ended;
}
}  // namespace

// Bug: an object that a sequence plays on and another scene names was deleted without a word, and both kept naming it.
JAGE_TEST(names_elsewhere, a_delete_names_the_files_and_tracks_and_one_undo_brings_the_object_and_every_name_back) {
    Stage g("names-elsewhere");
    const std::map<std::string, std::string> before = files(g.dir.path());
    const ed::CommandResult gone = g.remove("Door");
    const Value& where = at(gone.value, "elsewhere");
    JAGE_CHECK(gone.ok && size(gone.value, "emptied") == 1 && at(where, "finished").type() == j::Type::Bool && at(where, "finished").as_bool());
    JAGE_CHECK(size(where, "fields") == 1 && text(where, "fields/0/document") == "other" && text(where, "fields/0/field") == "LodMember.group" && text(where, "fields/0/named") == kDoorRef);
    JAGE_CHECK(text(where, "fields/0/file").starts_with("scenes/other/objects/") && before.contains(text(where, "fields/0/file")));
    JAGE_CHECK(size(where, "left") == 1 && text(where, "left/0/file") == kShotFile && text(where, "left/0/binding") == "door" && text(where, "left/0/entity") == "Director" && !text(where, "left/0/why").empty());
    JAGE_CHECK(size(where, "left/0/tracks") == 2 && text(where, "left/0/tracks/0/id") == "7" && text(where, "left/0/tracks/0/type") == "property" && text(where, "left/0/tracks/1/id") == "9");
    JAGE_CHECK(g.lines("names Door, which was deleted: scenes/other/objects/") == 1 && g.lines("Tracks lost their object Door: assets/shots/ramp.sequence.json, 2 tracks on door (property 7, transform 9)") == 1);
    JAGE_CHECK(g.s.document("other") == nullptr);

    const ed::CommandResult emptied = g.save() ? g.empty() : ed::CommandResult{};
    JAGE_CHECK(emptied.ok && at(emptied.value, "count").type() != j::Type::Null && at(emptied.value, "count").as_int() == 1 && at(emptied.value, "emptied").as_bool() && text(emptied.value, "fields/0/document") == "other");
    JAGE_CHECK(size(emptied.value, "left") == 1 && text(emptied.value, "left/0/file") == kShotFile && !text(emptied.value, "left/0/why").empty());
    JAGE_CHECK(g.named("other").empty() && g.s.active()->name == "main" && g.s.run("scene.save-all").ok);
    std::map<std::string, std::string> after = files(g.dir.path());
    JAGE_CHECK(after[std::string(kShotFile)] == before.at(std::string(kShotFile)) && after != before);

    // one step: the object, its director's row and the other file's field
    JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Door").empty() && g.named("other") == kDoorRef);
    JAGE_CHECK(g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
    JAGE_CHECK(g.s.run("edit.redo").ok && g.id("Door").empty() && g.named("other").empty() && g.s.run("scene.save-all").ok && files(g.dir.path()) == after);
    JAGE_CHECK(at(g.empty().value, "count").as_int() == 0);
}

JAGE_TEST(names_elsewhere, mcp_and_the_command_line_give_the_sessions_answer) {
    Stage one("names-elsewhere-session"), two("names-elsewhere-mcp"), three("names-elsewhere-cli");  // the same objects with the same ids
    ed::McpServer server(two.s);
    const auto call = [&](ed::McpServer& to, std::string_view name, Object arguments) {
        const Value reply = json(to.handle(j::write(Value(Object{{"jsonrpc", Value("2.0")}, {"id", Value(1)}, {"method", Value("tools/call")}, {"params", Value(Object{{"name", Value(name)}, {"arguments", Value(std::move(arguments))}})}}))));
        return json(text(reply, "result/content/0/text"));
    };
    const auto tool = [&](std::string_view name, Object arguments) { return call(server, name, std::move(arguments)); };
    const auto cli = [&](std::string_view name, const std::string& param) {
        std::vector<std::string_view> args{"edit", name, "--project", three.dir.path(), "--scene", "main"};
        if (!param.empty()) args.push_back(param);
        p::ProcessResult r;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r));
        return json(r.stdout_text.substr(std::min(r.stdout_text.find('{'), r.stdout_text.size())));
    };
    // open there, closed for the command line
    for (Stage* g : {&one, &two}) { std::string error; JAGE_CHECK(g->s.load_scene("other", false, error) != nullptr); }
    std::vector<std::string> said;
    const auto same = [&] { const bool all = said.size() == 3 && said[0] == said[2] && said[1] == said[2]; if (!all) for (const std::string& x : said) std::printf("    %s\n", x.c_str()); return all; };
    const auto keep = [&](const Value& v) { said.push_back(j::write_line(at(v, "elsewhere"))); };
    keep(cli("entity.delete", "id=" + three.id("Door")));
    keep(tool("entity.delete", Object{{"id", Value(two.id("Door"))}}));
    keep(one.remove("Door").value);
    JAGE_CHECK(same() && said[2].contains("ramp.sequence.json") && said[2].contains("LodMember.group") && said[2].contains("in one jage edit replay"));
    // a session that did not delete it leaves the name and says why: each command of `jage edit` is a session of its own
    JAGE_CHECK(one.save() && two.save());
    ed::Session other_one, other_two;
    std::string error;
    for (const auto& [s, g] : {std::pair<ed::Session*, Stage*>{&other_one, &one}, {&other_two, &two}}) {
        s->autosave_enabled = false;
        JAGE_CHECK(s->open_project(g->dir.path(), error) && s->open_scene("main", error) != nullptr);
    }
    ed::McpServer other_server(other_two);
    said = {j::write_line(cli("scene.empty_dead_names", {})), j::write_line(call(other_server, "scene.empty_dead_names", {})), j::write_line(other_one.run("scene.empty_dead_names").value)};
    JAGE_CHECK(same() && said[2].contains("\"count\":0") && said[2].contains("nothing in the project has this id, but this session did not delete its object") && said[2].contains("ramp.sequence.json"));
    // the session that did empties it, and so does a log that the command line replays
    Stage log("names-elsewhere-log");
    const std::string steps = "{\"command\": \"entity.delete\", \"params\": {\"id\": \"" + log.id("Door") + "\"}}\n{\"command\": \"scene.save-all\", \"params\": {}}\n{\"command\": \"scene.empty_dead_names\", \"params\": {}}\n";
    const std::string file = p::join(log.dir.path(), "steps.log");
    p::ProcessResult ran;
    const std::vector<std::string_view> args{"edit", "replay", file, "--project", log.dir.path(), "--scene", "main"};
    JAGE_CHECK(p::write_text(file, steps) && jage::test::run_process(JAGE_CLI_BINARY, args, ran));
    const std::string emptied = j::write_line(tool("scene.empty_dead_names", {}));
    JAGE_CHECK(emptied == j::write_line(one.empty().value) && emptied.contains("\"count\":1") && one.named("other").empty() && two.named("other").empty());
    sc::Document written;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(written.load(document_folder(log.dir.path(), "other"), issues) && text(written.find_name("Watcher")->components.at("LodMember"), "group").empty());
}

// A copied scene has the ids of the one it was copied from: its names mean its own objects, and a third scene's may mean either.
JAGE_TEST(names_elsewhere, a_name_is_left_alone_while_another_scene_has_an_object_with_the_same_id) {
    Stage g("names-elsewhere-copy", false);
    write(g.dir.path(), "copy", "scene", [](sc::Document& doc) { doc.create("Door", {}, {}, kDoor); doc.create("Watcher", {}, {}, kWatcher).components["LodMember"] = names(kDoor); });
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    const std::map<std::string, std::string> before = files(g.dir.path());
    const ed::CommandResult gone = g.remove("Door");
    const Value& where = at(gone.value, "elsewhere");
    JAGE_CHECK(gone.ok && size(where, "fields") == 0 && size(where, "left") == 1);
    JAGE_CHECK(text(where, "left/0/why") == "copy has an object with the same id, which it may name as well" && text(where, "left/0/fields/0/document") == "other");
    JAGE_CHECK(g.save() && count(g.empty()) == 0 && g.s.run("edit.undo").ok && g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
}

JAGE_TEST(names_elsewhere, a_file_that_cannot_be_written_or_read_is_left_alone_with_the_reason) {
    Stage g("names-elsewhere-held", false);
    write(g.dir.path(), "conflict", "scene", [](sc::Document& doc) { doc.create("Sound", {}); doc.create("Watcher", {}, {}, kWatcher).components["LodMember"] = names(kDoor); });
    std::string error, whole;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    std::string held, broken;
    for (const auto& [path, content] : files(g.dir.path())) {
        if (path.starts_with("scenes/other/objects/")) held = path;
        if (path.starts_with("scenes/conflict/objects/") && content.contains("Watcher")) { broken = path; whole = content; }
    }
    JAGE_CHECK(p::write_text(p::join(g.dir.path(), broken), "<<<<<<< HEAD\n" + whole + "=======\n" + whole + ">>>>>>> theirs\n"));
    JAGE_CHECK(p::set_read_only(p::join(g.dir.path(), held)));
    const bool locked = !p::writable(p::join(g.dir.path(), held));  // an administrator may write it all the same
    const std::map<std::string, std::string> before = files(g.dir.path());
    const auto why = [](const Value& v, std::string_view file) {
        for (std::size_t i = 0; i < size(v, "left") && i < 10; ++i) if (const std::string n = "left/" + std::to_string(i); text(v, n + "/file") == file) return text(v, n + "/why");
        return std::string();
    };
    const ed::CommandResult gone = g.remove("Door");
    const Value& where = at(gone.value, "elsewhere");
    JAGE_CHECK(gone.ok && why(where, broken).contains("merge conflict") && (!locked || (why(where, held) == "the file is read-only" && size(where, "fields") == 0)));
    const ed::CommandResult asked = g.save() ? g.empty() : ed::CommandResult{};
    JAGE_CHECK(asked.ok && why(asked.value, broken).contains("merge conflict") && (!locked || (why(asked.value, held) == "the file is read-only" && at(asked.value, "count").as_int() == 0)));
    JAGE_CHECK(g.s.run("edit.undo").ok && g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
}

// A scene open in another tab is changed there, beside its unsaved edits, and an undo leaves what was edited since.
JAGE_TEST(names_elsewhere, an_open_scene_is_changed_where_it_is_open_and_keeps_what_was_edited_since) {
    Stage g("names-elsewhere-open", false);
    std::string error;
    const auto watcher = [&] { return g.s.document("other")->doc->find_name("Watcher")->id; };
    JAGE_CHECK(g.s.load_scene("other", false, error) != nullptr);
    g.s.set_active("other");
    JAGE_CHECK(g.s.apply(sc::cmd_create("Unsaved", {})).ok);
    g.s.set_active("main");
    const ed::CommandResult gone = g.remove("Door");
    JAGE_CHECK(size(gone.value, "elsewhere/fields") == 1 && g.named("other") == kDoorRef);
    JAGE_CHECK(g.save() && count(g.empty()) == 1 && g.named("other").empty() && g.s.document("other")->doc->find_name("Unsaved") != nullptr);
    JAGE_CHECK(g.s.run("edit.undo").ok && g.named("other") == kDoorRef && g.s.document("other")->doc->find_name("Unsaved") != nullptr);
    JAGE_CHECK(g.s.run("edit.redo").ok && g.named("other").empty());
    g.s.set_active("other");
    JAGE_CHECK(g.s.apply(sc::cmd_set_component(watcher(), "LodMember", names(kLamp))).ok);
    g.s.set_active("main");
    JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Door").empty() && g.named("other") == sc::stable_ref_text(kLamp) && g.lines("1 field of other changed since and keeps what is there now") == 1);
}

JAGE_TEST(names_elsewhere, an_undo_opens_the_other_scene_again_when_it_was_closed_since) {
    Stage g("names-elsewhere-closed", false);
    const std::map<std::string, std::string> before = files(g.dir.path());
    JAGE_CHECK(g.remove("Door").ok && g.save() && count(g.empty()) == 1 && g.s.run("scene.save-all").ok);
    JAGE_CHECK(g.s.run("scene.close", Value(Object{{"name", Value("other")}})).ok && g.s.document("other") == nullptr);
    JAGE_CHECK(g.s.active() != nullptr && g.s.active()->name == "main" && g.s.run("edit.undo").ok && g.named("other") == kDoorRef);
    JAGE_CHECK(g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
}

// A name of an object inside a prefab instance: gone with the instance, or with the object in the prefab once that is saved.
JAGE_TEST(names_elsewhere, a_name_of_a_part_of_an_instance_goes_with_the_instance_and_with_the_part) {
    const jage::test::TempDir dir("names-elsewhere-prefab", false);
    std::string error;
    constexpr std::uint64_t kInRoom = 0x4444555566660002ull, kRoom = 0x4444555566660003ull;
    write_lamp(dir.path());
    write(dir.path(), "room", "prefab", [&](sc::Document& doc) { const sc::LocalId root = doc.create("Room", {}).id; add_instance(doc, "Lamp in the room", kInRoom, "prefabs/lamp", root); });
    write(dir.path(), "main", "scene", [&](sc::Document& doc) { add_instance(doc, "Lamp", kLamp, "prefabs/lamp"); add_instance(doc, "Room", kRoom, "prefabs/room"); });
    const std::uint64_t nested = sc::instance_stable_id(kRoom, sc::instance_stable_id(kInRoom, kBulb));
    write_watcher(dir.path(), "far", nested);
    const std::map<std::string, std::string> before = files(dir.path());
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    const auto remove = [&](std::string_view name) { return s.run("entity.delete", Value(Object{{"id", Value(s.active()->doc->find_name(name)->id.str())}})); };
    JAGE_CHECK(at(s.run("scene.empty_dead_names").value, "count").as_int() == 0);
    const ed::CommandResult whole = remove("Lamp");
    JAGE_CHECK(size(whole.value, "elsewhere/fields") == 1 && text(whole.value, "elsewhere/fields/0/document") == "near" && text(whole.value, "elsewhere/fields/0/named") == sc::stable_ref_text(kBulbOfLamp));
    JAGE_CHECK(s.run("scene.save").ok && count(s.run("scene.empty_dead_names")) == 1 && s.run("edit.undo").ok && s.run("scene.save-all").ok && files(dir.path()) == before);

    JAGE_CHECK(s.open_scene("lamp", error) != nullptr);
    const ed::CommandResult part = remove("Bulb");
    JAGE_CHECK(size(part.value, "elsewhere/fields") == 2 && text(part.value, "elsewhere/fields/0/document") == "far" && text(part.value, "elsewhere/fields/1/document") == "near");
    const ed::CommandResult unsaved = s.run("scene.empty_dead_names");
    JAGE_CHECK(at(unsaved.value, "count").as_int() == 0 && size(unsaved.value, "left") == 2 && text(unsaved.value, "left/0/why") == "lamp still has its object in the files: save lamp, then do this again");
    JAGE_CHECK(s.run("scene.save").ok && at(s.run("scene.empty_dead_names").value, "count").as_int() == 2);
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->name == "lamp" && s.active()->doc->find_name("Bulb") != nullptr && s.run("scene.save-all").ok && files(dir.path()) == before);
}

// A streamed world's steps span its documents: the names elsewhere join the delete's all the same, and other edits since keep them apart.
JAGE_TEST(names_elsewhere, an_edited_worlds_delete_and_the_names_elsewhere_are_one_step) {
    Stage g("names-elsewhere-world", false);
    constexpr std::uint64_t kGate = 0x1111222233330009ull;
    write(g.dir.path(), "w", "world", [](sc::Document& doc) { doc.create("Gate", {}, {}, kGate); doc.create("Stone", {}); });
    write_watcher(g.dir.path(), "other", kGate);
    const std::map<std::string, std::string> before = files(g.dir.path());
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.load_scene("w", false, error) != nullptr);
    g.s.set_active("w");
    (void)g.s.begin_world_editing("w");
    const auto steps = [&] { return g.s.world_editing()->undo.size(); };
    JAGE_CHECK(size(g.remove("Gate").value, "elsewhere/fields") == 1 && steps() == 1);
    JAGE_CHECK(g.s.run("scene.save-all").ok && count(g.empty()) == 1 && g.named("other").empty() && steps() == 1);
    JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Gate").empty() && g.named("other") == sc::stable_ref_text(kGate) && steps() == 0);
    JAGE_CHECK(g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
    JAGE_CHECK(g.remove("Gate").ok && g.remove("Stone").ok && g.s.run("scene.save-all").ok && count(g.empty()) == 1 && steps() == 3);
    JAGE_CHECK(g.s.run("edit.undo").ok && g.named("other") == sc::stable_ref_text(kGate) && g.id("Stone").empty() && g.s.run("edit.undo").ok && g.s.run("edit.undo").ok && !g.id("Gate").empty());
    g.s.end_world_editing();
}

// In a window the look is a job: the delete answers at once and says that it is not finished, and a client gets the whole answer when it ends.
JAGE_TEST(names_elsewhere, a_window_looks_beside_its_frames_and_says_so_until_it_has_ended) {
    Stage g("names-elsewhere-window");
    ed::McpServer server(g.s);
    g.s.frame_loop = true;
    HeldLook look(g.s);
    look.arm();
    const ed::CommandResult gone = g.remove("Door");
    JAGE_CHECK(gone.ok && gone.made && gone.later && at(gone.value, "elsewhere/finished").type() == j::Type::Bool && !at(gone.value, "elsewhere/finished").as_bool() && !text(gone.value, "elsewhere/why").empty());
    JAGE_CHECK(settle(g.s, [&] { return look.reached.load(std::memory_order_acquire); }) && look.thread.load(std::memory_order_acquire) != p::current_thread_id());
    ed::CommandResult whole;
    JAGE_CHECK(gone.later && !gone.later(g.s, whole) && g.lines("names Door, which was deleted") == 0);
    look.release = true;
    JAGE_CHECK(settle(g.s, [&] { return gone.later && gone.later(g.s, whole); }));
    JAGE_CHECK(at(whole.value, "elsewhere/finished").as_bool() && size(whole.value, "elsewhere/fields") == 1 && size(whole.value, "elsewhere/left") == 1 && g.lines("names Door, which was deleted") == 1);

    // an undo while the look runs: nothing is said of an object that is back
    JAGE_CHECK(g.s.run("edit.undo").ok);
    look.arm();
    const ed::CommandResult again = g.remove("Door");
    JAGE_CHECK(settle(g.s, [&] { return look.reached.load(std::memory_order_acquire); }) && g.s.run("edit.undo").ok);
    look.release = true;
    JAGE_CHECK(settle(g.s, [&] { return again.later && again.later(g.s, whole); }) && at(whole.value, "elsewhere").is_null() && g.lines("names Door, which was deleted") == 1);

    // a client's call is answered by poll, and what it does is one step of the delete's
    ed::text_refs::set_text_search_mid_hook(g.s, {});
    std::vector<std::string> answers;
    const auto call = [&](std::string_view name, Object arguments) {
        answers.clear();
        if (std::string line = server.handle(j::write(Value(Object{{"jsonrpc", Value("2.0")}, {"id", Value(1)}, {"method", Value("tools/call")}, {"params", Value(Object{{"name", Value(name)}, {"arguments", Value(std::move(arguments))}})}}))); !line.empty()) answers.push_back(std::move(line));
        JAGE_CHECK(settle(g.s, [&] { if (answers.empty()) answers = server.poll(); return !answers.empty(); }));
        return answers.empty() ? Value() : json(text(json(answers.front()), "result/content/0/text"));
    };
    JAGE_CHECK(size(call("entity.delete", Object{{"id", Value(g.id("Door"))}}), "elsewhere/fields") == 1);
    (void)call("scene.save-all", {});
    const Value emptied = call("scene.empty_dead_names", {});
    JAGE_CHECK(at(emptied, "emptied").type() == j::Type::Bool && at(emptied, "emptied").as_bool() && g.named("other").empty());
    JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Door").empty() && g.named("other") == kDoorRef);
    g.s.shutdown();
}

// Bug: a living object was taken for a deleted one when its prefab was missing in project.json or nested deep, or when only a load gives its id.
JAGE_TEST(names_elsewhere, a_name_of_a_living_object_is_left_wherever_the_object_stands) {
    const jage::test::TempDir dir("names-elsewhere-living", false);
    const std::string& root = dir.path();
    write_lamp(root);
    unlist(root, "lamp");
    // a chain of ten prefabs, and an object whose file gives no stable id
    constexpr std::uint64_t kLink = 0x5555000000000000ull, kChain = 0x5555000000000100ull;
    std::uint64_t deep = kBulb;
    for (int i = 9; i >= 0; --i) {
        write(root, "link" + std::to_string(i), "prefab", [&](sc::Document& doc) {
            const sc::LocalId top = doc.create("Link", {}).id;
            if (i == 9) doc.create("Bulb", top, {}, kBulb); else add_instance(doc, "Next", kLink + static_cast<std::uint64_t>(i), "prefabs/link" + std::to_string(i + 1), top);
        });
        deep = sc::instance_stable_id(i == 0 ? kChain : kLink + static_cast<std::uint64_t>(i - 1), deep);
    }
    write(root, "main", "scene", [&](sc::Document& doc) { add_instance(doc, "Lamp", kLamp, "prefabs/lamp"); add_instance(doc, "Chain", kChain, "prefabs/link0"); });
    write(root, "old", "scene", [](sc::Document& doc) { doc.create("Stone", {}); });
    const std::string stone = object_file(root, "old", "Stone");
    std::string content;
    JAGE_CHECK(p::read_text(stone, content));
    Value object = json(content);
    std::erase_if(object.as_object(), [](const auto& member) { return member.first == "stable"; });
    JAGE_CHECK(p::write_text(stone, j::write(object)));
    sc::Document old;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(old.load(document_folder(root, "old"), issues) && old.find_name("Stone") != nullptr);
    write_watcher(root, "deep", deep);
    write_watcher(root, "beside", old.find_name("Stone")->stable);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const auto all = [&](std::string_view what) {
        const ed::CommandResult r = s.run("scene.empty_dead_names");
        if (count(r) != 0) std::printf("    %s: %s%s\n", std::string(what).c_str(), r.error.c_str(), j::write_line(r.value).c_str());
        return r;
    };
    const ed::CommandResult living = all("living");
    JAGE_CHECK(count(living) == 0 && size(living.value, "left") == 0);

    // a folder that project.json does not list, and one behind a link: nobody can say that the object is gone
    write(root, "loose", "scene", [](sc::Document& doc) { doc.create("Door", {}, {}, kDoor); });
    unlist(root, "loose");
    write_watcher(root, "far", kDoor);
    ed::Session t;
    t.autosave_enabled = false;
    s.close_project();
    JAGE_CHECK(t.open_project(root, error) && t.open_scene("main", error) != nullptr);
    const ed::CommandResult loose = t.run("scene.empty_dead_names");
    JAGE_CHECK(count(loose) == 0 && size(loose.value, "left") == 1 && text(loose.value, "left/0/why") == "scenes/loose has an object with this id, and project.json does not list it");
    const std::string folder = p::join(root, "scenes/loose"), moved = p::join(root, "moved");
    JAGE_CHECK(p::rename(folder, moved));
    if (!p::create_symlink(moved, folder)) { std::printf("    the link's part is skipped: this system makes no link without a privilege\n"); return; }
    const ed::CommandResult linked = t.run("scene.empty_dead_names");
    JAGE_CHECK(count(linked) == 0 && size(linked.value, "left") >= 1 && text(linked.value, "left/0/why").contains("scenes/loose is a link, which the look does not follow"));
}

// Bug: the scene a world was converted from stays with the same ids, so a name of an object deleted in the world counted as one of the scene's
// object: the command found nothing, and the world's bake refused the name.
JAGE_TEST(names_elsewhere, a_worlds_names_answer_to_the_world_alone) {
    const jage::test::TempDir dir("names-elsewhere-converted", false);
    const std::string& root = dir.path();
    write_lamp(root);
    write(root, "w", "world", [](sc::Document& doc) { add_instance(doc, "Lamp", kLamp, "prefabs/lamp"); });
    std::string error;
    {
        sc::Project project;
        sc::Document chunk;
        chunk.set_kind(sc::DocumentKind::Chunk);
        chunk.set_name("000_000");
        chunk.create("Of Lamp", {}, {}, kWatcher).components["LodMember"] = names(kLamp);
        chunk.create("Of Bulb", {}, {}, kDoor).components["LodMember"] = names(kBulbOfLamp);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.open(root, error) && project.save_document("w/000_000", chunk, issues, error));
    }
    const std::map<std::string, std::string> before = files(root);
    ed::Session s;
    s.autosave_enabled = false;
    // the scene has unsaved work of its own
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.apply(sc::cmd_create("Stone", {})).ok);
    JAGE_CHECK(count(s.run("scene.empty_dead_names")) == 0);
    JAGE_CHECK(s.load_scene("w", false, error) != nullptr);
    s.set_active("w");
    JAGE_CHECK(count(s.run("scene.empty_dead_names")) == 0);
    JAGE_CHECK(s.run("entity.delete", Value(Object{{"id", Value(s.active()->doc->find_name("Lamp")->id.str())}})).ok);
    const auto named = [&](std::string_view name) {
        const ed::OpenDocument* const d = s.document("w/000_000");
        return d != nullptr ? text(d->doc->find_name(name)->components.at("LodMember"), "group") : "not open";
    };
    const ed::CommandResult r = s.run("scene.empty_dead_names");
    JAGE_CHECK(count(r) == 2 && size(r.value, "left") == 0 && named("Of Lamp").empty() && named("Of Bulb").empty());
    // the scene holds its own Lamp: no name of it is dead there or in near
    s.set_active("main");
    JAGE_CHECK(count(s.run("scene.empty_dead_names")) == 0 && s.document("near") == nullptr);
    s.set_active("w");
    JAGE_CHECK(s.run("edit.undo").ok && named("Of Lamp") == sc::stable_ref_text(kLamp) && named("Of Bulb") == sc::stable_ref_text(kBulbOfLamp) && s.run("edit.undo").ok);
    s.set_active("main");
    JAGE_CHECK(s.run("edit.undo").ok && s.run("scene.save-all").ok && files(root) == before);
}

// Create Prefab in a world without its stream leaves the old id in a closed chunk. Its object lives on, so the name stays with the new id as the
// reason, also when the scene the world was converted from has the old one.
JAGE_TEST(names_elsewhere, a_closed_chunks_name_of_a_replaced_id_stays_though_the_source_scene_has_that_id) {
    const jage::test::TempDir dir("names-elsewhere-replaced", false);
    const std::string& root = dir.path();
    constexpr std::uint64_t kEgg = 0x111122223333000aull;
    std::string error;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    const auto fill = [](sc::Document& doc) { const sc::LocalId nest = doc.create("Nest", {}).id; doc.create("Egg", nest, {}, kEgg); };
    write(root, "main", "scene", fill);
    write(root, "w", "world", fill);
    {
        sc::Project project;
        sc::Document chunk;
        chunk.set_kind(sc::DocumentKind::Chunk);
        chunk.set_name("000_000");
        chunk.create("Of Egg", {}, {}, kDoor).components["LodMember"] = names(kEgg);
        JAGE_CHECK(project.open(root, error) && project.save_document("w/000_000", chunk, issues, error));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.load_scene("w", false, error) != nullptr);
    s.set_active("w");
    const sc::LocalId nest = s.active()->doc->find_name("Nest")->id;
    s.select({nest}, nest);
    const ed::CommandResult made = s.run("prefab.create", Value(Object{{"name", Value("Nest")}}));
    jage::test::check(made.ok, made.error);
    JAGE_CHECK(s.run("scene.save-all").ok && s.document("w/000_000") == nullptr);
    sc::Document prefab;
    JAGE_CHECK(prefab.load(document_folder(root, "Nest"), issues) && prefab.find_name("Egg") != nullptr);
    const std::string now = sc::stable_ref_text(sc::instance_stable_id(s.active()->doc->find_name("Nest")->stable, prefab.find_name("Egg")->stable));
    const ed::CommandResult r = s.run("scene.empty_dead_names");
    JAGE_CHECK(count(r) == 0 && at(r.value, "kept").as_int() == 1 && size(r.value, "reasons") == 1 && text(r.value, "reasons/0") == "its object has the id " + now + " now");
    JAGE_CHECK(s.document("w/000_000") == nullptr && !object_file(root, "w/000_000", sc::stable_ref_text(kEgg)).empty());
}

// Bug: an object's new id went into every other open document, also into those that have the object under the old id themselves.
JAGE_TEST(names_elsewhere, a_new_id_leaves_the_names_of_a_copied_scene_and_of_another_world) {
    const jage::test::TempDir dir("names-elsewhere-new-id", false);
    const std::string& root = dir.path();
    constexpr std::uint64_t kEgg = 0x111122223333000aull, kPost = 0x111122223333000bull, kLampOfPost = 0x111122223333000cull;
    // a part two prefabs deep has another id once the outer one is unpacked
    const std::uint64_t deep = sc::instance_stable_id(kPost, sc::instance_stable_id(kLampOfPost, kBulb));
    write_lamp(root);
    write(root, "post", "prefab", [](sc::Document& doc) { const sc::LocalId top = doc.create("Post", {}).id; add_instance(doc, "Lamp", kLampOfPost, "prefabs/lamp", top); });
    const auto fill = [&](sc::Document& doc) {
        add_instance(doc, "Post", kPost, "prefabs/post");
        const sc::LocalId nest = doc.create("Nest", {}).id;
        doc.create("Egg", nest, {}, kEgg);
        doc.create("Of Bulb", {}, {}, kWatcher).components["LodMember"] = names(deep);
        doc.create("Of Egg", {}, {}, kDoor).components["LodMember"] = names(kEgg);
    };
    write(root, "main", "scene", fill);
    write(root, "copy", "scene", fill);
    write(root, "closed", "scene", fill);
    write(root, "w", "world", fill);
    write_watcher(root, "of-egg", kEgg);
    write_watcher(root, "of-bulb", deep);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    for (const char* const name : {"of-bulb", "of-egg", "copy", "w"}) JAGE_CHECK(s.load_scene(name, false, error) != nullptr);
    s.set_active("main");
    const auto named = [&](std::string_view document, std::string_view object) { return text(s.document(document)->doc->find_name(object)->components.at("LodMember"), "group"); };
    const auto run = [&](std::string_view command, std::string_view object, Object params) {
        const sc::LocalId id = s.active()->doc->find_name(object)->id;
        s.select({id}, id);
        const ed::CommandResult r = s.run(command, Value(std::move(params)));
        jage::test::check(r.ok, r.error);
        JAGE_CHECK(!j::write_line(r.value).contains("closed document closed"));
    };
    const std::string bulb = sc::stable_ref_text(deep), egg = sc::stable_ref_text(kEgg);
    run("prefab.unpack", "Post", {});
    const std::string new_bulb = named("main", "Of Bulb");
    JAGE_CHECK(new_bulb == sc::stable_ref_text(sc::instance_stable_id(sc::instance_stable_id(kPost, kLampOfPost), kBulb)) && named("of-bulb", "Watcher") == new_bulb);
    run("prefab.create", "Nest", Object{{"name", Value("Nest")}});
    const std::string new_egg = named("main", "Of Egg");
    JAGE_CHECK(new_egg != egg && named("of-egg", "Watcher") == new_egg);
    for (const char* const name : {"copy", "w"}) JAGE_CHECK(named(name, "Of Bulb") == bulb && named(name, "Of Egg") == egg && !s.document(name)->dirty);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && named("of-bulb", "Watcher") == bulb && named("of-egg", "Watcher") == egg && named("copy", "Of Egg") == egg);
}

// In a window the scene an undo or a redo opens again is read on a job, and the step goes on once it is there.
JAGE_TEST(names_elsewhere, the_undo_of_emptied_names_reads_a_closed_scene_beside_the_frames) {
    Stage g("names-elsewhere-undo-beside", false);
    ed::Session& s = g.s;
    JAGE_CHECK(g.remove("Door").ok && g.save() && count(g.empty()) == 1 && g.named("other").empty() && s.run("scene.save-all").ok);
    const auto turned = [&](const char* command) {
        s.close_scene("other");
        s.set_active("main");
        const jage::jobs::ScopedStart pool;
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
        ed::CommandResult r = s.run(command);
        JAGE_CHECK(r.ok && r.later && s.document("other") == nullptr);
        ed::CommandResult ended;
        JAGE_CHECK(settle(s, [&] { s.tick(0); return r.later && r.later(s, ended); }) && ended.ok);
        s.frame_loop = s.watch_in_background = s.open_world_in_background = false;
        return g.named("other");
    };
    JAGE_CHECK(turned("edit.undo") == kDoorRef && s.run("scene.save-all").ok);
    JAGE_CHECK(turned("edit.redo").empty() && s.run("scene.save-all").ok);
}

// Bug: an unsaved object of another session, of one that runs or one that crashed, was not looked for, and the names of it were emptied.
JAGE_TEST(names_elsewhere, a_recovery_copy_that_has_the_object_keeps_its_names) {
    Stage g("names-elsewhere-copies", false);
    std::string error;
    const auto why = [&] { const ed::CommandResult r = g.empty(); return count(r) == 0 && size(r.value, "left") == 1 ? text(r.value, "left/0/why") : "emptied " + std::to_string(count(r)); };
    {
        ed::Session person;
        person.autosave_enabled = false;
        JAGE_CHECK(person.open_project(g.dir.path(), error) && person.open_scene("main", error) != nullptr);
        JAGE_CHECK(person.apply(sc::cmd_create("Unsaved", {})).ok && person.write_recovery_copy(error));
        JAGE_CHECK(g.remove("Door").ok && g.save());
        JAGE_CHECK(why().starts_with("a recovery copy of unsaved work has an object with this id: cache/recovery/documents/"));
    }
    JAGE_CHECK(why().starts_with("a recovery copy of unsaved work has an object with this id: cache/recovery/documents/") && g.named("other") == "not open");
    JAGE_CHECK(g.s.run("project.recover", Value(Object{{"choice", Value("restore")}})).ok && count(g.empty()) == 1);
}

// Bug: the names were emptied for a delete that was then given up: the object stood in its file, and the other scene had lost its name.
JAGE_TEST(names_elsewhere, no_other_file_changes_before_the_delete_is_saved) {
    Stage g("names-elsewhere-given-up", false);
    const std::map<std::string, std::string> before = files(g.dir.path());
    std::string error;
    JAGE_CHECK(g.remove("Door").ok);
    const ed::CommandResult early = g.empty();
    JAGE_CHECK(count(early) == 0 && size(early.value, "left") == 1 && text(early.value, "left/0/why") == "main still has its object in the files: save main, then do this again");
    JAGE_CHECK(g.lines("Save main, then Tools > Empty Names of Deleted Objects") == 1);
    g.s.close_scene("main");
    JAGE_CHECK(g.s.open_scene("main", error) != nullptr && !g.id("Door").empty() && g.s.run("scene.save-all").ok && files(g.dir.path()) == before);
    const ed::CommandResult back = g.empty();
    JAGE_CHECK(count(back) == 0 && size(back.value, "left") == 0);
}

// Bug: a prefab's object that an undo brought back during the look lost its names in the other scenes.
JAGE_TEST(names_elsewhere, an_edit_during_the_look_ends_it_without_a_change) {
    const jage::test::TempDir dir("names-elsewhere-edited", false);
    write_lamp(dir.path());
    const std::map<std::string, std::string> before = files(dir.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("lamp", error) != nullptr);
    JAGE_CHECK(s.run("entity.delete", Value(Object{{"id", Value(s.active()->doc->find_name("Bulb")->id.str())}})).ok && s.run("scene.save").ok);
    s.frame_loop = true;
    HeldLook look(s);
    look.arm();
    const ed::CommandResult asked = s.run("scene.empty_dead_names");
    ed::CommandResult ended;
    JAGE_CHECK(asked.ok && asked.later && settle(s, [&] { return look.reached.load(std::memory_order_acquire); }));
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->find_name("Bulb") != nullptr);
    look.release = true;
    JAGE_CHECK(settle(s, [&] { return asked.later && asked.later(s, ended); }));
    JAGE_CHECK(!ended.ok && ended.error.contains("changed since the look, so no field was emptied") && s.document("near") == nullptr);
    s.frame_loop = false;
    JAGE_CHECK(s.run("scene.save-all").ok && files(dir.path()) == before && count(s.run("scene.empty_dead_names")) == 0);
    s.shutdown();
}

// Bug: any edit during the look ended the command, so a client beside a person who works never got through.
JAGE_TEST(names_elsewhere, an_edit_ends_the_command_only_when_it_may_bring_the_object_back) {
    Stage g("names-elsewhere-beside", false);
    write(g.dir.path(), "second", "scene", [](sc::Document& doc) { doc.create("Stone", {}); });
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.load_scene("second", false, error) != nullptr && g.s.open_scene("main", error) != nullptr);
    JAGE_CHECK(g.remove("Door").ok && g.save());
    g.s.frame_loop = true;
    HeldLook look(g.s);
    const ed::CommandResult back = edited_after_the_yes(g.s, look, [&] { JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Door").empty()); });
    JAGE_CHECK(!back.ok && back.error.contains("changed since the look, so no field was emptied") && g.s.document("other") == nullptr);
    JAGE_CHECK(g.s.run("edit.redo").ok && g.id("Door").empty());
    // back, and moved on: no document has the old id, and the object lives
    const ed::CommandResult moved = edited_after_the_yes(g.s, look, [&] {
        JAGE_CHECK(g.s.run("edit.undo").ok);
        JAGE_CHECK(g.s.run("entity.to_scene", Value(Object{{"ids", Value(j::Array{Value(g.id("Door"))})}, {"from", Value("main")}, {"to", Value("second")}})).ok);
        g.s.set_active("main");
    });
    JAGE_CHECK(!moved.ok && moved.error.contains("changed since the look, so no field was emptied") && g.s.document("other") == nullptr);
    JAGE_CHECK(g.s.run("edit.undo").ok && g.s.active()->name == "main" && g.remove("Door").ok && g.s.run("scene.save-all").ok);
    const ed::CommandResult beside = edited_after_the_yes(g.s, look, [&] {
        g.s.set_active("second");
        JAGE_CHECK(g.s.apply(sc::cmd_create("Beside", {})).ok);
        g.s.set_active("main");
    });
    JAGE_CHECK(count(beside) == 1 && g.named("other").empty());
    g.s.shutdown();
}

// Bug: a chunk with an unsaved delete was closed while the question stood, so its file had the object, and the world's names of it went.
JAGE_TEST(names_elsewhere, a_document_that_is_closed_without_a_save_ends_the_command) {
    Stage g("names-elsewhere-closed-chunk", false);
    constexpr std::uint64_t kGate = 0x1111222233330009ull;
    write(g.dir.path(), "w", "world", [](sc::Document& doc) { doc.create("Ground", {}); });
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(g.dir.path(), error));
    for (const std::string_view name : {"000_000", "001_000"}) {
        sc::Document chunk;
        chunk.set_kind(sc::DocumentKind::Chunk);
        chunk.set_name(name);
        if (name == "000_000") chunk.create("Gate", {}, {}, kGate); else chunk.create("Watcher", {}, {}, kWatcher).components["LodMember"] = names(kGate);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.save_document("w/" + std::string(name), chunk, issues, error));
    }
    const std::map<std::string, std::string> before = files(g.dir.path());
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.load_scene("w", false, error) != nullptr);
    const auto deleted = [&] {
        JAGE_CHECK(g.s.load_scene("w/000_000", false, error) != nullptr);
        g.s.set_active("w/000_000");
        JAGE_CHECK(g.remove("Gate").ok);
        g.s.set_active("w");
    };
    deleted();
    g.s.frame_loop = true;
    HeldLook look(g.s);
    const ed::CommandResult closed = edited_after_the_yes(g.s, look, [&] { g.s.close_scene("w/000_000"); });
    JAGE_CHECK(!closed.ok && closed.error.contains("changed since the look, so no field was emptied") && g.s.document("w/001_000") == nullptr && files(g.dir.path()) == before);
    deleted();
    JAGE_CHECK(count(edited_after_the_yes(g.s, look, [] {})) == 1 && g.named("w/001_000").empty());
    g.s.shutdown();
}

// Bug: this session's own recovery copies held the object, so its names stayed for as long as another scene was unsaved.
JAGE_TEST(names_elsewhere, this_sessions_own_recovery_copies_hold_no_object) {
    for (const bool window : {false, true}) {
        Stage g(window ? "names-elsewhere-first-copy" : "names-elsewhere-own-copies", false);
        write(g.dir.path(), "second", "scene", [](sc::Document& doc) { doc.create("Stone", {}); });
        std::string error;
        JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.load_scene("second", false, error) != nullptr && g.s.open_scene("main", error) != nullptr);
        g.s.autosave_enabled = true;
        g.s.autosave_quiet_seconds = 1;
        const auto edit = [&](std::string_view document) { g.s.set_active(document); JAGE_CHECK(g.s.apply(sc::cmd_create("Edit", {})).ok); g.s.set_active("main"); };
        const auto copied = [&] { return !g.s.recovery_folder().empty() && p::is_directory(g.s.recovery_folder()); };
        if (!window) {
            edit("second");
            edit("main");
            g.s.autosave_step(1.5f);
            JAGE_CHECK(copied() && g.remove("Door").ok && g.save() && g.s.document("second")->dirty && copied());
            JAGE_CHECK(count(g.empty()) == 1 && g.named("other").empty());
            continue;
        }
        // the first copy of the session is written while the look runs
        JAGE_CHECK(g.remove("Door").ok && g.save());
        edit("second");
        g.s.frame_loop = true;
        HeldLook look(g.s);
        look.arm();
        const ed::CommandResult asked = g.empty();
        JAGE_CHECK(asked.ok && asked.later && settle(g.s, [&] { return look.reached.load(std::memory_order_acquire); }) && !copied());
        JAGE_CHECK(g.s.write_recovery_copy(error) && copied());
        look.release = true;
        ed::CommandResult ended;
        JAGE_CHECK(settle(g.s, [&] { return asked.later && asked.later(g.s, ended); }) && count(ended) == 1 && g.named("other").empty());
        g.s.shutdown();
    }
}

// Bug: a delete that was undone counted for the rest of the session, and the names of the object went when it had moved to another scene.
JAGE_TEST(names_elsewhere, a_delete_that_was_undone_empties_no_name) {
    Stage g("names-elsewhere-undone", false);
    write(g.dir.path(), "second", "scene", [](sc::Document& doc) { doc.create("Stone", {}); });
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.load_scene("second", false, error) != nullptr && g.s.open_scene("main", error) != nullptr);
    JAGE_CHECK(g.remove("Door").ok && g.save() && g.s.run("edit.undo").ok && !g.id("Door").empty());
    const ed::CommandResult undone = g.empty();
    JAGE_CHECK(count(undone) == 0 && size(undone.value, "left") == 0 && g.s.document("other") == nullptr);
    // moved to another scene the object lives on under a new id
    Object move{{"ids", Value(j::Array{Value(g.id("Door"))})}, {"from", Value("main")}, {"to", Value("second")}};
    JAGE_CHECK(g.s.run("entity.to_scene", Value(std::move(move))).ok && g.s.run("scene.save-all").ok && g.s.active()->name == "second");
    const std::string now = sc::stable_ref_text(g.s.active()->doc->find_name("Door")->stable);
    const ed::CommandResult moved = g.empty();
    JAGE_CHECK(now != kDoorRef && count(moved) == 0 && size(moved.value, "left") == 1 && text(moved.value, "left/0/why") == "its object has the id " + now + " now");
}

// Bug: a delete that was given up counted all the same, and the names went when another program took the object out of the scene later.
JAGE_TEST(names_elsewhere, a_delete_that_was_given_up_is_none_of_this_session) {
    for (const std::string_view way : {"undone", "closed", "reloaded", "made"}) {
        Stage g("names-elsewhere-" + std::string(way), false);
        std::string error;
        JAGE_CHECK(g.remove("Door").ok);
        if (way == "undone") JAGE_CHECK(g.save() && g.s.run("edit.undo").ok && g.save());
        if (way == "reloaded") JAGE_CHECK(g.s.reload_scene("main", error) && !g.id("Door").empty());
        if (way == "made") JAGE_CHECK(g.s.run("edit.undo").ok && g.save() && g.s.run("edit.redo").ok && g.save());
        g.s.close_scene("main");
        sc::Project project;
        sc::Document main;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(project.open(g.dir.path(), error) && project.load_document("main", main, issues, error) && (main.find_name("Door") == nullptr) == (way == "made"));
        if (const sc::Entity* const door = main.find_name("Door"); door != nullptr) JAGE_CHECK(sc::apply(main, sc::cmd_destroy(door->id)).ok && project.save_document("main", main, issues, error));
        JAGE_CHECK(g.s.open_scene("main", error) != nullptr && g.id("Door").empty());
        const ed::CommandResult asked = g.empty();
        if (way == "made") JAGE_CHECK(count(asked) == 1 && g.named("other").empty());
        else JAGE_CHECK(count(asked) == 0 && size(asked.value, "left") == 1 && text(asked.value, "left/0/why") == "nothing in the project has this id, but this session did not delete its object");
    }
}

// Bug: files that changed while the question stood were not looked at again, and the names of an object that a checkout brought back were emptied.
JAGE_TEST(names_elsewhere, a_file_that_changes_while_the_question_stands_ends_it_without_a_change) {
    Stage g("names-elsewhere-question", false);
    write_watcher(g.dir.path(), "third", kDoor);
    std::string error, door;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    const std::string file = object_file(g.dir.path(), "main", "\"Door\"");
    JAGE_CHECK(p::read_text(file, door) && g.remove("Door").ok && g.save() && !p::exists(file));
    const std::map<std::string, std::string> before = files(g.dir.path());
    std::string asked;
    bool brings_back = true;
    g.s.ask_empty_names = [&](const std::string& question) { asked = question; return !brings_back || p::write_text(file, door); };
    const ed::CommandResult ended = g.empty();
    JAGE_CHECK(asked.starts_with("2 fields name objects that are gone:") && !ended.ok && ended.error.contains("changed since the look, so no field was emptied"));
    JAGE_CHECK(g.s.document("other") == nullptr && g.s.document("third") == nullptr && count(g.empty()) == 0);
    JAGE_CHECK(p::remove_file(file) && files(g.dir.path()) == before);
    brings_back = false;
    JAGE_CHECK(count(g.empty()) == 2 && g.named("other").empty() && g.named("third").empty());
    g.s.ask_empty_names = nullptr;
}

// Bug: an object that a prefab was made of lives on under a new id, and the names of the old one were emptied in scenes that were not open.
JAGE_TEST(names_elsewhere, a_name_of_an_object_with_a_new_id_stays_and_the_new_id_is_said) {
    Stage g("names-elsewhere-renamed", false);
    constexpr std::uint64_t kEgg = 0x111122223333000aull;
    write(g.dir.path(), "main", "scene", [](sc::Document& doc) { const sc::LocalId nest = doc.create("Nest", {}).id; doc.create("Egg", nest, {}, kEgg); });
    write_watcher(g.dir.path(), "other", kEgg);
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    const sc::LocalId nest = g.s.active()->doc->find_name("Nest")->id;
    g.s.select({nest}, nest);
    JAGE_CHECK(g.s.run("prefab.create", Value(Object{{"name", Value("Nest")}})).ok && g.s.run("scene.save-all").ok);
    sc::Document prefab;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(prefab.load(document_folder(g.dir.path(), "Nest"), issues) && prefab.find_name("Egg") != nullptr && g.s.active()->name == "main");
    const std::string now = sc::stable_ref_text(sc::instance_stable_id(g.s.active()->doc->find_name("Nest")->stable, prefab.find_name("Egg")->stable));
    const ed::CommandResult asked = g.empty();
    JAGE_CHECK(count(asked) == 0 && size(asked.value, "left") == 1 && text(asked.value, "left/0/why") == "its object has the id " + now + " now" && text(asked.value, "left/0/fields/0/document") == "other");
}

// Bug: a new id in a scene counted in the world with the same ids as well, whose names then stayed, and a delete in the world took the note away.
JAGE_TEST(names_elsewhere, a_new_id_counts_only_in_the_document_that_gave_it) {
    constexpr std::uint64_t kEgg = 0x111122223333000aull;
    for (const std::string_view way : {"deleted-first", "renamed-first", "renamed-again"}) {
        const jage::test::TempDir dir("names-elsewhere-" + std::string(way), false);
        const std::string& root = dir.path();
        std::string error;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::Project::create(root, "demo", error));
        const auto fill = [](sc::Document& doc) { const sc::LocalId nest = doc.create("Nest", {}).id; doc.create("Egg", nest, {}, kEgg); };
        write(root, "main", "scene", fill);
        write(root, "w", "world", fill);
        write_watcher(root, "other", kEgg);
        {
            sc::Project project;
            sc::Document chunk;
            chunk.set_kind(sc::DocumentKind::Chunk);
            chunk.set_name("000_000");
            chunk.create("Of Egg", {}, {}, kDoor).components["LodMember"] = names(kEgg);
            JAGE_CHECK(project.open(root, error) && project.save_document("w/000_000", chunk, issues, error));
        }
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.load_scene("w", false, error) != nullptr);
        const auto rename = [&] {
            s.set_active("main");
            const sc::LocalId nest = s.active()->doc->find_name("Nest")->id;
            s.select({nest}, nest);
            const ed::CommandResult r = s.run("prefab.create", Value(Object{{"name", Value("Nest")}}));
            jage::test::check(r.ok, r.error);
        };
        const auto remove = [&] {
            s.set_active("w");
            JAGE_CHECK(s.run("entity.delete", Value(Object{{"id", Value(s.active()->doc->find_name("Egg")->id.str())}})).ok);
        };
        if (way == "deleted-first") remove();
        rename();
        if (way == "renamed-first") remove();
        if (way == "renamed-again") {
            JAGE_CHECK(s.run("edit.undo").ok);
            remove();
            s.set_active("main");
            JAGE_CHECK(s.run("edit.redo").ok);
        }
        s.set_active("main");
        JAGE_CHECK(s.run("scene.save").ok);
        sc::Document prefab;
        JAGE_CHECK(prefab.load(document_folder(root, "Nest"), issues) && prefab.find_name("Egg") != nullptr);
        const std::string now = "its object has the id " + sc::stable_ref_text(sc::instance_stable_id(s.active()->doc->find_name("Nest")->stable, prefab.find_name("Egg")->stable)) + " now";
        const auto why = [](const ed::CommandResult& r, std::string_view document) {
            for (std::size_t i = 0; i < size(r.value, "left"); ++i) if (const std::string row = "left/" + std::to_string(i); text(r.value, row + "/fields/0/document") == document) return text(r.value, row + "/why");
            return std::string("not left");
        };
        // asked in the scene: the world's file still has its own object, and a name in a third scene may mean the one with the new id
        const ed::CommandResult scene = s.run("scene.empty_dead_names");
        JAGE_CHECK(count(scene) == 0 && why(scene, "other") == now && why(scene, "w/000_000") == "w still has its object in the files: save w, then do this again");
        s.set_active("w");
        const ed::CommandResult world = s.run("scene.empty_dead_names");
        JAGE_CHECK(count(world) == 1 && size(world.value, "left") == 1 && why(world, "other") == now);
        const ed::OpenDocument* const chunk = s.document("w/000_000");
        JAGE_CHECK(chunk != nullptr && text(chunk->doc->find_name("Of Egg")->components.at("LodMember"), "group").empty() && s.document("other") == nullptr);
    }
}

// Bug: after an undo the id that the undone command gave was said, which no object has.
JAGE_TEST(names_elsewhere, the_id_that_is_said_goes_back_and_forth_with_undo_and_redo) {
    Stage g("names-elsewhere-back-and-forth", false);
    for (const char* const name : {"second", "third"}) write(g.dir.path(), name, "scene", [](sc::Document& doc) { doc.create("Stone", {}); });
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr && g.s.load_scene("second", false, error) != nullptr && g.s.load_scene("third", false, error) != nullptr);
    const auto move = [&](const char* from, const char* to) {
        g.s.set_active(from);
        const ed::CommandResult r = g.s.run("entity.to_scene", Value(Object{{"ids", Value(j::Array{Value(g.id("Door"))})}, {"from", Value(from)}, {"to", Value(to)}}));
        jage::test::check(r.ok, r.error);
        return "its object has the id " + sc::stable_ref_text(g.s.document(to)->doc->find_name("Door")->stable) + " now";
    };
    const auto said = [&] {
        const ed::CommandResult r = g.empty();
        JAGE_CHECK(count(r) == 0 && size(r.value, "left") == 1);
        return text(r.value, "left/0/why");
    };
    const std::string first = move("main", "second");
    JAGE_CHECK(g.s.run("scene.save-all").ok && said() == first);
    // the note follows a scene to its new name
    JAGE_CHECK(g.s.run("asset.document.rename", Value(Object{{"path", Value("second")}, {"name", Value("hall")}})).ok && g.s.document("hall") != nullptr);
    const std::string last = move("hall", "third");
    JAGE_CHECK(last != first && said() == last);
    JAGE_CHECK(g.s.run("edit.undo").ok && said() == first);
    JAGE_CHECK(g.s.run("edit.redo").ok && said() == last);
}

// Bug: a file that nobody could read was no doubt for the names of what the session deleted, though the object may be in it.
JAGE_TEST(names_elsewhere, an_object_file_that_was_cut_off_keeps_every_name_in_doubt) {
    Stage g("names-elsewhere-cut-off", false);
    write(g.dir.path(), "half", "scene", [](sc::Document& doc) { const sc::LocalId wall = doc.create("Wall", {}).id; doc.create("Door", wall, {}, kDoor); });
    std::string error, content;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    const std::string wall = object_file(g.dir.path(), "half", "Wall");
    JAGE_CHECK(p::read_text(wall, content) && p::write_text(wall, content.substr(0, content.find("\"children\""))));
    JAGE_CHECK(g.remove("Door").ok && g.save());
    const ed::CommandResult asked = g.empty();
    JAGE_CHECK(count(asked) == 0 && size(asked.value, "left") >= 1 && text(asked.value, "left/0/why").contains("half has an object file that does not read"));
}

// Bug: an undo put the name back at its old place in a list whose rows had changed since, so another binding got the object.
JAGE_TEST(names_elsewhere, an_undo_leaves_a_list_whose_rows_changed_since) {
    Stage g("names-elsewhere-rows", false);
    const auto rows = [](std::string_view list) { return json("{\"bindings\": " + std::string(list) + "}"); };
    write(g.dir.path(), "other", "scene", [&](sc::Document& doc) {
        const std::string lamp = doc.create("Lamp", {}, {}, kLamp).id.str();
        doc.create("Director", {}).components["SequenceDirector"] = rows("[{\"name\": \"x\", \"entity\": \"" + lamp + "\"}, {\"name\": \"door\", \"entity\": \"" + kDoorRef + "\"}, {\"name\": \"later\", \"entity\": \"\"}]");
    });
    std::string error;
    JAGE_CHECK(g.s.open_project(g.dir.path(), error) && g.s.open_scene("main", error) != nullptr);
    JAGE_CHECK(g.remove("Door").ok && g.save() && count(g.empty()) == 1);
    const ed::OpenDocument* const other = g.s.document("other");
    const auto list = [&] { return j::write_line(at(other->doc->find_name("Director")->components.at("SequenceDirector"), "bindings")); };
    g.s.set_active("other");
    JAGE_CHECK(other != nullptr && g.s.apply(sc::cmd_set_component(other->doc->find_name("Director")->id, "SequenceDirector", rows("[{\"name\": \"door\", \"entity\": \"\"}, {\"name\": \"later\", \"entity\": \"\"}]"))).ok);
    const std::string edited = list();
    g.s.set_active("main");
    JAGE_CHECK(g.s.run("edit.undo").ok && !g.id("Door").empty() && list() == edited && !edited.contains(kDoorRef) && g.lines("1 field of other changed since and keeps what is there now") == 1);
}
