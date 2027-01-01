// Questions for files: the frames go on while the desktop asks, and the editor's own list where the desktop has no chooser (manual 14, "Choosing files").
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
using State = p::FileDialogState;
using Paths = std::vector<std::string>;

// A desktop whose chooser is the test's.
struct StandIn {
    static inline State state = State::Unavailable;
    static inline Paths answer;
    static inline std::string title;
    static inline int begun = 0, ended = 0;
    p::backend::FileDialogHooks before = p::backend::file_dialog_hooks();
    explicit StandIn(State at_first) {
        state = at_first;
        answer.clear();
        begun = ended = 0;
        p::backend::set_file_dialog_hooks({[](p::FileDialogKind, const p::FileDialogDesc& desc, Paths&) { ++begun; title = std::string(desc.title); return state; },
                                           [](Paths& out) { if (state == State::Answered) out = answer; return state; }, []() noexcept { ++ended; }});
        p::set_native_dialogs(true);
    }
    ~StandIn() {
        p::backend::set_file_dialog_hooks(before);
        p::set_native_dialogs(jage::test::windows_allowed());
    }
    StandIn(const StandIn&) = delete;
    StandIn& operator=(const StandIn&) = delete;
};

// An editor at its start view that treats its frames as a window's.
struct Shown {
    bool batch = p::batch_mode(), ok = false;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    Shown() {
        p::set_batch_mode(false);
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        app = std::make_unique<ed::EditorApp>(s, true);
        std::string error;
        ok = app->init(error);
        app->set_size(960, 640);
        ok = ok && app->frame(0.016f);
        s.open_world_in_background = true;
        JAGE_CHECK(ok && s.in_window());
    }
    ~Shown() { quit(); p::set_batch_mode(batch); }
    Shown(const Shown&) = delete;
    Shown& operator=(const Shown&) = delete;
    void quit() {
        if (app == nullptr) return;
        s.shutdown();
        app.reset();
    }
    [[nodiscard]] jage::ui::Element* find(std::string_view name) const { return app->main_window().doc->root().find(name); }
    bool until(const std::function<bool()>& done) {
        const std::int64_t start = p::monotonic_ns();
        while (!done() && p::monotonic_ns() - start < 30'000'000'000LL) {
            JAGE_CHECK(app->frame(0.016f));
            p::sleep_ns(1'000'000);
        }
        return done();
    }
    void frames(int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app->frame(0.016f)); }
    void click(std::string_view name) {
        jage::ui::Element* e = find(name);
        JAGE_CHECK(e != nullptr && e->on_click);
        if (e != nullptr && e->on_click) e->on_click(*e);
        frames(2);
    }
    void type(std::string_view name, std::string_view text) {
        jage::ui::Element* e = find(name);
        JAGE_CHECK(e != nullptr && e->on_text_changed);
        if (e == nullptr || !e->on_text_changed) return;
        e->set_text(text);
        e->on_text_changed(*e);
    }
    void press(p::Key which) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = which;
        app->handle_event(app->main_window(), e);
        frames(2);
    }
    // A press on the row, with the key held that adds to a choice.
    void row(std::string_view name, bool adds = false) {
        const jage::ui::Element* pressed = find(name);
        JAGE_CHECK(pressed != nullptr);
        if (pressed == nullptr) return;
        const jage::ui::Rect at = pressed->box().world;
        p::Event e;
        e.x = at.x + at.width / 2;
        e.y = at.y + at.height / 2;
#if defined(__APPLE__)
        e.mods.super = adds;
#else
        e.mods.control = adds;
#endif
        for (const p::EventType t : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) {
            e.type = t;
            app->handle_event(app->main_window(), e);
        }
        frames(2);
    }
    [[nodiscard]] std::string text(std::string_view name) const { const jage::ui::Element* e = find(name); return e != nullptr ? std::string(e->text()) : std::string("-"); }
    [[nodiscard]] bool listing() const { return find("panel-files") != nullptr; }
    // The names in the list from the top, once `folder` is shown.
    std::string names(const std::string& folder) {
        JAGE_CHECK(until([&] { return text("files-path") == folder && find("files-empty") != nullptr && text("files-empty") != "Reading the folder..."; }));
        frames(2);
        std::string out;
        if (const jage::ui::Element* rows = find("files-rows"); rows != nullptr)
            for (std::size_t i = 0; i < rows->item_count(); ++i)
                rows->visit([&](const jage::ui::Element& e) { if (e.row_index() == i && e.name().starts_with("files-entry-")) out += (out.empty() ? "" : ", ") + std::string(e.name().substr(12)); });
        return out;
    }
    // Asks in the own list and notes the answer.
    Paths got;
    int answers = 0;
    void ask(p::FileDialogKind kind, const p::FileDialogDesc& desc) {
        got.clear();
        answers = 0;
        ed::ask_files(s, kind, desc, [this](ed::Session&, const Paths& paths) { got = paths; ++answers; });
        JAGE_CHECK(until([this] { return listing(); }));
    }
};
}  // namespace

