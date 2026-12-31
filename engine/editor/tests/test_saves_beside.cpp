// What an editor window's own thread does while the editor saves or works on files (manual 14, "Saving documents"): nothing with the files themselves.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "held_flush.hpp"
#include "held_prefabs.hpp"
#include "jage/assets/library.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/project_json.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/kept_store.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/annotate.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "xcrun_fixture.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value named(const char* name) { return obj({{"name", j::Value(name)}}); }
j::Value yes() { return j::Value(true); }
// An update writes the pin of the build that runs it, so a build without one refuses every update.
bool has_engine_pin() {
    const bool present = jage::core::current_engine_pin().present;
    if (!present) std::printf("    skipped: this build has no engine pin\n");
    return present;
}

// The files this thread touched in what it was watched doing, and the longest single piece of it.
struct Thread {
    std::size_t files = 0, writes = 0;  // all of them, and those that are no read
    std::size_t loads = 0;              // whole documents
    std::string first, first_write;
    std::int64_t longest_ns = 0;
    std::vector<std::pair<std::string, double>> zones;  // of the longest, in milliseconds

    template <class Work>
    void watch(const Work& work) {
        jage::core::reset();
        const std::int64_t began = p::monotonic_ns();
        { JAGE_PROFILE_ZONE("test.frame", "test"); work(); }
        const std::int64_t took = p::monotonic_ns() - began;
        const auto shot = jage::core::capture();
        std::map<std::string, double> own;
        for (const auto& frame : shot.zones) if (std::string_view(frame.name) == "test.frame") for (const auto& z : shot.zones) {
            if (z.thread != frame.thread || z.start < frame.start || z.end > frame.end) continue;
            const std::string_view name(z.name);
            if (name != "test.frame") own[std::string(name)] += static_cast<double>(z.end - z.start) / 1e6;
            if (!name.starts_with("file.") && name != "scene.load") continue;
            ++files;
            loads += name == "scene.load";
            if (first.empty()) first = std::string(name);
            if (name == "file.read" || name == "file.map" || name == "file.list" || name == "scene.load") continue;
            ++writes;
            if (first_write.empty()) first_write = std::string(name);
        }
        if (took <= longest_ns) return;
        longest_ns = took;
        zones.assign(own.begin(), own.end());
        std::ranges::sort(zones, [](const auto& a, const auto& b) { return a.second > b.second; });
        if (zones.size() > 5) zones.resize(5);
    }
    [[nodiscard]] double longest_ms() const { return static_cast<double>(longest_ns) / 1e6; }
    void print(const char* what) const {
        std::printf("    %s: longest %.2f ms, %zu pieces of file work on the window's thread, %zu that write%s%s;", what, longest_ms(), files, writes, first.empty() ? "" : ", first ",
                    (first_write.empty() ? first : first_write).c_str());
        for (const auto& [name, ms] : zones) std::printf(" %s %.2f", name.c_str(), ms);
        std::printf("\n");
    }
};

// A project in an editor window with a person before it, frame by frame.
struct Window {
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } pool;
    jage::test::TempDir dir;
    std::string root, error, told, asked_text;
    ed::Session s;
    ed::UnsavedAnswer answer = ed::UnsavedAnswer::Cancel;
    int asked = 0;
    Thread thread;
    jage::test::HangDeadline deadline{120.0};

    explicit Window(const std::function<void(const std::string& root)>& prepare = {}) : dir("saves-beside", false), root(p::join(dir.path(), "game")) {
        JAGE_CHECK(sc::Project::create(root, "game", error));
        if (prepare) prepare(root);
        s.autosave_enabled = false;
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
        s.ask_unsaved = [this](const std::string& what) { ++asked; asked_text = what; return answer; };
        s.tell_save_failed = [this](const std::string& text) { told = text; };
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        for (int i = 0; i < 5; ++i) frame();
        thread = {};
    }
    ~Window() { ed::set_file_fault({}); s.shutdown(); }

    void frame() {
        thread.watch([&] { s.tick(1.0f / 60.0f); });
        p::sleep_ns(1'000'000);
    }
    ed::CommandResult begin(std::string_view command, const j::Value& params = obj({})) {
        ed::CommandResult r;
        thread.watch([&] { r = s.run(command, params); });
        return r;
    }
    // The frames until the command's own answer is there.
    ed::CommandResult ended(ed::CommandResult r) {
        while (r.later && deadline.open()) {
            frame();
            const auto later = r.later;
            ed::CommandResult out;
            if (later(s, out)) return out;
        }
        return r;
    }
    ed::CommandResult run(std::string_view command, const j::Value& params = obj({})) { return ended(begin(command, params)); }

    bool create(const char* name) { return s.run("entity.create", named(name)).ok; }
    [[nodiscard]] bool dirty(const char* name) { const ed::OpenDocument* d = s.document(name); return d != nullptr && d->dirty; }
    [[nodiscard]] bool in(const std::string& folder, const std::string& text) const {
        std::vector<std::string> pending{p::join(root, folder)};
        while (!pending.empty()) {
            const std::string at = pending.back();
            pending.pop_back();
            std::vector<p::FileInfo> files;
            (void)p::list_directory(at, files);
            for (const p::FileInfo& f : files) {
                if (f.directory) { pending.push_back(p::join(at, f.name)); continue; }
                if (std::string t; p::read_text(p::join(at, f.name), t) && t.find(text) != std::string::npos) return true;
            }
        }
        return false;
    }
};

// `count` objects in scene main, saved.
void fill(const std::string& root, int count) {
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    sc::Document main;
    std::vector<sc::Issue> issues;
    const std::string at = p::join(root, "scenes/main");
    JAGE_CHECK(main.load(at, issues));
    for (int i = 0; i < count; ++i) (void)main.create("Object " + std::to_string(i), {});
    JAGE_CHECK(main.save(at, issues));
}

// An instance of the prefab Lamp in main, everything saved.
sc::LocalId lamp_in(Window& w) {
    const auto id_of = [](const ed::CommandResult& r) {
        const j::Value* v = r.value.find("created");
        if (v == nullptr) v = r.value.find("id");
        return v != nullptr ? sc::LocalId::parse(v->as_string()) : sc::LocalId{};
    };
    const sc::LocalId made = id_of(w.s.run("entity.create", named("Lamp")));
    JAGE_CHECK(w.s.run("component.add", obj({{"id", j::Value(made.str())}, {"type", j::Value("Light")}, {"value", obj({{"$v", j::Value(static_cast<std::int64_t>(2))}, {"kind", j::Value("Point")}, {"intensity", j::Value(30.0)}})}})).ok);
    w.s.select({made}, made);
    const sc::LocalId id = id_of(w.run("prefab.create", named("Lamp")));
    std::string error;
    JAGE_CHECK(id.valid() && w.s.save_all(error));
    for (int i = 0; i < 5; ++i) w.frame();
    w.thread = {};
    return id;
}
j::Value ids(std::initializer_list<sc::LocalId> all) { j::Array out; for (const sc::LocalId id : all) out.emplace_back(id.str()); return j::Value(std::move(out)); }
// An object with a light of 30 in the active scene.
sc::LocalId crate_in(Window& w, const char* name = "Crate") {
    const ed::CommandResult r = w.s.run("entity.create", named(name));
    const j::Value* const v = r.value.find("created") != nullptr ? r.value.find("created") : r.value.find("id");
    const sc::LocalId id = v != nullptr ? sc::LocalId::parse(v->as_string()) : sc::LocalId{};
    JAGE_CHECK(w.s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"value", obj({{"$v", j::Value(static_cast<std::int64_t>(2))}, {"kind", j::Value("Point")}, {"intensity", j::Value(30.0)}})}})).ok);
    return id;
}
// Whether the files of the prefab `name` are there.
bool made(const Window& w, const char* name) { return p::is_directory(p::join(w.root, std::string("prefabs/") + name + "/objects")); }
int instances(Window& w, std::string_view path, const char* scene = "main") {
    int n = 0;
    if (const ed::OpenDocument* d = w.s.document(scene); d != nullptr) for (const sc::LocalId id : d->doc->all()) n += d->doc->find(id)->prefab != nullptr && d->doc->find(id)->prefab->path == path;
    return n;
}
bool has(Window& w, std::string_view name) {
    const sc::Document& d = *w.s.document("main")->doc;
    return std::ranges::any_of(d.all(), [&](sc::LocalId id) { return d.find(id)->name == name; });
}
bool light(Window& w, sc::LocalId id, double intensity) {
    return w.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(intensity)}})).ok;
}
// The value the instance gives itself, -1 for none.
double own_light(Window& w, sc::LocalId id, const char* scene = "main") {
    const sc::Entity* const e = w.s.document(scene)->doc->find(id);
    if (e == nullptr || e->prefab == nullptr) return -1;
    for (const sc::Override& o : e->prefab->overrides) if (o.path == "Light/intensity") return o.value.as_double();
    return -1;
}
double lamp_on_disk(const Window& w) {
    sc::Document lamp;
    std::vector<sc::Issue> issues;
    if (!lamp.load(p::join(w.root, "prefabs/Lamp"), issues) || lamp.roots().empty()) return -1;
    const j::Value* const v = lamp.find(lamp.roots()[0])->components["Light"].find("intensity");
    return v != nullptr ? v->as_double() : -1;
}
// Scene main as the format before this one wrote it.
void older_main(const std::string& root) {
    const std::string at = p::join(root, "scenes/main/scene.json"), now = "\"version\": " + std::to_string(sc::kSceneFormatVersion);
    std::string text;
    JAGE_CHECK(p::read_text(at, text) && text.find(now) != std::string::npos);
    text.replace(text.find(now), now.size(), "\"version\": " + std::to_string(sc::kSceneFormatVersion - 1));
    JAGE_CHECK(p::write_text(at, text));
}
bool main_is_current(const std::string& root) {
    std::string text;
    return p::read_text(p::join(root, "scenes/main/scene.json"), text) && text.find("\"version\": " + std::to_string(sc::kSceneFormatVersion)) != std::string::npos;
}
}  // namespace

JAGE_TEST(saves_beside, a_scene_that_closes_with_a_save_leaves_its_files_to_a_job) {
    Window w;
    w.answer = ed::UnsavedAnswer::Save;
    JAGE_CHECK(w.create("Crate"));
    const ed::CommandResult r = w.run("scene.close");
    w.thread.print("close, saved");
    JAGE_CHECK(r.ok && w.asked == 1 && w.thread.files == 0);
    JAGE_CHECK(w.s.document("main") == nullptr && w.in("scenes/main", "Crate"));
}

JAGE_TEST(saves_beside, edits_given_up_at_a_close_are_kept_aside_by_a_job) {
    Window w;
    w.answer = ed::UnsavedAnswer::Discard;
    JAGE_CHECK(w.create("Crate"));
    const ed::CommandResult r = w.run("scene.close");
    w.thread.print("close, given up");
    JAGE_CHECK(r.ok && w.asked == 1 && w.thread.files == 0);
    JAGE_CHECK(w.s.document("main") == nullptr && !w.in("scenes/main", "Crate") && w.in("cache/recovery/kept", "Crate"));
}

JAGE_TEST(saves_beside, an_edit_made_during_the_closing_save_is_asked_about_too) {
    Window w;
    w.answer = ed::UnsavedAnswer::Save;
    JAGE_CHECK(w.create("Crate"));
    ed::CommandResult r;
    {
        const ed::test::HeldFlush held;
        r = w.begin("scene.close");
        for (int i = 0; i < 3; ++i) w.frame();
        JAGE_CHECK(w.s.document("main") != nullptr && w.create("Lid"));
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
    }
    JAGE_CHECK(r.ok && w.asked == 2 && w.s.document("main") == nullptr);
    JAGE_CHECK(w.in("scenes/main", "Crate") && w.in("scenes/main", "Lid"));
}

JAGE_TEST(saves_beside, a_closing_save_that_fails_is_told_and_closes_nothing) {
    Window w;
    w.answer = ed::UnsavedAnswer::Save;
    JAGE_CHECK(w.create("Crate"));
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write scenes/main/") ? ed::FileFault::Fail : ed::FileFault::None; });
    const ed::CommandResult r = w.run("scene.close");
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && !r.error.empty() && w.told.find("main") != std::string::npos);
    JAGE_CHECK(w.dirty("main") && w.s.document("main")->doc->find_name("Crate") != nullptr);
    ed::set_file_fault({});
    JAGE_CHECK(w.run("scene.close").ok && w.in("scenes/main", "Crate"));
    // whoever answers Cancel keeps all of it
    JAGE_CHECK(w.s.open_scene("main", w.error) != nullptr && w.create("Lid"));
    w.answer = ed::UnsavedAnswer::Cancel;
    JAGE_CHECK(!w.run("scene.close").ok && w.dirty("main"));
}

