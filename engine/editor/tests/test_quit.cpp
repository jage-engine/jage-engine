// quit_gui (manual 14, "Shutdown"): the quit Apple event sent to an open editor. Windows open only in the GUI job.
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "send_quit.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
bool windows() {
    if (!jage::test::windows_allowed()) return false;
    if (p::init() && p::has_display()) return true;
    std::printf("    no display: the quit cases need one\n");
    return false;
}

bool add_entity(ed::Session& s, const char* name) {
    return s.run("entity.create", j::Value(j::Object{{"name", j::Value(name)}})).ok;
}

// The quit comes from another process, as the Dock's does.
struct QuitSender {
    p::Process process;
    bool sent = false;
    QuitSender() {
        const std::string pid = std::to_string(p::current_process_id());
        const std::string_view args[] = {"send-quit", pid};
        sent = process.start(p::ProgramClass::Engine, p::executable_path(), args);
    }
};

// Frames until the scripted answer of the quit question was taken; false when the editor ended or nothing asked within 5 s.
bool frames_until_asked(ed::EditorApp& app) {
    const jage::test::HangDeadline deadline(5);
    while (p::dialog_answers_pending() != 0) {
        if (!deadline.open() || !app.frame(0.016f)) return false;
        p::wait_events(0.01);
    }
    return true;
}

// Frames until the window's end, which waits for what is written beside them; false when it still stands after 5 s.
bool frames_until_closed(ed::EditorApp& app) {
    const jage::test::HangDeadline deadline(5);
    while (app.frame(0.016f)) {
        if (!deadline.open()) return false;
        p::wait_events(0.01);
    }
    return true;
}

// Every object file of the scene main, joined.
std::string read_scene(const std::string& root) {
    const std::string folder = p::join(root, "scenes/main/objects");
    std::vector<p::FileInfo> files;
    std::string out, text;
    (void)p::list_directory(folder, files);
    for (const p::FileInfo& f : files) if (p::read_text(p::join(folder, f.name), text)) out += text;
    return out;
}

void answer_next(p::MessageResult result) {
    p::DialogAnswer a;
    a.result = result;
    p::queue_dialog_answer(std::move(a));
}
}  // namespace

// Bug: the quit froze the editor inside its event poll and the process never ended
JAGE_TEST(quit_gui, a_quit_event_ends_an_open_editor_with_exit_code_0) {
    if (!windows()) return;
    const jage::test::TempDir dir("editor-quit", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "quit", error));
    const std::string beside = p::join(p::executable_directory(), "jage"), program = p::exists(beside) ? beside : std::string(JAGE_CLI_BINARY);
    const std::string attach = p::join(dir.path(), "attach.json"), clicked = std::to_string(p::wall_ns() / 1'000'000);
    const std::string_view args[] = {"editor", dir.path(), "--log-stdout", "--attach-file", attach, "--started-at", clicked};
    p::Process editor;
    std::string out;
    // the line the editor logs once a frame that drew the scene is presented
    JAGE_CHECK(editor.start(p::ProgramClass::Engine, program, args) && editor.read_until(out, " editor: start: scene ", 120000));
    p::sleep_ns(1'000'000'000);  // waiting for events
    JAGE_CHECK(jage_test_send_quit(editor.pid(), "") == 0);
    const std::int64_t sent = p::monotonic_ns();
    const jage::test::HangDeadline deadline(5);
    while (editor.running() && deadline.open()) (void)editor.read(out, 20);
    const int code = editor.wait(0);
    const std::size_t start = out.find("start: scene ");
    const std::string drawn = start == std::string::npos ? "no drawn scene" : out.substr(start, out.find('\n', start) - start);
    std::printf("    %s; the editor ended with %d after %lld ms\n", drawn.c_str(), code, static_cast<long long>((p::monotonic_ns() - sent) / 1'000'000));
    if (code == -1) editor.kill();
    JAGE_CHECK(code == 0);
}