JAGE_TEST(file_questions, the_frames_go_on_while_the_desktop_asks) {
    const jage::test::TempDir dir("asked");
    Shown w;
    if (!w.ok) return;
    const StandIn desktop(State::Open);
    const std::string before = w.text("start-folder");
    w.click("start-choose");
    JAGE_CHECK(StandIn::begun == 1 && StandIn::title == "The folder new projects are made in" && ed::files_asked(w.s) && !w.listing());
    JAGE_CHECK(w.app->idle_wait() <= 0.05);  // the answer is no event
    w.click("start-open");
    w.frames(5);
    JAGE_CHECK(StandIn::begun == 1 && w.text("start-folder") == before);  // one question at a time
    StandIn::answer = {dir.path()};
    StandIn::state = State::Answered;
    w.frames(2);
    JAGE_CHECK(!ed::files_asked(w.s) && w.text("start-folder") == dir.path());
    // a cancel changes nothing
    StandIn::state = State::Open;
    w.click("start-choose");
    StandIn::state = State::Cancelled;
    w.frames(2);
    JAGE_CHECK(StandIn::begun == 2 && !ed::files_asked(w.s) && w.text("start-folder") == dir.path() && StandIn::ended == 0);
    // a chooser that did not run leaves the question to the editor's own list
    StandIn::state = State::Open;
    w.click("start-choose");
    StandIn::state = State::Unavailable;
    JAGE_CHECK(w.until([&] { return w.listing(); }));
    w.press(p::Key::Escape);
    JAGE_CHECK(!w.listing() && !ed::files_asked(w.s));
    // another project, and the end of the editor, close the chooser
    std::string error;
    JAGE_CHECK(ed::new_project(dir.child("Orbit"), "Orbit", "empty", error));
    StandIn::state = State::Open;
    w.click("start-choose");
    JAGE_CHECK(w.s.run("project.open", jage::core::json::Value(jage::core::json::Object{{"folder", jage::core::json::Value(dir.child("Orbit"))}})).ok && w.until([&] { return w.s.has_project() && !ed::files_asked(w.s); }) && StandIn::ended == 1);
    int late = 0;
    ed::ask_files(w.s, p::FileDialogKind::Open, {}, [&](ed::Session&, const Paths&) { ++late; });
    JAGE_CHECK(ed::files_asked(w.s));
    w.quit();
    JAGE_CHECK(StandIn::ended == 2 && late == 0);
}