JAGE_TEST(saves_beside, a_project_closes_and_another_opens_only_after_the_save) {
    Window w;
    w.answer = ed::UnsavedAnswer::Save;
    const std::string other = p::join(w.dir.path(), "other");
    JAGE_CHECK(sc::Project::create(other, "other", w.error) && w.create("Crate"));
    // a folder that holds no project is refused before anything is asked
    JAGE_CHECK(!w.run("project.open", obj({{"folder", j::Value(p::join(w.dir.path(), "none"))}})).ok && w.asked == 0 && w.dirty("main"));
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write scenes/main/") ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(!w.run("project.open", obj({{"folder", j::Value(other)}})).ok && w.asked == 1 && w.s.project_folder() == w.root && w.dirty("main"));
    ed::set_file_fault({});
    const ed::CommandResult opened = w.run("project.open", obj({{"folder", j::Value(other)}}));
    JAGE_CHECK(opened.ok && w.asked == 2 && w.s.project_folder() == other && w.in("scenes/main", "Crate"));
    JAGE_CHECK(w.s.open_scene("main", w.error) != nullptr && w.create("Lid"));
    JAGE_CHECK(w.run("project.close").ok && !w.s.has_project() && w.asked == 3);
    std::string scene;
    sc::Document saved;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(saved.load(p::join(other, "scenes/main"), issues) && saved.find_name("Lid") != nullptr);
}