// Bug: with an empty shader cache the first frame came after every shader of the renderer, and a quit before it was not heard
JAGE_TEST(quit_gui, the_window_paints_while_the_shaders_compile_and_a_quit_stops_them) {
    if (!windows()) return;
    const jage::test::TempDir dir("editor-quit-cold", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(p::join(dir.path(), "project"), "quit", error));
    const std::string beside = p::join(p::executable_directory(), "jage"), program = p::exists(beside) ? beside : std::string(JAGE_CLI_BINARY);
    const std::string project = p::join(dir.path(), "project"), attach = p::join(dir.path(), "attach.json"), cache = p::join(dir.path(), "shaders"), clicked = std::to_string(p::wall_ns() / 1'000'000);
    const std::string_view args[] = {"editor", project, "--log-stdout", "--attach-file", attach, "--started-at", clicked};
    const std::pair<std::string, std::string> env[] = {{"JAGE_SHADER_CACHE", cache}};
    const auto compiled = [&] { std::vector<p::FileInfo> files; return p::list_directory(cache, files) ? files.size() : 0; };
    p::Process editor;
    std::string out;
    JAGE_CHECK(editor.start(p::ProgramClass::Engine, program, args, {}, false, env) && editor.read_until(out, " editor: start: open ", 120000));
    const std::size_t at_first_frame = compiled();
    JAGE_CHECK(jage_test_send_quit(editor.pid(), "") == 0);
    const std::int64_t sent = p::monotonic_ns();
    const jage::test::HangDeadline deadline(60);
    while (editor.running() && deadline.open()) (void)editor.read(out, 20);
    const int code = editor.wait(0);
    const std::size_t start = out.find("start: open ");
    const std::string first = start == std::string::npos ? "no first frame" : out.substr(start, out.find('\n', start) - start);
    std::printf("    %s with %zu shaders; the editor ended with %d after %lld ms with %zu\n", first.c_str(), at_first_frame, code, static_cast<long long>((p::monotonic_ns() - sent) / 1'000'000), compiled());
    if (editor.running()) editor.kill();
    JAGE_CHECK(code == 0 && at_first_frame < 60 && compiled() < 90 && out.find("start: scene ") == std::string::npos);
}

JAGE_TEST(quit_gui, unsaved_changes_ask_first_and_cancel_keeps_the_editor_painting) {
    if (!windows()) return;
    const jage::test::TempDir dir("editor-quit-unsaved", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "quit", error));
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, false);
    JAGE_CHECK(app->init(error) && app->open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(add_entity(s, "Unsaved") && s.has_unsaved_changes() && app->frame(0.016f));

    p::clear_dialog_answers();
    answer_next(p::MessageResult::Cancel);
    const QuitSender first;
    JAGE_CHECK(first.sent && frames_until_asked(*app) && s.has_unsaved_changes());
    const std::uint64_t painted = app->repaints();
    bool open = true;
    for (int i = 0; i < 10 && open; ++i) {
        app->rebuild_all();
        open = app->frame(0.016f);
    }
    JAGE_CHECK(open && app->repaints() >= painted + 10);

    // the next quit asks again: Save writes the scene and ends the editor
    answer_next(p::MessageResult::Yes);
    const QuitSender second;
    JAGE_CHECK(second.sent && frames_until_closed(*app) && p::dialog_answers_pending() == 0 && !s.has_unsaved_changes());

    // Don't Save ends it with the change left out
    JAGE_CHECK(add_entity(s, "Dropped"));
    answer_next(p::MessageResult::No);
    app->request_quit();
    JAGE_CHECK(frames_until_closed(*app) && p::dialog_answers_pending() == 0);
    JAGE_CHECK(read_scene(dir.path()).find("Unsaved") != std::string::npos && read_scene(dir.path()).find("Dropped") == std::string::npos);
    app.reset();
    s.shutdown();
}