JAGE_TEST(file_questions, the_editors_own_list_opens_saves_and_picks) {
    const jage::test::TempDir dir("own-list");
    const std::string& root = dir.path();
    for (const char* folder : {"b folder", "Archive", "b folder/Inner", ".cache"}) JAGE_CHECK(p::create_directories(dir.child(folder)));
    for (const char* file : {"a10.glb", "a2.GLB", "Grün \"x\".glb", "notes.txt", ".hidden.glb", "b folder/deep.glb"}) JAGE_CHECK(p::write_text(dir.child(file), "x"));
    std::string error;
    JAGE_CHECK(ed::new_project(dir.child("Archive/Orbit"), "Orbit", "empty", error));
    Shown w;
    if (!w.ok) return;
    const StandIn desktop(State::Unavailable);
    const p::FileFilter models[] = {{"3D models (glTF)", "glb,gltf"}};
    p::FileDialogDesc ask;
    ask.title = "Import Model";
    ask.directory = root;
    ask.filters = models;

    // folders first, numbers by value, no hidden entry, only what the question takes
    w.ask(p::FileDialogKind::Open, ask);
    JAGE_CHECK(w.names(root) == "Archive, b folder, a2.GLB, a10.glb, Grün \"x\".glb" && w.text("files-title") == "Import Model" && w.text("files-kinds") == "3D models (glTF)" && w.find("files-new") == nullptr);
    w.press(p::Key::Enter);
    JAGE_CHECK(w.listing() && w.text("files-message") == "Choose a file");
    w.press(p::Key::Down);
    w.press(p::Key::Down);
    w.press(p::Key::Enter);
    JAGE_CHECK(w.names(dir.child("b folder")) == "Inner, deep.glb" && w.answers == 0);
    w.click("files-up");
    (void)w.names(root);
    w.press(p::Key::Up);
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths{dir.child("Grün \"x\".glb")} && !w.listing());
    // a typed path: one that is not there, a folder, a file
    w.ask(p::FileDialogKind::Open, ask);
    (void)w.names(root);
    w.type("files-path", dir.child("nowhere"));
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.text("files-message") == "There is no " + dir.child("nowhere"); }) && w.listing());
    w.type("files-path", "b folder");
    w.press(p::Key::Enter);
    JAGE_CHECK(w.names(dir.child("b folder")) == "Inner, deep.glb" && w.text("files-message").empty());
    w.type("files-path", dir.child("notes.txt"));
    w.click("files-ok");
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths{dir.child("notes.txt")});
    // several files where the question takes them, in the list's order
    ask.multiple = true;
    w.ask(p::FileDialogKind::Open, ask);
    (void)w.names(root);
    w.row("files-entry-a10.glb", true);
    w.row("files-entry-a2.GLB", true);
    w.row("files-entry-Archive", true);
    w.click("files-ok");
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths({dir.child("a2.GLB"), dir.child("a10.glb")}));
    // a second click on a row opens it
    w.ask(p::FileDialogKind::Open, ask);
    (void)w.names(root);
    w.row("files-entry-Archive");
    w.row("files-entry-Archive");
    JAGE_CHECK(w.names(dir.child("Archive")) == "Orbit" && w.answers == 0);
    w.press(p::Key::Escape);
    JAGE_CHECK(!w.listing() && !ed::files_asked(w.s) && w.answers == 0);

    // save: the ending, a file that is there, a new folder
    p::FileDialogDesc save;
    save.title = "Export";
    save.directory = root;
    save.default_name = "a10";
    save.filters = models;
    w.ask(p::FileDialogKind::Save, save);
    (void)w.names(root);
    JAGE_CHECK(w.text("files-name") == "a10" && w.text("files-ok") == "Save");
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.text("files-ok") == "Replace"; }) && w.text("files-message") == "a10.glb is there already. Replace it?" && w.answers == 0);
    w.press(p::Key::Escape);
    JAGE_CHECK(w.listing() && w.text("files-ok") == "Save");
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.text("files-ok") == "Replace"; }));
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths{dir.child("a10.glb")});
    w.ask(p::FileDialogKind::Save, save);
    (void)w.names(root);
    w.click("files-new");
    w.type("files-new-name", "Archive");
    w.click("files-make");
    JAGE_CHECK(w.until([&] { return w.text("files-message") == "Archive is there already"; }));
    w.type("files-new-name", "Neu \xc3\xbc");
    w.press(p::Key::Enter);
    JAGE_CHECK(w.names(dir.child("Neu ü")).empty() && p::is_directory(dir.child("Neu ü")) && w.text("files-empty") == "Nothing here to choose");
    w.type("files-name", "Szene.gltf");
    w.press(p::Key::Enter);
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths{dir.child("Neu ü/Szene.gltf")} && !p::exists(dir.child("Neu ü/Szene.gltf")));

    // a folder: the one shown, or the one the list is at; the start view's button opens a project with it
    p::FileDialogDesc folder;
    folder.title = "Folder";
    folder.directory = root;
    w.ask(p::FileDialogKind::Folder, folder);
    JAGE_CHECK(w.names(root) == "Archive, b folder, Neu ü" && w.text("files-ok") == "Choose");
    w.click("files-ok");
    JAGE_CHECK(w.until([&] { return w.answers == 1; }) && w.got == Paths{root});
    w.type("start-folder", dir.child("Archive"));
    w.click("start-open");
    JAGE_CHECK(w.names(dir.child("Archive")) == "Orbit");
    if (jage::test::has_native_backend()) {
        w.press(p::Key::Up);
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(w.app->screenshot(pixels, error));
        jage::assets::Image image;
        image.width = w.app->main_window().width;
        image.height = w.app->main_window().height;
        image.pixels = std::move(pixels);
        JAGE_CHECK(p::write_file(dir.child("own-list.png"), jage::assets::encode_png(image)));
        w.press(p::Key::Down);
    } else {
        w.press(p::Key::Down);
    }
    w.click("files-ok");
    JAGE_CHECK(w.until([&] { return w.s.has_project(); }) && w.s.project()->name() == "Orbit" && !w.listing());
}