JAGE_TEST(saves_beside, back_from_a_prefab_waits_for_its_save_without_holding_a_frame) {
    Window w;
    (void)lamp_in(w);
    const auto open = [&](const char* child) { JAGE_CHECK(w.run("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})).ok && w.s.active()->name == "Lamp" && w.create(child)); w.thread = {}; };
    const j::Value save = obj({{"save", yes()}, {"close", yes()}});
    open("Bulb");
    const ed::CommandResult r = w.run("prefab.back", save);
    w.thread.print("back with a save");
    JAGE_CHECK(r.ok && w.thread.files == 0 && w.s.active()->name == "main" && w.s.document("Lamp") == nullptr && w.in("prefabs/Lamp", "Bulb"));
    // a save that fails leaves the person in the prefab
    open("Shade");
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write prefabs/Lamp/") ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(!w.run("prefab.back", save).ok && w.s.active()->name == "Lamp" && w.dirty("Lamp") && !w.told.empty());
    ed::set_file_fault({});
    // an edit made meanwhile stays, unsaved and open
    ed::CommandResult back;
    {
        const ed::test::HeldFlush held;
        back = w.begin("prefab.back", save);
        for (int i = 0; i < 3; ++i) w.frame();
        JAGE_CHECK(w.s.active()->name == "Lamp" && w.create("Cord"));
        ed::test::HeldFlush::go = true;
        back = w.ended(std::move(back));
    }
    JAGE_CHECK(back.ok && w.s.active()->name == "main" && w.dirty("Lamp") && w.in("prefabs/Lamp", "Shade") && !w.in("prefabs/Lamp", "Cord"));
}

JAGE_TEST(saves_beside, apply_reads_and_writes_the_prefab_beside_the_frames) {
    Window w;
    const sc::LocalId id = lamp_in(w);
    const j::Value lamp = obj({{"id", j::Value(id.str())}});
    JAGE_CHECK(light(w, id, 50) && own_light(w, id) == 50);
    w.thread = {};
    ed::CommandResult r = w.run("prefab.apply", lamp);
    w.thread.print("apply");
    JAGE_CHECK(r.ok && r.value.find("applied") != nullptr && w.thread.files == 0);
    JAGE_CHECK(lamp_on_disk(w) == 50 && own_light(w, id) == -1);
    // one step takes back both
    JAGE_CHECK(w.s.run("edit.undo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(lamp_on_disk(w) == 30 && own_light(w, id) == 50);
    // a file that does not write is told, and the instance keeps its value
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write prefabs/Lamp/") ? ed::FileFault::Fail : ed::FileFault::None; });
    r = w.run("prefab.apply", lamp);
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.find("Lamp") != std::string::npos && lamp_on_disk(w) == 30 && own_light(w, id) == 50);
}

JAGE_TEST(saves_beside, what_is_edited_while_an_apply_writes_stays) {
    Window w;
    const sc::LocalId id = lamp_in(w);
    const j::Value lamp = obj({{"id", j::Value(id.str())}});
    const auto during = [&](const std::function<void()>& step) {
        const ed::test::HeldFlush held;
        ed::CommandResult r = w.begin("prefab.apply", lamp);
        for (int i = 0; i < 20; ++i) w.frame();
        step();
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
    };
    JAGE_CHECK(light(w, id, 50));
    during([&] { JAGE_CHECK(own_light(w, id) == 50 && light(w, id, 70)); });
    JAGE_CHECK(lamp_on_disk(w) == 50 && own_light(w, id) == 70);
    // another scene shown meanwhile: the instance's part still lands where it stands
    std::string error;
    JAGE_CHECK(w.s.run("scene.new", named("second")).ok && w.s.open_scene("main", error) != nullptr);
    w.s.set_active("main");
    during([&] { w.s.set_active("second"); });
    JAGE_CHECK(w.s.active()->name == "second" && lamp_on_disk(w) == 70 && own_light(w, id) == -1 && w.s.document("second")->undo->undo_count() == 0);
}

namespace {
// Remove the target without making a history entry, so the document refuses the step after its files turned.
void refused_turn(Window& w, sc::LocalId id, bool redo, bool client, const std::string& path, const std::string& reason) {
    ed::Session& s = w.s;
    sc::Document& doc = *s.active()->doc;
    const sc::Result gone = sc::apply(doc, sc::cmd_destroy(id));
    const auto& stack = *s.active()->undo;
    const auto step = stack.step_id(redo, 0), opposite = stack.step_id(!redo, 0);
    JAGE_CHECK(gone.ok && step != 0);
    const std::string command = redo ? "edit.redo" : "edit.undo";
    const std::string file = p::join(w.root, path);
    std::string before, after;
    const bool present = p::read_text(file, before);
    std::atomic<int> writes{0}, undoes{0};
    ed::set_file_fault([&](std::string_view at) {
        if (at == "write " + path) ++writes;
        if (at == "undo write " + path) ++undoes;
        return ed::FileFault::None;
    });
    s.clear_console();
    w.thread = {};
    std::string error;
    if (client) {
        ed::McpServer server(s);
        const auto call = obj({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", obj({{"name", command}, {"arguments", obj({})}})}});
        std::vector<std::string> answers;
        if (std::string line = server.handle(j::write(call)); !line.empty()) answers.push_back(std::move(line));
        JAGE_CHECK(answers.empty() && !s.files_running().empty());
        // A window command before the client's next poll must not take its answer.
        if (!redo) {
            while (!s.files_running().empty() && w.deadline.open()) w.frame();
            JAGE_CHECK(!w.run("edit.redo").ok);
        }
        while (answers.empty() && w.deadline.open()) { w.frame(); answers = server.poll(); }
        JAGE_CHECK(answers.size() == 1 && answers.front().find("\"isError\":true") != std::string::npos);
        if (!answers.empty()) error = answers.front();
    } else {
        const ed::CommandResult pending = w.begin(command);
        JAGE_CHECK(pending.ok && pending.later && !s.files_running().empty());
        const ed::CommandResult answer = w.ended(pending);
        JAGE_CHECK(!answer.ok && !answer.later);
        error = answer.error;
    }
    ed::set_file_fault({});
    std::size_t lines = 0;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.starts_with(command + ": ") && e.message.find(reason) != std::string::npos) lines += e.count;
    std::printf("    %s %s: %s, %zu console lines, writes %d, undo writes %d, frame writes %zu\n", client ? "MCP" : "window", command.c_str(), error.c_str(), lines, writes.load(), undoes.load(), w.thread.writes);
    JAGE_CHECK(error.find(reason) != std::string::npos && lines == 1);
    JAGE_CHECK(s.files_running().empty() && writes == 1 && undoes == 1 && w.thread.writes == 0);
    JAGE_CHECK(present ? p::read_text(file, after) && after == before : !p::exists(file));
    JAGE_CHECK(doc.find(id) == nullptr && stack.step_id(redo, 0) == step && stack.step_id(!redo, 0) == opposite);
    JAGE_CHECK(sc::apply(doc, gone.inverse).ok);
}

void refused_rename(bool redo, bool client) {
    Window w;
    const sc::LocalId id = crate_in(w);
    const sc::Command rename = sc::cmd_rename(id, "Box");
    ed::FilePlan plan("Rename");
    plan.write("data/box.txt", "Box");
    ed::FileResult files;
    JAGE_CHECK(w.s.apply_files(plan, files, &rename).ok);
    if (redo) JAGE_CHECK(w.run("edit.undo").ok);
    refused_turn(w, id, redo, client, "data/box.txt", redo ? "redo refused: rename: entity does not exist" : "undo refused: rename: entity does not exist");
    JAGE_CHECK(w.run(redo ? "edit.redo" : "edit.undo").ok && has(w, redo ? "Box" : "Crate") && p::exists(p::join(w.root, "data/box.txt")) == redo);
}
}  // namespace

JAGE_TEST(saves_beside, a_refused_undo_puts_its_files_back) { refused_rename(false, false); }
JAGE_TEST(saves_beside, a_refused_redo_puts_its_files_back) { refused_rename(true, false); }
JAGE_TEST(saves_beside, a_client_gets_the_scene_refusal_of_an_undo) { refused_rename(false, true); }
JAGE_TEST(saves_beside, a_client_gets_the_scene_refusal_of_a_redo) { refused_rename(true, true); }

JAGE_TEST(saves_beside, a_refused_undo_of_prefab_creation_puts_the_prefab_back) {
    Window w;
    const sc::LocalId id = crate_in(w);
    JAGE_CHECK(w.run("prefab.create", obj({{"ids", ids({id})}})).ok && made(w, "Crate"));
    std::string project, restored;
    const std::string file = p::join(w.root, "project.json");
    JAGE_CHECK(p::read_text(file, project));
    refused_turn(w, id, false, false, "prefabs/Crate/scene.json", "entity does not exist");
    JAGE_CHECK(p::read_text(file, restored) && restored == project && w.s.project()->document("Crate") != nullptr && w.in("prefabs/Crate/objects", "Crate"));
    JAGE_CHECK(w.run("edit.undo").ok && !made(w, "Crate") && has(w, "Crate") && instances(w, "prefabs/Crate") == 0);
}

JAGE_TEST(saves_beside, a_failed_restore_names_the_file_after_the_scene_refusal) {
    Window w;
    const sc::LocalId id = crate_in(w);
    const sc::Command rename = sc::cmd_rename(id, "Box");
    ed::FilePlan plan("Rename");
    plan.write("data/box.txt", "Box");
    ed::FileResult files;
    JAGE_CHECK(w.s.apply_files(plan, files, &rename).ok && w.s.active()->doc->destroy(id));
    const auto step = w.s.active()->undo->step_id(false, 0);
    ed::set_file_fault([](std::string_view at) { return at == "write data/box.txt" ? ed::FileFault::Fail : ed::FileFault::None; });
    const ed::CommandResult r = w.run("edit.undo");
    ed::set_file_fault({});
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.starts_with("undo refused: rename: entity does not exist") && r.error.find("data/box.txt") != std::string::npos);
    JAGE_CHECK(w.s.files_running().empty() && w.s.active()->undo->step_id(false, 0) == step);
}

JAGE_TEST(saves_beside, a_prefab_is_created_and_taken_back_beside_the_frames) {
    Window w;
    std::string error;
    const sc::LocalId id = crate_in(w);
    JAGE_CHECK(w.s.save_all(error));
    for (int i = 0; i < 5; ++i) w.frame();
    w.thread = {};
    const ed::CommandResult r = w.run("prefab.create", obj({{"ids", ids({id})}}));
    w.thread.print("prefab.create");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && w.thread.files == 0 && r.value.find("path")->as_string() == "prefabs/Crate");
    JAGE_CHECK(made(w, "Crate") && w.s.primary().valid() && instances(w, "prefabs/Crate") == 1 && w.s.project()->document("Crate") != nullptr);
    // one step, whose files go and come back beside the frames too
    const auto turned = [&](const char* command) {
        w.thread = {};
        const ed::CommandResult back = w.run(command);
        while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
        w.thread.print(command);
        JAGE_CHECK(back.ok && w.thread.files == 0);
    };
    turned("edit.undo");
    JAGE_CHECK(!made(w, "Crate") && instances(w, "prefabs/Crate") == 0 && w.s.project()->document("Crate") == nullptr && w.s.document("main")->doc->find(id) != nullptr);
    turned("edit.redo");
    JAGE_CHECK(made(w, "Crate") && instances(w, "prefabs/Crate") == 1);
    // one that is used elsewhere stays, and only the scene goes back
    JAGE_CHECK(w.s.run("scene.new", named("second")).ok && w.run("prefab.instantiate", obj({{"path", j::Value("prefabs/Crate")}})).ok && w.s.save_all(error));
    w.s.close_scene("second");
    w.s.set_active("main");
    turned("edit.undo");
    JAGE_CHECK(made(w, "Crate") && instances(w, "prefabs/Crate") == 0);
}

JAGE_TEST(saves_beside, what_is_edited_while_a_prefab_is_created_stays) {
    Window w;
    std::string error;
    sc::LocalId id = crate_in(w);
    const auto during = [&](const std::function<void()>& step, const char* prefab = "prefabs/Crate") {
        const ed::test::HeldFlush held;
        ed::CommandResult r = w.begin("prefab.create", obj({{"ids", ids({id})}}));
        for (int i = 0; i < 20; ++i) w.frame();
        JAGE_CHECK(r.later && instances(w, prefab) == 0);
        step();
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r;
    };
    const auto intensity = [&](const char* name) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        return d.load(p::join(w.root, std::string("prefabs/") + name), issues) && !d.roots().empty() ? d.find(d.roots()[0])->components["Light"].find("intensity")->as_double() : -1.0;
    };
    // beside the object: the edit stays; in the object: the prefab has it
    JAGE_CHECK(during([&] { JAGE_CHECK(w.create("Other")); }).ok && intensity("Crate") == 30 && has(w, "Other"));
    JAGE_CHECK(w.s.run("edit.undo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(!made(w, "Crate") && has(w, "Other"));
    JAGE_CHECK(during([&] { JAGE_CHECK(light(w, id, 70)); }).ok && intensity("Crate") == 70 && instances(w, "prefabs/Crate") == 1);
    // the object goes: nothing is made and nothing is left behind
    id = crate_in(w, "Gone");
    const ed::CommandResult gone = during([&] { JAGE_CHECK(w.s.run("entity.delete", obj({{"ids", ids({id})}})).ok); }, "prefabs/Gone");
    JAGE_CHECK(!gone.ok && gone.error.find("its objects are gone") != std::string::npos && !made(w, "Gone") && w.s.project()->document("Gone") == nullptr);
    // another scene shown meanwhile: the instance still lands where its object stood, and that scene stays shown
    JAGE_CHECK(w.s.run("scene.new", named("second")).ok && w.s.open_scene("main", error) != nullptr);
    w.s.set_active("main");
    id = crate_in(w, "Far");
    JAGE_CHECK(during([&] { w.s.set_active("second"); }, "prefabs/Far").ok);
    JAGE_CHECK(w.s.active()->name == "second" && instances(w, "prefabs/Far") == 1 && w.s.document("second")->undo->undo_count() == 0);
    // a close waits for the step that still writes, and its save has the instance
    w.s.set_active("main");
    id = crate_in(w, "Late");
    w.answer = ed::UnsavedAnswer::Save;
    ed::CommandResult closing;
    JAGE_CHECK(during([&] { closing = w.begin("scene.close"); }, "prefabs/Late").ok);
    closing = w.ended(std::move(closing));
    JAGE_CHECK(closing.ok && w.s.document("main") == nullptr && made(w, "Late") && w.in("scenes/main", "prefabs/Late"));
}

JAGE_TEST(saves_beside, a_prefab_that_does_not_write_is_told_and_leaves_the_objects) {
    Window w;
    const sc::LocalId id = crate_in(w);
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write prefabs/Crate/") ? ed::FileFault::Fail : ed::FileFault::None; });
    const ed::CommandResult r = w.run("prefab.create", obj({{"ids", ids({id})}}));
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.starts_with("cannot save prefab Crate: ") && !made(w, "Crate") && w.s.project()->document("Crate") == nullptr);
    JAGE_CHECK(w.s.document("main")->doc->find(id) != nullptr && instances(w, "prefabs/Crate") == 0);
}

// A material made for a test, its files done.
std::string paint_in(Window& w) {
    const ed::CommandResult r = w.run("material.new", named("Paint"));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    const j::Value* const path = r.value.find("path");
    JAGE_CHECK(r.ok && path != nullptr);
    return path != nullptr ? path->as_string() : std::string();
}
j::Value smooth(const std::string& path, double value) { return obj({{"path", j::Value(path)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(value)}, {"merge", yes()}}); }
double smoothness(Window& w, const std::string& path) {
    const ed::CommandResult r = w.s.run("material.get", obj({{"path", j::Value(path)}}));
    const j::Value* const all = r.value.find("properties");
    const j::Value* const v = all != nullptr ? all->find("_Smoothness") : nullptr;
    return v != nullptr ? v->as_double() : -1;
}

// Bug: every command with a small file step wrote it, and took it back, on the window's thread: 11 ms and more for one file of 6 KB.
JAGE_TEST(saves_beside, a_small_file_step_is_made_and_taken_back_beside_the_frames) {
    Window w;
    const auto writes_nothing = [&](const char* command, const j::Value& params) {
        w.thread = {};
        const ed::CommandResult r = w.run(command, params);
        while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
        w.thread.print(command);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && w.thread.writes == 0);
        return r;
    };
    const std::string paint = writes_nothing("material.new", named("Paint")).value.find("path")->as_string();
    const double before = smoothness(w, paint);
    (void)writes_nothing("material.set", smooth(paint, 0.25));
    JAGE_CHECK(smoothness(w, paint) == 0.25);
    (void)writes_nothing("edit.undo", obj({}));
    JAGE_CHECK(smoothness(w, paint) == before);
    (void)writes_nothing("edit.redo", obj({}));
    JAGE_CHECK(smoothness(w, paint) == 0.25);
    const std::string mood = writes_nothing("volume.new", named("Mood")).value.find("path")->as_string();
    (void)writes_nothing("volume.effect.add", obj({{"path", j::Value(mood)}, {"effect", j::Value("Bloom")}}));
    JAGE_CHECK(w.in("assets", "Bloom"));
    (void)writes_nothing("shadergraph.new", obj({{"path", j::Value("shaders/Wave.shadergraph.json")}}));
    (void)writes_nothing("shadergraph.add_node", obj({{"path", j::Value("shaders/Wave.shadergraph.json")}, {"kind", j::Value("Multiply")}, {"x", j::Value(40.0)}, {"y", j::Value(40.0)}}));
    JAGE_CHECK(w.in("assets/shaders", "Multiply"));
}

// A slider moves faster than a slow disk writes: the newest value counts, and the drag is one undo step.
JAGE_TEST(saves_beside, a_drag_over_a_slow_disk_keeps_its_newest_value_and_is_one_step) {
    Window w;
    const std::string paint = paint_in(w);
    const double before = smoothness(w, paint);
    std::vector<ed::CommandResult> asked;
    {
        const ed::test::HeldFlush held;
        for (int i = 1; i <= 9; ++i) { asked.push_back(w.begin("material.set", smooth(paint, 0.1 * i))); w.frame(); }
        JAGE_CHECK(std::ranges::all_of(asked, [](const ed::CommandResult& r) { return r.ok && r.later != nullptr; }));
    }
    JAGE_CHECK(w.s.waiting_turns.size() == 1);
    if (w.s.waiting_turns.empty()) return;
    const auto turn = w.s.waiting_turns.back();
    JAGE_CHECK(!turn.expired());
    for (ed::CommandResult& r : asked) { r = w.ended(std::move(r)); JAGE_CHECK(r.ok && !r.later); }
    JAGE_CHECK(turn.expired());
    JAGE_CHECK(j::write(asked[1].value) == j::write(asked.back().value));
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    w.thread.print("a drag");
    JAGE_CHECK(smoothness(w, paint) == 0.1 * 9 && w.thread.writes == 0);
    JAGE_CHECK(w.run("edit.undo").ok && smoothness(w, paint) == before);
}

JAGE_TEST(saves_beside, a_failed_command_and_a_project_close_release_the_waiting_turn) {
    Window w;
    const std::string paint = paint_in(w);
    for (const bool close : {false, true}) {
        ed::CommandResult first, next;
        std::weak_ptr<ed::Session::WaitingTurn> turn;
        {
            const ed::test::HeldFlush held;
            first = w.begin("material.set", smooth(paint, close ? 0.75 : 0.25));
            JAGE_CHECK(!w.s.files_running().empty());
            next = w.begin("material.set", smooth(close ? paint : "missing.material", 0.5));
            JAGE_CHECK(next.later && !w.s.waiting_turns.empty());
            if (!next.later || w.s.waiting_turns.empty()) return;
            turn = w.s.waiting_turns.back();
            JAGE_CHECK(!turn.expired() && !next.later(w.s, next));
        }
        if (close) w.s.close_project();
        else JAGE_CHECK(w.ended(std::move(first)).ok);
        while (next.later && !next.later(w.s, next) && w.deadline.open()) w.frame();
        JAGE_CHECK(!next.later && !next.ok && !next.error.empty());
        JAGE_CHECK((next.error.find("project was closed") != std::string::npos) == close);
        JAGE_CHECK(turn.expired());
    }
}

JAGE_TEST(saves_beside, a_seated_command_runs_once_and_releases_its_turn_even_if_the_client_leaves) {
    Window w;
    ed::Seat client;
    client.name = "client";
    const ed::SeatScope seat(w.s, &client);
    const std::size_t before = w.s.document("main")->doc->entity_count();
    auto first = ed::in_turn(w.s, "entity.create", {named("Box")});
    auto second = first;
    const auto turn = w.s.waiting_turns.back();
    JAGE_CHECK(!turn.expired());
    JAGE_CHECK(first.later && first.later(w.s, first) && first.ok);
    JAGE_CHECK(second.later && second.later(w.s, second) && second.ok);
    JAGE_CHECK(j::write(first.value) == j::write(second.value));
    JAGE_CHECK(w.s.document("main")->doc->entity_count() == before + 1);
    JAGE_CHECK(turn.expired());
    auto abandoned = ed::in_turn(w.s, "entity.create", {named("Dropped")});
    const auto dropped = w.s.waiting_turns.back();
    JAGE_CHECK(abandoned.later && !dropped.expired());
    abandoned = {};
    JAGE_CHECK(dropped.expired());
}

// Bug: every value of a drag stayed a file step of its own inside the one undo step: Cmd+Z wrote the file once per value on the window's thread.
JAGE_TEST(saves_beside, the_undo_of_a_drag_is_one_file_step_beside_the_frames) {
    Window w;
    const std::string paint = paint_in(w);
    const double before = smoothness(w, paint);
    // the entries of the kept store this process holds for its undo steps
    const auto held = [&] {
        std::vector<p::FileInfo> folders, files;
        std::size_t n = 0;
        const std::string kept = p::join(w.root, "cache/recovery/kept");
        (void)p::list_directory(kept, folders);
        for (const p::FileInfo& e : folders) {
            if (!e.directory) continue;
            files.clear();
            (void)p::list_directory(p::join(kept, e.name), files);
            n += std::ranges::any_of(files, [](const p::FileInfo& f) { return f.name.starts_with("hold-"); }) ? 1 : 0;
        }
        return n;
    };
    const std::size_t steps = w.s.undo_mark(), entries = held();
    w.thread = {};
    for (int i = 1; i <= 6; ++i) JAGE_CHECK(w.run("material.set", smooth(paint, 0.1 * i)).ok);
    for (int i = 0; i < 300 && held() != entries + 1; ++i) w.frame();
    w.thread.print("a drag of six values");
    std::printf("    %zu entries held for the drag\n", held() - entries);
    // the first state and the last stay, what lay between is let go, and none of it on a frame
    JAGE_CHECK(w.s.undo_mark() == steps + 1 && held() == entries + 1 && w.thread.writes == 0 && smoothness(w, paint) == 0.1 * 6);
    w.thread = {};
    ed::CommandResult back = w.begin("edit.undo");
    JAGE_CHECK(back.ok && back.later != nullptr && !w.s.files_running().empty());
    back = w.ended(std::move(back));
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    w.thread.print("its undo");
    JAGE_CHECK(back.ok && w.thread.writes == 0 && smoothness(w, paint) == before && w.s.undo_mark() == steps);
    w.thread = {};
    back = w.run("edit.redo");
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    w.thread.print("its redo");
    JAGE_CHECK(back.ok && w.thread.writes == 0 && smoothness(w, paint) == 0.1 * 6 && w.s.undo_mark() == steps + 1);
}

// The look for a step a killed editor left open is the next step's own job's: found, the step is taken back first and the new one runs after it.
JAGE_TEST(saves_beside, a_step_left_open_is_found_by_the_next_steps_job_and_taken_back_first) {
    Window w;
    const std::string paint = paint_in(w);
    const double before = smoothness(w, paint);
    const auto open = [&] {
        std::vector<p::FileInfo> marks;
        (void)p::list_directory(p::join(w.root, "cache/recovery/kept/open"), marks);
        return marks.size();
    };
    // the process ends where the step's end is written: its files are changed, its mark stands
    std::atomic<int> journals{0};
    ed::set_file_fault([&](std::string_view at) { return at == "journal" && ++journals == 2 ? ed::FileFault::Crash : ed::FileFault::None; });
    const ed::CommandResult cut = w.run("material.set", obj({{"path", j::Value(paint)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.3)}}));
    ed::set_file_fault({});
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(!cut.ok && open() == 1);
    const ed::CommandResult next = w.run("material.new", named("Other"));
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    if (!next.ok) std::printf("    %s\n", next.error.c_str());
    const j::Value* const made = next.value.find("path");
    JAGE_CHECK(next.ok && open() == 0 && smoothness(w, paint) == before && made != nullptr && p::exists(p::join(w.root, "assets/" + made->as_string())));
}

// Cmd+Z held over a slow disk: what waits is bounded, so the undo ends soon after the key is up.
JAGE_TEST(saves_beside, a_held_undo_does_not_run_on_after_the_key) {
    Window w;
    const std::string paint = paint_in(w);
    const double before = smoothness(w, paint);
    for (int i = 1; i <= 8; ++i) JAGE_CHECK(w.run("material.set", obj({{"path", j::Value(paint)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.11 * i)}})).ok);
    std::vector<ed::CommandResult> pressed;
    {
        const ed::test::HeldFlush held;
        for (int i = 0; i < 20; ++i) { pressed.push_back(w.begin("edit.undo")); w.frame(); }
    }
    for (ed::CommandResult& r : pressed) { r = w.ended(std::move(r)); JAGE_CHECK(r.ok); }
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    std::printf("    20 presses over one step: %.2f left of 0.88, %.2f before the first\n", smoothness(w, paint), before);
    JAGE_CHECK(smoothness(w, paint) == 0.11 * 5 && before != 0.11 * 5);
}

// Bug: a command that met another step's files was refused, and what a person had asked for did not happen.
JAGE_TEST(saves_beside, what_meets_another_steps_files_waits_for_them) {
    Window w;
    std::string error;
    const sc::LocalId id = crate_in(w);
    const std::string paint = paint_in(w);
    // during a save: the prefab is made after it
    ed::CommandResult prefab, set, saved, played;
    {
        const ed::test::HeldFlush held;
        const ed::CommandResult save = w.begin("scene.save");
        JAGE_CHECK(save.ok && w.s.saving("main"));
        prefab = w.begin("prefab.create", obj({{"ids", ids({id})}}));
        for (int i = 0; i < 10; ++i) w.frame();
        JAGE_CHECK(prefab.ok && prefab.later != nullptr && !made(w, "Crate"));
    }
    prefab = w.ended(std::move(prefab));
    if (!prefab.ok) std::printf("    %s\n", prefab.error.c_str());
    JAGE_CHECK(prefab.ok && made(w, "Crate") && instances(w, "prefabs/Crate") == 1);
    // during a file step: the save, a scan and an edit of another material follow it
    {
        const ed::test::HeldFlush held;
        set = w.begin("material.set", smooth(paint, 0.25));
        JAGE_CHECK(!w.s.files_running().empty() && w.create("Meanwhile"));
        saved = w.begin("scene.save");
        played = w.begin("asset.scan");
        for (int i = 0; i < 10; ++i) w.frame();
        JAGE_CHECK(saved.ok && played.ok && played.later != nullptr && !w.in("scenes/main", "Meanwhile"));
    }
    for (ed::CommandResult* r : {&set, &saved, &played}) { *r = w.ended(std::move(*r)); if (!r->ok) std::printf("    %s\n", r->error.c_str()); JAGE_CHECK(r->ok); }
    while ((w.s.saving() || !w.s.files_running().empty()) && w.deadline.open()) w.frame();
    JAGE_CHECK(smoothness(w, paint) == 0.25 && w.in("scenes/main", "Meanwhile") && !w.dirty("main") && w.told.empty());
    // during an undo no edit comes between: it is made after it
    JAGE_CHECK(w.run("material.set", smooth(paint, 0.75)).ok);
    {
        const ed::test::HeldFlush held;
        prefab = w.begin("edit.undo");
        set = w.begin("entity.create", named("After"));
        JAGE_CHECK(prefab.ok && set.ok && set.later != nullptr && !has(w, "After"));
    }
    set = w.ended(std::move(set));
    JAGE_CHECK(set.ok && has(w, "After") && w.ended(std::move(prefab)).ok && smoothness(w, paint) != 0.75);
}

// Commands made of others: their files come first, then the object, and one Undo takes all of it back.
JAGE_TEST(saves_beside, an_object_with_a_file_of_its_own_is_one_step_beside_the_frames) {
    Window w;
    std::string error;
    const std::size_t objects = w.s.document("main")->doc->entity_count(), steps = w.s.undo_mark();
    const auto with_volume = [&] { std::size_t n = 0; const sc::Document& d = *w.s.document("main")->doc; for (const sc::LocalId id : d.all()) n += d.find(id)->components.contains("Volume"); return n; };
    const std::size_t volumes = with_volume();
    ed::CommandResult r = w.run("object.create", obj({{"kind", j::Value("volume")}}));
    w.thread.print("object.create of a volume");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && w.thread.writes == 0 && with_volume() == volumes + 1 && w.s.undo_mark() == steps + 1 && w.in("assets", "jage-volume-profile"));
    JAGE_CHECK(w.run("edit.undo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(with_volume() == volumes && w.s.document("main")->doc->entity_count() == objects && !w.in("assets", "jage-volume-profile"));
    // several at once
    const sc::LocalId id = crate_in(w);
    JAGE_CHECK(w.run("prefab.create", obj({{"ids", ids({id})}})).ok && w.s.save_all(error));
    const std::size_t placed = w.s.undo_mark();
    w.thread = {};
    r = w.run("asset.place", obj({{"prefabs", j::Value(j::Array{j::Value("prefabs/Crate"), j::Value("prefabs/Crate"), j::Value("prefabs/Crate")})}}));
    w.thread.print("asset.place of three");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && w.thread.writes == 0 && instances(w, "prefabs/Crate") == 4 && w.s.undo_mark() == placed + 1);
    JAGE_CHECK(w.run("edit.undo").ok && instances(w, "prefabs/Crate") == 1);
}

// Commands whose reading, computing or writing grows with the project: the frame that asks only starts them, and what they made is there at their answer.
JAGE_TEST(saves_beside, what_grows_with_the_project_is_read_and_written_beside_the_frames) {
    const jage::test::TempDir shelf("saves-beside-library", false);
    const std::string kit = p::join(shelf.path(), "kit"), library = p::join(shelf.path(), "library");
    std::vector<std::uint8_t> pack;
    jage::assets::PackHeader header;
    std::string staged, error;
    JAGE_CHECK(p::create_directories(kit) && p::create_directories(library) && p::write_text(p::join(kit, "crate.json"), "{\"type\":\"material\"}"));
    JAGE_CHECK(jage::assets::pack_folder(kit, "crate-kit", "CC0", "one document", pack, error) && jage::assets::read_pack_header(pack, header, error) &&
               jage::assets::library_publish(library, pack, staged, error) && jage::assets::library_approve(library, "crate-kit", header.revision, error));
    Window w;
    const ed::CommandResult combine = w.s.run("csg.combine.create", named("Block"));
    const j::Value* const at = combine.value.find("created") != nullptr ? combine.value.find("created") : combine.value.find("id");
    JAGE_CHECK(combine.ok && at != nullptr);
    if (at == nullptr) return;
    JAGE_CHECK(w.s.run("csg.brush.create", obj({{"parent", *at}, {"shape", j::Value("Box")}})).ok && w.s.save_all(error));
    struct Ask { const char* command; j::Value params; std::function<bool()> made; };
    const Ask asks[] = {
        {"loc.create", obj({{"base_language", j::Value("en")}}), [&] { return p::exists(p::join(w.root, "localization/source.json")); }},
        {"loc.set", obj({{"term", j::Value("greet")}, {"language", j::Value("en")}, {"text", j::Value("Welcome aboard")}}), [&] { return w.in("localization", "Welcome aboard"); }},
        {"script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Rotor")}}), [&] { return w.in("source", "Rotor"); }},
        {"library.import", obj({{"url", j::Value(library)}, {"name", j::Value("crate-kit")}}), [&] { return p::exists(p::join(w.root, "assets/library/crate-kit/crate.json")); }},
        {"shader.cache", obj({{"cache", j::Value(p::join(w.root, "cache/shaders"))}}), [] { return true; }},
        {"csg.bake", obj({{"id", *at}}), [&] { return w.in("assets", "glTF"); }},
        {"physics.material.migrate", obj({{"dry_run", yes()}}), [] { return true; }}};
    for (const Ask& ask : asks) {
        while ((w.s.saving() || !w.s.files_running().empty()) && w.deadline.open()) w.frame();
        w.thread = {};
        ed::CommandResult r = w.begin(ask.command, ask.params);
        const bool beside = r.later != nullptr;
        r = w.ended(std::move(r));
        while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
        w.thread.print(ask.command);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(beside && r.ok && w.thread.writes == 0 && ask.made());
    }
}

// The migration writes every document of the project: a scene edited meanwhile keeps its open version, marked, and the answer names it.
JAGE_TEST(saves_beside, what_is_edited_while_the_project_migrates_stays) {
    Window w([](const std::string& root) {
        JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
        JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"), R"({"format": "jage-scene", "version": 3, "name": "main", "kind": "scene", "objects": ["aaaaab"], "next_id": 2})"));
        JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/aaaaab.json"),
            R"({"id": "aaaaab", "stable": "a0d10000000000bb", "name": "Crate", "components": {"Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}, "Collider": {"$v": 1, "friction": 0.8, "restitution": 0.25}}})"));
    });
    if (w.dirty("main")) JAGE_CHECK(w.run("scene.save").ok);
    ed::CommandResult r = w.begin("physics.material.migrate");
    JAGE_CHECK(r.ok && r.later != nullptr && w.create("Meanwhile"));
    r = w.ended(std::move(r));
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); JAGE_CHECK(r.ok); return; }
    JAGE_CHECK(r.value.find("materials")->as_array().size() == 1 && p::is_directory(p::join(w.root, "assets/physics/materials")));
    JAGE_CHECK(w.dirty("main") && has(w, "Meanwhile") && has(w, "Crate"));
    JAGE_CHECK(std::ranges::any_of(r.value.find("issues")->as_array(), [](const j::Value& i) { return i.as_string().starts_with("main: edited while the migration ran"); }));
}