// The focus a box gives back is no return from another program: Cancel brought the question back at once, without an end.
JAGE_TEST(file_questions, cancel_puts_the_question_off_until_a_person_comes_back) {
    namespace j = jage::core::json;
    const jage::test::TempDir dir("put-off");
    std::string error;
    JAGE_CHECK(ed::new_project(dir.child("Orbit"), "Orbit", "empty", error));
    Shown w;
    if (!w.ok) return;
    JAGE_CHECK(w.s.run("project.open", j::Value(j::Object{{"folder", j::Value(dir.child("Orbit"))}})).ok && w.until([&] { return w.s.has_project() && w.s.active() != nullptr && w.s.files_running().empty(); }));
    if (w.s.active() == nullptr) return;
    int asked = 0;
    w.s.ask_reload = [&](const std::string& names, bool) {  // as a window's editor asks: with a box
        ++asked;
        p::queue_dialog_answer({true, {}, p::MessageResult::Cancel});
        return p::message_box({"Files changed on disk", names, p::MessageKind::Question, p::MessageButtons::YesNoCancel}) == p::MessageResult::Cancel ? ed::ReloadAnswer::Later : ed::ReloadAnswer::Reload;
    };
    const auto focus = [&] {
        p::Event e;
        for (const p::EventType t : {p::EventType::WindowBlur, p::EventType::WindowFocus}) { e.type = t; w.app->handle_event(w.app->main_window(), e); }
        w.frames(40);
    };
    const auto elsewhere = [&](const char* name) {
        jage::scene::Document written;
        std::vector<jage::scene::Issue> issues;
        const std::string scene = dir.child("Orbit/scenes/main");
        JAGE_CHECK(written.load(scene, issues));
        (void)written.create(name, {});
        JAGE_CHECK(written.save(scene, issues));
    };
    elsewhere("First");
    focus();
    JAGE_CHECK(w.until([&] { return asked == 1; }));
    focus();  // the one the box gave back
    JAGE_CHECK(asked == 1);
    elsewhere("Second");
    focus();  // a newer version is a new question
    JAGE_CHECK(w.until([&] { return asked == 2; }));
    focus();
    JAGE_CHECK(asked == 2);
    p::sleep_ns(1'100'000'000);
    focus();  // back from another program
    JAGE_CHECK(w.until([&] { return asked == 3; }));
}

JAGE_TEST(file_questions, nothing_is_asked_where_nobody_looks) {
    const StandIn desktop(State::Unavailable);
    Shown w;
    if (!w.ok) return;
    int answers = 0;
    const auto ask = [&] { ed::ask_files(w.s, p::FileDialogKind::Open, {}, [&](ed::Session&, const Paths&) { ++answers; }); w.frames(3); };
    p::set_batch_mode(true);
    ask();
    JAGE_CHECK(StandIn::begun == 0 && !ed::files_asked(w.s) && !w.listing());
    p::set_batch_mode(false);
    w.s.open_world_in_background = false;  // a client's editor without a window
    ask();
    JAGE_CHECK(StandIn::begun == 1 && !ed::files_asked(w.s) && !w.listing() && answers == 0);
    // an answer the test queued comes at once
    p::queue_dialog_answer({true, {"/a"}});
    ask();
    JAGE_CHECK(answers == 1 && StandIn::begun == 1);
}