// Every device call of these goes to the stand-in tools main.cpp allows.
JAGE_TEST(saves_beside, build_and_run_checks_the_tools_and_lists_the_devices_beside_the_frames) {
    const jage::test::TempDir tmp("saves-beside-run");
    const package_fixture::EnvVar home("JAGE_EXPORT_HOME", tmp.child("home")), android("ANDROID_HOME", ""), build_args("JAGE_STANDIN_IOS_BUILD_ARGS", tmp.child("build-args.txt"));
    Window w;
    w.s.jage_program = JAGE_STANDIN_IOS_BUILD;
    p::clear_dialog_answers();
    // no Android tools in this home: the finding is the answer, and nothing was saved or started
    JAGE_CHECK(w.create("Crate"));
    ed::CommandResult r = w.begin("build.and-run", obj({{"platform", j::Value("android")}, {"device", j::Value("NONE")}}));
    JAGE_CHECK(r.later != nullptr);
    r = w.ended(std::move(r));
    w.thread.print("a run its tools refuse");
    JAGE_CHECK(!r.ok && r.error.starts_with("the Android tools a build needs are missing") && r.value.find("finding") != nullptr && w.thread.files == 0);
    JAGE_CHECK(w.dirty("main") && w.s.operations().list().empty());
    if (jage::build::host_platform() != "macos") return;
    const xcrun_fixture::StandinXcrun xcrun(tmp, "devicectl-ipad.json");
    // the remembered device is asked for by the name the list has now; without a yes nothing is saved
    w.s.build_and_run = obj({{"platform", j::Value("ios")}, {"device", j::Value("Fixture iPad")}});
    w.thread = {};
    r = w.run("build.and-run");
    w.thread.print("a run nobody said yes to");
    std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.find("no build of yours went to Fixture iPad") != std::string::npos && xcrun.called("devicectl list devices") && w.thread.files == 0);
    JAGE_CHECK(w.dirty("main") && w.s.operations().list().empty());
    // with a yes: what was edited during the check is in the save the build reads
    p::queue_dialog_answer({true, {}, p::MessageResult::Yes});
    r = w.begin("build.and-run");
    JAGE_CHECK(r.later && w.create("Meanwhile"));
    r = w.ended(std::move(r));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && w.s.operations().list().size() == 1 && w.in("scenes/main", "Meanwhile"));
    // the list alone
    w.thread = {};
    r = w.run("device.list", obj({{"platform", j::Value("ios")}}));
    JAGE_CHECK(r.ok && r.value.find("devices")->as_array().size() == 1 && w.thread.files == 0);
}

JAGE_TEST(saves_beside, a_child_that_reads_the_project_starts_after_the_save) {
    Window w;
    w.s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(w.create("Crate"));
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write scenes/main/") ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(!w.run("asset.derive").ok && w.s.operations().latest_id("derive") == 0 && w.dirty("main") && !w.told.empty());
    ed::set_file_fault({});
    w.thread = {};
    ed::CommandResult r;
    {
        const ed::test::HeldFlush held;
        r = w.begin("asset.derive");
        for (int i = 0; i < 3; ++i) w.frame();
        JAGE_CHECK(r.later && w.s.operations().latest_id("derive") == 0);
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
    }
    w.thread.print("derive with a save");
    JAGE_CHECK(r.ok && r.value.find("operation") != nullptr && w.thread.files == 0 && w.in("scenes/main", "Crate"));
    const std::uint64_t id = w.s.operations().latest_id("derive");
    JAGE_CHECK(id != 0);
    (void)w.s.run("operation.cancel", obj({{"id", j::Value(static_cast<std::int64_t>(id))}}));
}

namespace {
// Another program writes `to` for `from` in a file of the folder.
bool rewritten(const Window& w, const std::string& folder, const std::string& from, const std::string& to) {
    std::vector<p::FileInfo> files;
    (void)p::list_directory(p::join(w.root, folder), files);
    for (const p::FileInfo& f : files) {
        const std::string at = p::join(p::join(w.root, folder), f.name);
        std::string text;
        if (f.directory || !p::read_text(at, text)) continue;
        if (const std::size_t found = text.find(from); found != std::string::npos) return p::write_text(at, text.replace(found, from.size(), to));
    }
    return false;
}
std::string kept_of(Window& w, std::string_view what) {
    const ed::CommandResult r = w.run("project.recover");
    const j::Value* const all = r.value.find("kept");
    if (all != nullptr) for (const j::Value& k : all->as_array()) if (k.find("what")->as_string().find(what) != std::string::npos) return k.find("id")->as_string();
    return {};
}
template <class Until> void frames(Window& w, const Until& until) { while (!until() && w.deadline.open()) w.frame(); }
}  // namespace

// Every way into the reload: the question on coming back, the command, the save's question. What is edited meanwhile is never lost.
JAGE_TEST(saves_beside, a_scene_another_program_changed_is_read_again_beside_the_frames) {
    Window w([](const std::string& root) { fill(root, 300); });
    int questions = 0;
    ed::ReloadAnswer answer = ed::ReloadAnswer::Reload;
    w.s.ask_reload = [&](const std::string&, bool) { ++questions; return answer; };
    const std::string objects = "scenes/main/objects";
    JAGE_CHECK(rewritten(w, objects, "\"Object 7\"", "\"Theirs\""));
    w.thread.watch([&] { w.s.check_disk(); });
    frames(w, [&] { return has(w, "Theirs"); });
    w.thread.print("another program's change");
    JAGE_CHECK(questions == 1 && has(w, "Theirs") && !w.dirty("main") && w.thread.files == 0);
    // the command
    JAGE_CHECK(rewritten(w, objects, "\"Object 8\"", "\"Again\""));
    w.thread = {};
    ed::CommandResult r = w.run("scene.reload");
    frames(w, [&] { return has(w, "Again"); });
    w.thread.print("scene.reload");
    JAGE_CHECK(r.ok && has(w, "Again") && w.thread.files == 0);
    // an edit during the read: the open version stays, marked, and the next save asks
    JAGE_CHECK(rewritten(w, objects, "\"Object 9\"", "\"Late\""));
    r = w.begin("scene.reload");
    JAGE_CHECK(r.ok && !has(w, "Late") && w.create("Meanwhile"));
    frames(w, [&] { return w.s.files_running().empty(); });
    JAGE_CHECK(has(w, "Meanwhile") && w.dirty("main") && !has(w, "Late"));
    // the save asks, and the reload it leads to keeps the open version aside
    w.thread = {};
    JAGE_CHECK(w.begin("scene.save").ok);
    frames(w, [&] { return has(w, "Late"); });
    w.thread.print("a save that is answered with Reload");
    JAGE_CHECK(questions == 2 && has(w, "Late") && !has(w, "Meanwhile") && !w.dirty("main") && w.thread.files == 0);
    // Keep Mine leaves the file and marks the scene
    answer = ed::ReloadAnswer::KeepMine;
    JAGE_CHECK(rewritten(w, objects, "\"Object 10\"", "\"Not mine\""));
    w.s.check_disk();
    frames(w, [&] { return questions == 3; });
    JAGE_CHECK(!has(w, "Not mine") && w.dirty("main") && w.run("scene.save").ok);
    frames(w, [&] { return !w.s.saving(); });
    JAGE_CHECK(!w.dirty("main") && !w.in("scenes/main", "Not mine") && w.in("cache/recovery/kept", "Not mine"));
}

// Bug: a reload and a save in a window go through a copy of the scene, which lost "space": scene.json was written without it
JAGE_TEST(saves_beside, a_scene_keeps_its_space_through_a_reload_and_a_save) {
    namespace g = jage::core::geo;
    const auto triple = [](const jage::core::Vec3d& v) { return j::Value(j::Array{j::Value(v.x), j::Value(v.y), j::Value(v.z)}); };
    const jage::core::Vec3d quay = g::to_ecef({54.5, 10.5, 0}), ship = g::to_ecef({54.51, 10.52, 0});
    for (const sc::WorldSpace space : {sc::WorldSpace::Geodetic, sc::WorldSpace::Flat}) for (const bool reloaded : {true, false}) {
        const std::string of_scene(sc::world_space_name(space));
        sc::LocalId sails;
        Window w([&](const std::string& root) {
            sc::Document main;
            std::vector<sc::Issue> issues;
            const std::string at = p::join(root, "scenes/main");
            JAGE_CHECK(main.load(at, issues));
            main.set_space(space);
            const auto place = [&](const char* name, const jage::core::Vec3d& ecef) {
                sc::Entity& e = main.create(name, {});
                e.components["Transform"] = obj({});
                e.components["WorldPosition"] = obj({{"ecef", triple(ecef)}});
                return e.id;
            };
            (void)place("Quay", quay);
            sails = place("Ship", ship);
            JAGE_CHECK(main.save(at, issues));
        });
        w.s.ask_reload = [](const std::string&, bool) { return ed::ReloadAnswer::Reload; };
        const auto in_file = [&] {
            std::string text;
            j::Value v;
            j::ParseError error;
            const j::Value* const said = p::read_text(p::join(w.root, "scenes/main/scene.json"), text) && j::parse(text, v, error) ? v.find("space") : nullptr;
            return said != nullptr ? said->as_string() : std::string("nothing");
        };
        const auto scene = [&]() -> const sc::Document& { return *w.s.document("main")->doc; };
        JAGE_CHECK(scene().space() == space && in_file() == of_scene);
        if (reloaded) {
            JAGE_CHECK(rewritten(w, "scenes/main/objects", "\"Ship\"", "\"Renamed\""));
            w.s.check_disk();
            frames(w, [&] { return has(w, "Renamed"); });
            JAGE_CHECK(has(w, "Renamed") && scene().space() == space && !w.dirty("main"));
        }
        const sc::Entity* const e = scene().find(sails);
        JAGE_CHECK(e != nullptr && j::write(*e->components.at("WorldPosition").find("ecef")) == j::write(triple(ship)));
        if (space == sc::WorldSpace::Geodetic) {
            JAGE_CHECK(w.run("play.start", obj({{"compile", j::Value(false)}})).ok);
            frames(w, [&] { (void)w.s.start_ready_play(); return w.s.playing() && !w.s.play_starting(); });
            JAGE_CHECK(w.s.playing() && w.s.origin() != nullptr);
            const sc::Transform* const t = w.s.playing() ? w.s.world()->get_read<sc::Transform>(w.s.play_entity(sails)) : nullptr;
            if (t != nullptr && w.s.origin() != nullptr) {
                const jage::schema::Vec3 wanted = jage::geo::to_render(g::enu_frame_at(w.s.origin()->state().ecef), ship);
                JAGE_CHECK(w.s.origin()->state().space == space);
                JAGE_CHECK(std::fabs(t->position.x - wanted.x) < 0.01f && std::fabs(t->position.y - wanted.y) < 0.01f && std::fabs(t->position.z - wanted.z) < 0.01f);
            } else JAGE_CHECK(false);
            w.s.stop();
        }
        JAGE_CHECK(w.create("Edit") && w.run("scene.save").ok);
        frames(w, [&] { return !w.s.saving(); });
        std::printf("    a %s scene, %s: scene.json says %s after the save\n", of_scene.c_str(), reloaded ? "reloaded" : "not reloaded", in_file().c_str());
        JAGE_CHECK(!w.dirty("main") && w.in("scenes/main", "\"Edit\"") && in_file() == of_scene && scene().space() == space);
    }
}

// Bug: the copies of before went on the window's thread when a save ended while the next copy was written
JAGE_TEST(saves_beside, a_save_that_ends_during_a_recovery_copy_leaves_the_older_ones_to_a_job) {
    Window w;
    w.s.autosave_enabled = true;
    w.s.autosave_quiet_seconds = 1;
    std::string error;
    JAGE_CHECK(w.create("Crate") && w.s.write_recovery_copy(error));
    const std::string folder = w.s.recovery_folder();
    const auto offered = [&](const char* copy) { return p::exists(p::join(p::join(folder, copy), "state.json")); };
    JAGE_CHECK(offered("00000001") && w.create("Lid"));
    {
        const ed::test::HeldCopy copy;
        w.s.tick(1.1f);
        w.thread = {};
        JAGE_CHECK(w.s.background_running("recovery-copy") && w.begin("scene.save").ok);
        frames(w, [&] { return !w.s.saving() && !offered("00000001"); });
        w.thread.print("a save that ends during a recovery copy");
        JAGE_CHECK(!offered("00000001") && w.s.background_running("recovery-copy") && w.thread.files == 0);
        JAGE_CHECK(!w.dirty("main") && w.create("Later"));
    }
    frames(w, [&] { return w.s.background().empty(); });
    JAGE_CHECK(w.s.recovery_folder() == folder && !offered("00000002") && offered("00000003"));
}

JAGE_TEST(saves_beside, kept_and_recovered_versions_open_beside_the_frames) {
    Window w([](const std::string& root) { fill(root, 300); });
    JAGE_CHECK(w.create("Dropped") && w.run("scene.reload", obj({{"discard", yes()}})).ok);
    frames(w, [&] { return !has(w, "Dropped"); });
    const std::string id = kept_of(w, "reloaded");
    JAGE_CHECK(!has(w, "Dropped") && !id.empty() && w.create("Now"));
    // its opening keeps the open version in turn, with the edit made while that was written
    w.thread = {};
    JAGE_CHECK(w.begin("project.recover", obj({{"from", j::Value(id)}})).ok && w.create("Meanwhile"));
    frames(w, [&] { return has(w, "Dropped"); });
    w.thread.print("a kept version");
    JAGE_CHECK(has(w, "Dropped") && !has(w, "Now") && w.dirty("main") && w.thread.files == 0 && w.in("cache/recovery/kept", "Meanwhile"));
    // what a session that was killed left: its folder copied while it lives, as a kill leaves it
    std::string error;
    JAGE_CHECK(w.create("Lost") && w.s.write_recovery_copy(error));
    const std::string own = w.s.recovery_folder(), left = own + "-left";
    std::vector<std::string> pending{""};
    while (!pending.empty()) {
        const std::string at = pending.back();
        pending.pop_back();
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::create_directories(p::join(left, at)) && p::list_directory(p::join(own, at), files));
        for (const p::FileInfo& f : files) {
            const std::string below = at.empty() ? f.name : p::join(at, f.name);
            std::vector<std::uint8_t> bytes;
            if (f.directory) pending.push_back(below);
            else if (f.name != "lock") JAGE_CHECK(p::read_file(p::join(own, below), bytes) && p::write_file(p::join(left, below), bytes));
        }
    }
    // refused over unsaved work, after its look at the disk: the person's answer comes once it has ended, and its reason stands in the console once
    const ed::CommandResult refused = w.run("project.recover", obj({{"choice", j::Value("keep")}}));
    std::size_t lines = 0;
    for (const ed::ConsoleEntry& e : w.s.console()) if (e.message.find("main is open with unsaved changes") != std::string::npos) lines += e.count;
    JAGE_CHECK(!refused.ok && refused.error.find("main is open with unsaved changes") != std::string::npos && lines == 1);
    JAGE_CHECK(w.run("scene.save").ok);
    frames(w, [&] { return !w.s.saving(); });
    JAGE_CHECK(rewritten(w, "scenes/main/objects", "\"Lost\"", "\"Gone\"") && w.run("scene.reload").ok);
    frames(w, [&] { return has(w, "Gone"); });
    w.thread = {};
    JAGE_CHECK(w.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
    frames(w, [&] { return has(w, "Lost") && !p::exists(left); });
    w.thread.print("the copies of a killed session");
    JAGE_CHECK(has(w, "Lost") && w.dirty("main") && w.thread.files == 0 && !p::exists(left) && !w.s.recovery_folder().empty());
}

// A close still writes what it gave up: the window waits for it between its frames, not in one.
JAGE_TEST(saves_beside, a_kept_version_opens_after_the_versions_that_are_being_written) {
    std::atomic<bool> go{false};
    Window w;
    w.answer = ed::UnsavedAnswer::Discard;
    JAGE_CHECK(w.create("Crate") && w.run("scene.close").ok && w.s.document("main") == nullptr);
    const std::string id = kept_of(w, "closed");
    JAGE_CHECK(!id.empty() && w.s.start_background("kept-versions", "Keeping what is not saved", [&go] {
        const jage::test::HangDeadline wait(20);
        while (!go && wait.open()) p::sleep_ns(1'000'000);
    }, {}, w.error));
    w.thread = {};
    ed::CommandResult r = w.begin("project.recover", obj({{"from", j::Value(id)}}));
    for (int i = 0; i < 5; ++i) w.frame();
    JAGE_CHECK(r.ok && w.s.keeping_versions() && w.s.document("main") == nullptr);
    go = true;
    r = w.ended(std::move(r));
    frames(w, [&] { return w.s.document("main") != nullptr; });
    w.thread.print("a kept version behind a close");
    JAGE_CHECK(r.ok && w.s.document("main") != nullptr && has(w, "Crate") && w.dirty("main") && w.thread.files == 0);
}

// What only reads: a comparison, a check, the annotations.
JAGE_TEST(saves_beside, what_a_command_only_reads_is_read_beside_the_frames) {
    namespace ann = jage::player::annotate;
    const jage::test::TempDir shelf("saves-beside-annotations", false);
    Window w([](const std::string& root) { fill(root, 300); });
    ann::Annotation a;
    std::string package, error;
    a.project_id = "game";
    a.category = "look";
    a.summary = "A seam";
    a.image.width = a.image.height = 1;
    const std::vector<std::uint8_t> picture{1, 2, 3};
    JAGE_CHECK(ann::write_annotation(shelf.path(), a, picture, picture, package, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(w.create("Fresh"));
    const j::Value of = obj({{"id", j::Value(a.id)}}), at(p::join(shelf.path(), "run.sfsnap"));
    std::string hash;
    const auto count = [](const ed::CommandResult& r, const char* list) { const j::Value* const v = r.value.find(list); return v != nullptr ? v->as_array().size() : std::size_t{999}; };
    struct Ask { const char* command; j::Value params; std::function<bool(const ed::CommandResult&)> good; };
    const Ask asks[] = {
        {"scene.diff", obj({}), [](const ed::CommandResult& r) { return r.value.find("text")->as_string().find("Fresh") != std::string::npos; }},
        {"scene.validate", obj({}), [&](const ed::CommandResult& r) { return count(r, "issues") < 999; }},
        {"project.recover", obj({}), [&](const ed::CommandResult& r) { return count(r, "kept") < 999; }},
        {"annotate.import", obj({{"dir", j::Value(shelf.path())}}), [&](const ed::CommandResult& r) { return count(r, "imported") == 1; }},
        {"annotate.list", obj({}), [&](const ed::CommandResult& r) { return count(r, "inbox") == 1; }},
        {"annotate.show", of, [](const ed::CommandResult& r) { return r.value.find("summary")->as_string() == "A seam"; }},
        {"annotate.promote", of, [](const ed::CommandResult& r) { return r.value.find("id") != nullptr; }},
        {"annotate.jump_camera", of, [](const ed::CommandResult& r) { return r.value.find("fov") != nullptr; }},
        {"world.snapshot", obj({{"file", at}, {"scenario", j::Value("ecs-churn")}, {"steps", j::Value(2)}}), [&](const ed::CommandResult& r) { hash = r.value.find("hash")->as_string(); return p::exists(at.as_string()); }},
        {"world.restore", obj({{"file", at}}), [&](const ed::CommandResult& r) { return r.value.find("restored_hash")->as_string() == hash; }},
        {"world.fork", obj({{"file", at}, {"forks", j::Value(2)}}), [](const ed::CommandResult& r) { return r.value.find("forks")->as_int() == 2; }}};
    for (const Ask& ask : asks) {
        w.thread = {};
        ed::CommandResult r = w.begin(ask.command, ask.params);
        const bool beside = r.later != nullptr;
        r = w.ended(std::move(r));
        w.thread.print(ask.command);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(beside && r.ok && ask.good(r) && w.thread.files == 0);
    }
}

// The overlay's two pictures are packed and written on a job; a pin set meanwhile is not lost with the overlay.
JAGE_TEST(saves_beside, an_annotation_is_saved_beside_the_frames) {
    Window w;
    std::string error, folder, why;
    int ended = 0;
    const auto then = [&](ed::Session&, const std::string& at, const std::string& failed) { ++ended; folder = at; why = failed; };
    const auto marks = [&]() -> jage::player::annotate::Marks& { return ed::viewport_annotate_state(w.s).desk.draft.marks; };
    const auto pin = [&](float x) { (void)marks().press(x, 0.5f, 640.0f, 360.0f, {}); (void)marks().release(x, 0.5f, 640.0f, 360.0f, {}); };
    JAGE_CHECK(ed::viewport_annotate_open(w.s, error));
    pin(0.3f);
    w.thread = {};
    w.thread.watch([&] { ed::viewport_annotate_save(w.s, false, then); });
    JAGE_CHECK(ended == 0);
    pin(0.7f);
    frames(w, [&] { return ended == 1; });
    w.thread.print("an annotation");
    if (!why.empty()) std::printf("    %s\n", why.c_str());
    JAGE_CHECK(ended == 1 && why.empty() && p::exists(p::join(folder, "annotation.json")) && w.thread.files == 0);
    JAGE_CHECK(ed::viewport_annotate_state(w.s).active && marks().pins().size() == 2);
    ed::viewport_annotate_save(w.s, false, then);
    frames(w, [&] { return ended == 2; });
    JAGE_CHECK(ended == 2 && why.empty() && !ed::viewport_annotate_state(w.s).active);
    // closed while the job writes: what lies in the inbox does not come back as a draft
    JAGE_CHECK(ed::viewport_annotate_open(w.s, error));
    pin(0.5f);
    ed::viewport_annotate_save(w.s, false, then);
    ed::viewport_annotate_close(w.s);
    JAGE_CHECK(ended == 2 && marks().pins().size() == 1);
    frames(w, [&] { return ended == 3; });
    JAGE_CHECK(ended == 3 && why.empty() && marks().pins().empty());
    // the project closes while the job writes: the save ends in it, and no draft is left there
    const std::string root(w.s.project_folder());
    JAGE_CHECK(ed::viewport_annotate_open(w.s, error));
    pin(0.5f);
    ed::viewport_annotate_save(w.s, false, then);
    JAGE_CHECK(ended == 3);
    w.s.close_project();
    std::vector<p::FileInfo> left;
    (void)p::list_directory(p::join(root, "cache/recovery/annotation"), left);
    std::printf("    closed during the save: %d saves ended, %zu drafts left\n", ended, left.size());
    JAGE_CHECK(ended == 4 && why.empty() && folder.starts_with(root) && p::exists(p::join(folder, "annotation.json")) && left.empty());
}

namespace {
// Holds the first write of a draft on every other thread than the window's, and counts those on that one.
struct HeldDraft {
    inline static std::atomic<bool> go{true}, gave_up{false};
    inline static std::atomic<int> on_window{0};
    inline static std::thread::id window{};
    HeldDraft() {
        window = std::this_thread::get_id();
        go = gave_up = false;
        on_window = 0;
        p::detail::set_write_below_pause([](void*) {
            if (std::this_thread::get_id() == window) { ++on_window; return; }
            const jage::test::HangDeadline wait(5);
            while (!go && wait.open()) p::sleep_ns(1'000'000);
            if (!go) gave_up = true;
        }, nullptr);
    }
    ~HeldDraft() {
        go = true;
        p::detail::set_write_below_pause(nullptr, nullptr);
    }
    HeldDraft(const HeldDraft&) = delete;
    HeldDraft& operator=(const HeldDraft&) = delete;
};
void pin_in_the_view(Window& w, float x) {
    jage::player::annotate::Marks& marks = ed::viewport_annotate_state(w.s).desk.draft.marks;
    (void)marks.press(x, 0.5f, 640.0f, 360.0f, {});
    (void)marks.release(x, 0.5f, 640.0f, 360.0f, {});
}
}  // namespace

JAGE_TEST(saves_beside, a_draft_not_written_yet_is_written_by_a_job_before_its_project_goes) {
    for (const bool opens : {false, true}) {
        Window w;
        const std::string other = p::join(w.dir.path(), "other");
        JAGE_CHECK(sc::Project::create(other, "other", w.error) && ed::viewport_annotate_open(w.s, w.error));
        ed::CommandResult r;
        {
            const HeldDraft held;
            pin_in_the_view(w, 0.5f);
            r = opens ? w.begin("project.open", obj({{"folder", j::Value(other)}})) : w.begin("project.close");
            const bool waited = HeldDraft::gave_up;
            const int own = HeldDraft::on_window;
            std::printf("    %s: the window's thread %s, wrote %d files of the draft\n", opens ? "project.open" : "project.close", waited ? "waited for the job" : "went on", own);
            JAGE_CHECK(r.later != nullptr && !waited && own == 0 && w.s.has_project() && w.s.project()->name() == "game");
            HeldDraft::go = true;
            r = w.ended(std::move(r));
        }
        JAGE_CHECK(r.ok && w.asked == 0 && w.s.has_project() == opens && (!opens || w.s.project()->name() == "other"));
        JAGE_CHECK(w.in("cache/recovery/annotation", "\"annotation\""));
    }
}

JAGE_TEST(saves_beside, a_mark_set_during_the_closing_save_is_kept_or_holds_the_project) {
    Window w;
    w.answer = ed::UnsavedAnswer::Save;
    const std::string root = p::join(p::resolved_path(w.root), "cache/recovery/annotation");
    std::string file;
    std::vector<p::FileInfo> own;
    const auto written = [&] {
        if (p::list_directory(root, own) && own.size() == 1) file = p::join(p::join(root, own.front().name), "draft.json");
        ed::viewport_annotate_tick(w.s, 1.0f / 60.0f);
        return !file.empty() && p::exists(file);
    };
    JAGE_CHECK(ed::viewport_annotate_open(w.s, w.error));
    pin_in_the_view(w, 0.3f);
    frames(w, written);
    JAGE_CHECK(w.create("Crate"));
    ed::CommandResult r;
    {
        const ed::test::HeldFlush held;
        r = w.begin("project.close");
        frames(w, [&] { return w.asked == 1 && ed::test::HeldFlush::there; });
        // the first mark was safe, and from here on a folder at its name refuses the draft's writes
        JAGE_CHECK(w.asked == 1 && p::replace_file(file, p::join(w.root, "aside.json")) && p::create_directories(file) && p::write_text(p::join(file, "taken"), "x"));
        pin_in_the_view(w, 0.7f);
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
    }
    std::printf("    %s\n", r.ok ? "closed" : r.error.c_str());
    JAGE_CHECK(!r.ok && r.error.find(file) != std::string::npos && w.told == r.error && w.in("scenes/main", "Crate"));
    JAGE_CHECK(w.s.has_project() && ed::viewport_annotate_state(w.s).desk.draft.marks.pins().size() == 2);
    JAGE_CHECK(p::remove_directory(file) && w.run("project.close").ok && !w.s.has_project() && p::exists(file));
}

JAGE_TEST(saves_beside, a_save_that_ends_with_its_project_says_whose_it_is) {
    Window w;
    std::string error, folder, why;
    int ended = 0;
    const auto then = [&](ed::Session&, const std::string& at, const std::string& failed) { ++ended; folder = at; why = failed; };
    const std::string first = w.root, second = p::join(w.dir.path(), "second");
    JAGE_CHECK(sc::Project::create(second, "second", error));
    const auto draft = [&] {
        jage::player::annotate::Marks& marks = ed::viewport_annotate_state(w.s).desk.draft.marks;
        (void)marks.press(0.5f, 0.5f, 640.0f, 360.0f, {});
        (void)marks.release(0.5f, 0.5f, 640.0f, 360.0f, {});
    };
    const auto left_in = [&](const std::string& project) {
        std::vector<p::FileInfo> left;
        (void)p::list_directory(p::join(project, "cache/recovery/annotation"), left);
        return left.size();
    };
    for (const bool fails : {false, true}) {
        JAGE_CHECK(w.s.open_project(first, error) && w.s.open_scene("main", error) != nullptr && ed::viewport_annotate_open(w.s, error));
        // a file at the inbox's place, so the save writes nothing
        if (fails) JAGE_CHECK(p::remove_directory(p::join(first, "annotations/inbox")) && p::write_text(p::join(first, "annotations/inbox"), "x"));
        draft();
        w.s.clear_console();
        const int before = ended;
        ed::viewport_annotate_save(w.s, false, then);
        JAGE_CHECK(ended == before);
        JAGE_CHECK(w.s.open_project(second, error));
        for (int i = 0; i < 5; ++i) w.frame();
        const std::string wanted = fails ? "was not saved in the project game" : "to the inbox of the project game";
        std::string said;
        for (const ed::ConsoleEntry& e : w.s.console()) if (e.subsystem == "annotate" && e.message.find("saved") != std::string::npos) said = e.message;
        const ed::ViewportAnnotateState& now = ed::viewport_annotate_state(w.s);
        std::printf("    %s\n    %zu drafts in the first project, %zu in the second\n", said.c_str(), left_in(first), left_in(second));
        JAGE_CHECK(ended == before + 1 && why.empty() == !fails && said.find(wanted) != std::string::npos);
        JAGE_CHECK(!now.saving && now.notice.empty() && now.error.empty() && left_in(first) == (fails ? 1u : 0u) && left_in(second) == 0);
    }
}

JAGE_TEST(saves_beside, a_save_that_ends_with_its_project_resumes_no_play) {
    for (const bool quits : {false, true}) {
        Window w;
        std::string error;
        int ended = 0;
        bool playing = false, paused = false;
        JAGE_CHECK(w.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        frames(w, [&] { (void)w.s.start_ready_play(); return w.s.playing() && !w.s.play_starting(); });
        JAGE_CHECK(w.s.playing() && !w.s.paused() && ed::viewport_annotate_open(w.s, error) && w.s.paused());
        jage::player::annotate::Marks& marks = ed::viewport_annotate_state(w.s).desk.draft.marks;
        (void)marks.press(0.5f, 0.5f, 640.0f, 360.0f, {});
        (void)marks.release(0.5f, 0.5f, 640.0f, 360.0f, {});
        ed::viewport_annotate_save(w.s, false, [&](ed::Session& to, const std::string&, const std::string&) { ++ended; playing = to.playing(); paused = to.paused(); });
        JAGE_CHECK(ended == 0);
        if (quits) w.s.shutdown();
        else w.s.close_project();
        std::printf("    %s: the save ended %d times, in a Play that %s\n", quits ? "the editor quits" : "the project closes", ended, !playing ? "was over" : paused ? "stayed paused" : "ran again");
        JAGE_CHECK(ended == 1 && (!playing || paused));
    }
}

JAGE_TEST(saves_beside, an_update_of_the_open_project_runs_on_a_job_and_its_scenes_follow) {
    if (!has_engine_pin()) return;
    for (const bool edited : {false, true}) {
        Window w(older_main);
        ed::CommandResult r;
        {
            const ed::test::HeldFlush held;
            r = w.begin("project.update");
            for (int i = 0; i < 3; ++i) w.frame();
            JAGE_CHECK(r.later != nullptr && !main_is_current(w.root) && (!edited || w.create("Lid")));
            ed::test::HeldFlush::go = true;
            r = w.ended(std::move(r));
        }
        w.thread.print("project.update");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        // "Of files the window's thread reads and writes only single small ones" (manual 14): the engine's pin in project.json
        JAGE_CHECK(r.ok && w.thread.writes == 1 && w.thread.first_write == "file.write" && w.thread.loads == 0 && main_is_current(w.root));
        // an edit made meanwhile stays, and the report says so
        JAGE_CHECK(w.dirty("main") == edited && has(w, "Lid") == edited);
        JAGE_CHECK((j::write(r.value).find("main: edited while the update ran") != std::string::npos) == edited);
    }
}

namespace {
// A project beside the window's own one that names an engine before this one.
std::string older_beside(Window& w) {
    const std::string other = p::join(w.dir.path(), "older");
    JAGE_CHECK(sc::Project::create(other, "older", w.error));
    older_main(other);
    std::string text;
    j::Value project;
    j::ParseError unread;
    JAGE_CHECK(p::read_text(p::join(other, "project.json"), text) && j::parse(text, project, unread));
    const std::uint64_t revision = jage::core::build_revision();
    jage::core::set_project_engine(project, obj({{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(static_cast<std::int64_t>(revision > 5 ? revision - 5 : 1))}}));
    JAGE_CHECK(p::write_text(p::join(other, "project.json"), j::write(project) + "\n"));
    return other;
}
}  // namespace

JAGE_TEST(saves_beside, a_close_while_another_project_is_updated_asks_about_the_open_one) {
    if (!has_engine_pin()) return;
    Window w;
    const std::string other = older_beside(w);
    w.s.ask_engine_pin = [](const jage::core::EnginePinCheck&) { return ed::Session::EnginePinChoice::Update; };
    ed::CommandResult r, closed;
    {
        const ed::test::HeldFlush held;
        r = w.begin("project.open", obj({{"folder", j::Value(other)}}));
        JAGE_CHECK(w.s.project_opening() != nullptr && w.s.has_project() && w.create("Crate"));
        closed = w.run("project.close");
        std::printf("    %s, asked %d times\n", closed.ok ? "closed" : closed.error.c_str(), w.asked);
        JAGE_CHECK(!closed.ok && w.asked == 1 && w.s.has_project() && w.s.project()->name() == "game" && w.dirty("main"));
        w.answer = ed::UnsavedAnswer::Save;
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
    }
    JAGE_CHECK(r.ok && w.s.has_project() && w.s.project()->name() == "older" && w.in("scenes/main", "Crate"));
}

JAGE_TEST(saves_beside, a_project_of_another_engine_is_updated_on_a_job_before_it_opens) {
    if (!has_engine_pin()) return;
    Window w;
    const std::string other = older_beside(w);
    int asked = 0;
    w.s.ask_engine_pin = [&](const jage::core::EnginePinCheck&) { ++asked; return ed::Session::EnginePinChoice::Update; };
    ed::CommandResult r;
    {
        const ed::test::HeldFlush held;
        r = w.begin("project.open", obj({{"folder", j::Value(other)}}));
        for (int i = 0; i < 3; ++i) w.frame();
        w.thread.print("an update before the opening");
        JAGE_CHECK(r.ok && r.later != nullptr && asked == 1 && w.thread.writes == 0 && w.thread.loads == 0 && !main_is_current(other));
        // the open project is there until the update has ended
        JAGE_CHECK(w.s.project_opening() != nullptr && w.s.has_project() && w.s.project()->name() == "game");
        ed::test::HeldFlush::go = true;
        r = w.ended(std::move(r));
    }
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && asked == 1 && w.s.has_project() && w.s.project()->name() == "older" && w.s.project_opening() == nullptr && main_is_current(other));
}

JAGE_TEST(saves_beside, a_paint_sets_file_is_written_by_a_job) {
    Window w;
    (void)lamp_in(w);
    const ed::CommandResult r = w.run("paint.palette", obj({{"set", j::Value("Wood")}, {"new", yes()}, {"prefabs", j::Value(j::Array{j::Value("prefabs/Lamp")})}}));
    w.thread.print("paint.palette");
    JAGE_CHECK(r.ok && w.thread.writes == 0 && w.in("assets/paint", "prefabs/Lamp"));
    JAGE_CHECK(r.value.find("entries") != nullptr && r.value.find("entries")->as_array().size() == 1);
}

// One scene of 10,000 objects: what each of these costs the window's thread. The figures are printed; the check is the file work.
JAGE_TEST(saves_beside, ten_thousand_objects_hold_no_frame_for_their_files) {
    Window w([](const std::string& root) { fill(root, 10'000); });
    const sc::LocalId id = lamp_in(w);
    const auto measured = [&](const char* what, std::string_view command, const j::Value& params, const std::function<void()>& prepare) {
        prepare();
        for (int i = 0; i < 5; ++i) w.frame();
        w.thread = {};
        const ed::CommandResult r = w.run(command, params);
        w.thread.print(what);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && w.thread.files == 0);
    };
    w.answer = ed::UnsavedAnswer::Save;
    w.s.jage_program = JAGE_CLI_BINARY;
    measured("save", "scene.save", obj({}), [&] { JAGE_CHECK(w.create("One")); });
    measured("apply", "prefab.apply", obj({{"id", j::Value(id.str())}}), [&] { JAGE_CHECK(light(w, id, 50)); });
    measured("a prefab from one object", "prefab.create", obj({{"name", j::Value("Extra")}}), [&] { const sc::LocalId of = crate_in(w, "Extra"); w.s.select({of}, of); });
    measured("back with a save", "prefab.back", obj({{"save", yes()}, {"close", yes()}}), [&] { JAGE_CHECK(w.run("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})).ok && w.create("Bulb")); });
    measured("a build's save", "asset.derive", obj({}), [&] { JAGE_CHECK(w.create("Two")); });
    (void)w.s.run("operation.cancel", obj({{"id", j::Value(static_cast<std::int64_t>(w.s.operations().latest_id("derive")))}}));
    measured("close", "scene.close", obj({}), [&] { JAGE_CHECK(w.create("Three")); });
    JAGE_CHECK(w.in("scenes/main", "Three"));
}

// 250 joined EditStep writes make one kept entry, keep an older unheld version, write beside the frame, and undo/redo cleanly.
JAGE_TEST(saves_beside, joined_edit_step_writes_keep_older_versions_and_run_beside_frame) {
    Window w;
    std::string error;
    JAGE_CHECK(w.run("audio.bus.define", obj({{"bus", j::Value("music")}, {"volume", j::Value(0.25)}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    std::string kept_dir;
    JAGE_CHECK(w.s.project()->cache_file(ed::KeptStore::kFolder, kept_dir, error));
    const ed::KeptStore store(kept_dir);
    std::string older;
    JAGE_CHECK(store.make("main", "older-recovery", older, error));
    const std::size_t before_kept = store.list().size();

    w.thread = {};
    ++w.s.gesture;
    for (int i = 1; i <= 250; ++i) {
        const double vol = static_cast<double>(i) / 250.0;
        const ed::CommandResult r = w.run("audio.bus.define", obj({{"bus", j::Value("music")}, {"volume", j::Value(vol)}}));
        JAGE_CHECK(r.ok);
    }
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    w.thread.print("250 joined audio.bus.define");
    JAGE_CHECK(w.thread.writes == 0);
    JAGE_CHECK(p::exists(store.path(older)));
    JAGE_CHECK(store.list().size() == before_kept + 1);

    const std::string mixer_file = p::join(w.root, "assets/audio/main.mixer.json");
    const auto music_volume = [&]() -> double {
        std::string text;
        j::Value doc;
        j::ParseError pe;
        if (!p::read_text(mixer_file, text) || !j::parse(text, doc, pe)) return -1.0;
        const j::Value* buses = doc.find("buses");
        if (buses == nullptr || buses->type() != j::Type::Array) return -1.0;
        for (const j::Value& b : buses->as_array()) {
            const j::Value* id = b.find("id");
            const j::Value* vol = b.find("volume");
            if (id != nullptr && id->as_string() == "music" && vol != nullptr && vol->is_number()) return vol->as_double();
        }
        return -1.0;
    };
    JAGE_CHECK(std::abs(music_volume() - 1.0) < 1e-6);
    JAGE_CHECK(w.run("edit.undo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(std::abs(music_volume() - 0.25) < 1e-6);
    JAGE_CHECK(w.run("edit.redo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(std::abs(music_volume() - 1.0) < 1e-6);

    // Synchronous joined writes (no coalescing) also reuse one FileTransaction and keep older versions.
    w.s.watch_in_background = false;
    const std::size_t before_sync_kept = store.list().size();
    ++w.s.gesture;
    for (int i = 1; i <= 250; ++i) {
        const double vol = 1.0 - 0.5 * (static_cast<double>(i) / 250.0);
        JAGE_CHECK(w.s.run("audio.bus.define", obj({{"bus", j::Value("music")}, {"volume", j::Value(vol)}})).ok);
    }
    JAGE_CHECK(p::exists(store.path(older)));
    JAGE_CHECK(store.list().size() == before_sync_kept + 1);
    JAGE_CHECK(std::abs(music_volume() - 0.5) < 1e-6);
    JAGE_CHECK(w.s.run("edit.undo").ok && std::abs(music_volume() - 1.0) < 1e-6);
    JAGE_CHECK(w.s.run("edit.redo").ok && std::abs(music_volume() - 0.5) < 1e-6);
}

// Pending edit-files bytes are parsed by surface-table and animation-graph commands so back-to-back edits lose nothing.
JAGE_TEST(saves_beside, pending_edit_files_are_read_by_surface_and_animation_commands) {
    Window w;
    JAGE_CHECK(w.run("audio.surface.define", obj({{"surface", j::Value("init")}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    ++w.s.gesture;
    JAGE_CHECK(w.s.run("audio.surface.define", obj({{"surface", j::Value("a")}})).ok);
    JAGE_CHECK(w.s.run("audio.surface.define", obj({{"surface", j::Value("b")}})).ok);
    w.s.gesture = 0;
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    std::string surfaces_text;
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/audio/main.surfacetable.json"), surfaces_text));
    JAGE_CHECK(surfaces_text.find("\"a\"") != std::string::npos);
    JAGE_CHECK(surfaces_text.find("\"b\"") != std::string::npos);

    JAGE_CHECK(w.run("anim.graph.new", obj({{"path", j::Value("animation/test.animgraph.json")}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    ++w.s.gesture;
    JAGE_CHECK(w.s.run("anim.graph.add_state", obj({{"path", j::Value("animation/test.animgraph.json")}, {"name", j::Value("StateA")}})).ok);
    JAGE_CHECK(w.s.run("anim.graph.add_state", obj({{"path", j::Value("animation/test.animgraph.json")}, {"name", j::Value("StateB")}})).ok);
    w.s.gesture = 0;
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/animation/test.animgraph.json"), graph_text));
    JAGE_CHECK(graph_text.find("\"StateA\"") != std::string::npos);
    JAGE_CHECK(graph_text.find("\"StateB\"") != std::string::npos);
}

// Non-joined and new-file EditSteps flush before answering so follow-up open and asset scan find the file on disk.
JAGE_TEST(saves_beside, new_script_and_effect_chain_write_before_answering) {
    Window w;
    const ed::CommandResult made = w.run("script.new", obj({{"kind", j::Value("cs")}}));
    JAGE_CHECK(made.ok);
    const j::Value* path = made.value.find("path");
    JAGE_CHECK(path != nullptr && path->type() == j::Type::String && !path->as_string().empty());
    if (path != nullptr && path->type() == j::Type::String) {
        const ed::CommandResult opened = w.s.run("script.open", obj({{"file", j::Value(path->as_string())}, {"dry_run", yes()}}));
        if (!opened.ok) std::printf("    script.open: %s\n", opened.error.c_str());
        JAGE_CHECK(opened.ok);
    }
    const ed::CommandResult chain = w.run("audio.chain.save", obj({{"id", j::Value("hall")}, {"effects", j::Value(j::Array{})}}));
    JAGE_CHECK(chain.ok);
    const j::Value* asset = chain.value.find("asset");
    JAGE_CHECK(asset != nullptr && asset->type() == j::Type::String && !asset->as_string().empty());
    JAGE_CHECK(p::exists(p::join(w.root, "assets/audio/hall.effectchain.json")));
}

// audio.bus.remove parses pending edit-files bytes so a concurrent define in the same gesture is not lost.
JAGE_TEST(saves_beside, bus_remove_reads_pending_edit_files_and_keeps_concurrent_define) {
    Window w;
    JAGE_CHECK(w.run("audio.bus.define", obj({{"bus", j::Value("a")}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    ++w.s.gesture;
    JAGE_CHECK(w.s.run("audio.bus.define", obj({{"bus", j::Value("b")}})).ok);
    JAGE_CHECK(w.s.run("audio.bus.remove", obj({{"bus", j::Value("a")}})).ok);
    w.s.gesture = 0;
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    std::string mixer_text;
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/audio/main.mixer.json"), mixer_text));
    JAGE_CHECK(mixer_text.find("\"b\"") != std::string::npos);
    JAGE_CHECK(mixer_text.find("\"a\"") == std::string::npos);
}

// While an edit-files job writes, files_refusal names the running step and play.start waits for it instead of failing.
JAGE_TEST(saves_beside, play_start_waits_for_edit_files_and_refusal_names_step) {
    Window w;
    JAGE_CHECK(w.run("audio.bus.define", obj({{"bus", j::Value("a")}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    ++w.s.gesture;
    JAGE_CHECK(w.s.run("audio.bus.define", obj({{"bus", j::Value("b")}})).ok);
    JAGE_CHECK(!w.s.files_running().empty());
    const std::string refusal = w.s.files_refusal(": play when it is done");
    JAGE_CHECK(!refusal.starts_with(" still"));
    JAGE_CHECK(refusal.find(w.s.files_running()) == 0);
    const ed::CommandResult play = w.s.run("play.start", obj({}));
    w.s.gesture = 0;
    JAGE_CHECK(play.ok && play.later != nullptr);
    if (play.later != nullptr) {
        const ed::CommandResult done = w.ended(play);
        JAGE_CHECK(done.ok);
    }
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    if (w.s.playing()) JAGE_CHECK(w.run("play.stop").ok);
}

// Joined edits coalesce into the running edit-files job instead of queuing via in_turn, so an undo right after wins.
JAGE_TEST(saves_beside, joined_edit_undo_is_not_overwritten_by_later_turn) {
    Window w;
    JAGE_CHECK(w.run("audio.bus.define", obj({{"bus", j::Value("a")}, {"volume", j::Value(0.25)}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    ++w.s.gesture;
    const ed::CommandResult r1 = w.s.run("audio.bus.define", obj({{"bus", j::Value("a")}, {"volume", j::Value(0.5)}}));
    const ed::CommandResult r2 = w.s.run("audio.bus.define", obj({{"bus", j::Value("a")}, {"volume", j::Value(1.0)}}));
    const ed::CommandResult undone = w.s.run("edit.undo", obj({}));
    w.s.gesture = 0;
    JAGE_CHECK(r1.ok && r1.later == nullptr);
    JAGE_CHECK(r2.ok && r2.later == nullptr);
    JAGE_CHECK(undone.ok);
    if (undone.later != nullptr) JAGE_CHECK(w.ended(undone).ok);
    if (r2.later != nullptr) (void)w.ended(r2);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    for (int i = 0; i < 8; ++i) w.frame();
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    std::string mixer_text;
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/audio/main.mixer.json"), mixer_text) && j::parse(mixer_text, doc, pe));
    double vol = -1.0;
    if (const j::Value* buses = doc.find("buses"); buses != nullptr && buses->type() == j::Type::Array) {
        for (const j::Value& b : buses->as_array()) {
            const j::Value* id = b.find("id");
            const j::Value* v = b.find("volume");
            if (id != nullptr && id->as_string() == "a" && v != nullptr && v->is_number()) vol = v->as_double();
        }
    }
    JAGE_CHECK(std::abs(vol - 0.25) < 1e-6);
}

// Without an open scene, a joined edit-files step records its undo step instead of refusing itself and rerunning.
JAGE_TEST(saves_beside, joined_edit_without_open_scene_records_undo_step) {
    Window w;
    JAGE_CHECK(w.run("audio.bus.define", obj({{"bus", j::Value("a")}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(w.run("scene.close", obj({{"name", j::Value("main")}})).ok && w.s.active() == nullptr);

    ++w.s.gesture;
    const ed::CommandResult rem = w.s.run("audio.bus.remove", obj({{"bus", j::Value("a")}}));
    w.s.gesture = 0;
    JAGE_CHECK(rem.ok && rem.later == nullptr);
    if (rem.later != nullptr) JAGE_CHECK(w.ended(rem).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();

    std::string mixer_text;
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/audio/main.mixer.json"), mixer_text));
    JAGE_CHECK(mixer_text.find("\"a\"") == std::string::npos);
    JAGE_CHECK(w.run("edit.undo").ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/audio/main.mixer.json"), mixer_text));
    JAGE_CHECK(mixer_text.find("\"a\"") != std::string::npos);
}

// A clip that is solved into its own file does not land on an edit made meanwhile.
JAGE_TEST(saves_beside, an_edit_made_while_a_clip_is_solved_stays) {
    const std::string body = "animals/adventurer.glb", clip = "animals/Idle.clip.json";
    Window w([](const std::string& root) {
        std::vector<std::uint8_t> glb;
        JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb) && p::create_directories(p::join(root, "assets/animals")) && p::write_file(p::join(root, "assets/animals/adventurer.glb"), glb));
    });
    JAGE_CHECK(w.run("anim.clip.retarget", obj({{"clip", j::Value(body)}, {"name", j::Value("Idle")}, {"avatar", j::Value(body)}, {"path", j::Value(clip)}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    const ed::CommandResult solving = w.begin("anim.clip.solve", obj({{"path", j::Value(clip)}, {"avatar", j::Value(body)}}));
    JAGE_CHECK(solving.later != nullptr);
    JAGE_CHECK(w.run("anim.clip.add_event", obj({{"path", j::Value(clip)}, {"time", j::Value(0.25)}, {"name", j::Value("blink")}})).ok);
    const ed::CommandResult solved = w.ended(solving);
    std::string text;
    JAGE_CHECK(!solved.ok && p::read_text(p::join(w.root, "assets/" + clip), text) && text.find("blink") != std::string::npos);
    std::printf("    %s\n", solved.error.c_str());
    // asked again it stands on the edit
    JAGE_CHECK(w.run("anim.clip.solve", obj({{"path", j::Value(clip)}, {"avatar", j::Value(body)}})).ok);
    while (!w.s.files_running().empty() && w.deadline.open()) w.frame();
    JAGE_CHECK(p::read_text(p::join(w.root, "assets/" + clip), text) && text.find("blink") != std::string::npos);
}
