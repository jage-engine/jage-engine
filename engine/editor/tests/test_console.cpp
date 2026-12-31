// console (manual 14, "Console"): search, filters, collapse, the detail with its stack, the way to the source, clear on Play, copy.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "editor_bench.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/console.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
using jage::core::Severity;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }

// The editor's logs folder and a session whose console takes core::emit.
struct EditorLog {
    jage::test::TempDir dir{"editor-log"};
    std::string logs = dir.child("logs"), log = p::join(logs, "editor.log"), prev = p::join(logs, "editor-prev.log");
    ed::Session s;
    EditorLog() { JAGE_CHECK(p::create_directories(logs)); s.install_console_sink(); }
    [[nodiscard]] bool warned(std::string_view words) const {
        return std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.severity == Severity::Warning && e.message.find(words) != std::string::npos; });
    }
};
std::string text_at(const std::string& path) { std::string t; return p::read_text(path, t) ? t : std::string("<none>"); }
constexpr std::string_view kLastSession = "2026-12-20T09:15:02.481Z info editor: opened project Harbour\n";
bool linked(const std::string& target, const std::string& link) {
    const bool made = p::create_symlink(target, link);
#ifndef _WIN32
    JAGE_CHECK(made);
#endif
    if (!made) std::printf("    no symbolic link at %s (Windows without developer mode): not checked\n", link.c_str());
    return made;
}

}  // namespace

JAGE_TEST(console, frames_of_net_stacks_and_compiler_lines_name_file_and_line) {
    const std::vector<ed::StackFrame> net = ed::stack_frames("an update threw: System.InvalidOperationException: no key\n   at Game.Door.Open(Int32 key) in /game/source/Door.cs:line 12\r\n   at Game.Hero.OnUpdate(SystemContext& ctx) in C:\\game\\source\\Hero in hall.cs:line 7\n   at Jage.Scheduler.Run()");
    JAGE_CHECK(net.size() == 3);
    if (net.size() != 3) return;
    JAGE_CHECK(net[0].file == "/game/source/Door.cs" && net[0].line == 12 && net[0].text.starts_with("at Game.Door.Open"));
    JAGE_CHECK(net[1].file == "C:\\game\\source\\Hero in hall.cs" && net[1].line == 7 && net[2].file.empty());
    for (const auto& [line, file, number] : {std::tuple<const char*, const char*, int>{"/game/source/A.cs(3,14): error CS1525: Invalid expression", "/game/source/A.cs", 3},
                                             {"C:\\game\\source\\A.cs(3,14): error CS1525: Invalid expression", "C:\\game\\source\\A.cs", 3},
                                             {"compile failed: /game/source/B.cpp:21:5: error: expected ';'", "/game/source/B.cpp", 21},
                                             {"shaders/Water.slang(8): error 30015: undefined identifier", "shaders/Water.slang", 8}}) {
        const std::vector<ed::StackFrame> f = ed::stack_frames(line);
        JAGE_CHECK(f.size() == 1 && f[0].file == file && f[0].line == number);
    }
    JAGE_CHECK(ed::stack_frames("opened project demo: 12 scenes at 10:21, ratio 3:4 (5)").empty());
}

JAGE_TEST(console, search_and_filters_narrow_the_rows_together_and_count_what_they_would_show) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    b.s.log(Severity::Info, "assets", "imported Harbour.glb");
    b.s.log(Severity::Warning, "assets", "Harbour.glb has no normals");
    b.s.log(Severity::Error, "script", "Harbour.cs(4,2): error CS0103: no such name");
    b.s.log(Severity::Info, "editor", "opened project");
    b.frames();
    JAGE_CHECK(b.rows() == 4 && b.text("console-info") == "2 info" && b.text("console-warning") == "1 warning" && b.text("console-error") == "1 error");
    JAGE_CHECK(b.s.run("console.view", obj({{"search", j::Value("HARBOUR")}})).ok);
    b.frames();
    JAGE_CHECK(b.rows() == 3 && b.text("console-info") == "1 info");
    const ed::CommandResult narrowed = b.s.run("console.view", obj({{"subsystem", j::Value("assets")}}));
    JAGE_CHECK(narrowed.ok && narrowed.value.find("rows")->as_int() == 2 && narrowed.value.find("subsystems")->find("script")->as_int() == 1);
    b.frames();
    b.click("console-warning");
    JAGE_CHECK(b.rows() == 1 && !b.s.console_view.warning && b.text("console-warning") == "1 warning");
    const ed::CommandResult shown = b.s.run("console.list", obj({{"shown", j::Value(true)}}));
    JAGE_CHECK(shown.ok && shown.value.as_array().size() == 1 && b.s.run("console.list").value.as_array().size() == 4);
    // a chosen entry the filters hide comes into view
    JAGE_CHECK(b.s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(b.s.console().back().sequence))}})).ok && b.s.console_view.search.empty() && b.s.console_view.subsystem.empty());
    b.frames();
    JAGE_CHECK(b.text("console-detail-text") == "opened project");
}

JAGE_TEST(console, collapse_is_a_switch) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    for (int i = 0; i < 3; ++i) { b.s.log(Severity::Warning, "game", "tick"); b.s.log(Severity::Info, "game", "tock"); }
    b.s.log(Severity::Info, "game", "tock");
    b.frames();
    JAGE_CHECK(b.rows() == 2 && b.text("console-warning") == "3 warnings" && b.text("console-error") == "0 errors" && b.text("console-info") == "3 info");
    b.click("console-collapse");
    JAGE_CHECK(!b.s.console_view.collapse && b.rows() == 7);
    b.click("console-collapse");
    JAGE_CHECK(b.rows() == 2);
}

// The detail: the whole message, its stack as rows, and a click on one opens that file at that line.
JAGE_TEST(console, the_detail_shows_message_and_stack_and_copy_takes_all_of_it) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    const std::string source = p::join(b.dir.path(), "source/Door.cs");
    JAGE_CHECK(p::create_directories(p::join(b.dir.path(), "source")) && p::write_text(source, "class Door {}\n"));
    const std::string message = "an update threw: System.InvalidOperationException: no key\n   at Game.Door.Open() in " + source + ":line 1\n   at Jage.Scheduler.Run()";
    b.s.log(Severity::Error, "managed", message);
    b.frames();
    const std::uint64_t sequence = b.s.console().back().sequence;
    b.click("console-entry-" + std::to_string(sequence));
    JAGE_CHECK(b.text("console-detail-text") == "an update threw: System.InvalidOperationException: no key" && b.text("console-frame-0").starts_with("at Game.Door.Open") && b.text("console-frame-1") == "at Jage.Scheduler.Run()");
    const ed::CommandResult open = b.s.run("console.open", obj({{"frame", j::Value(0)}, {"dry_run", j::Value(true)}}));
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok && j::write(open.value).find("Door.cs") != std::string::npos);
    JAGE_CHECK(!b.s.run("console.open", obj({{"frame", j::Value(1)}})).ok);
    const ed::CommandResult copied = b.s.run("console.copy");
    JAGE_CHECK(copied.ok && copied.value.find("text")->as_string().ends_with(" error managed: " + message));
    b.s.log(Severity::Info, "game", "another");
    const std::string all = b.s.run("console.copy", obj({{"all", j::Value(true)}})).value.find("text")->as_string();
    JAGE_CHECK(all.find("info game: another\n") != std::string::npos && all.find("Scheduler.Run()\n") != std::string::npos);
    b.frames();
    b.click("console-detail-close");
    JAGE_CHECK(b.find("console-detail") == nullptr && b.s.console_view.selected == 0);
    // one left edge for the message and its stack; a filter that hides the chosen row closes its detail
    JAGE_CHECK(b.s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(sequence))}})).ok);
    b.frames();
    JAGE_CHECK(b.find("console-detail-text") != nullptr && b.find("console-frame-0") != nullptr);
    if (b.find("console-detail-text") == nullptr || b.find("console-frame-0") == nullptr) return;
    JAGE_CHECK(std::fabs(b.find("console-detail-text")->box().world.x - b.find("console-frame-0")->box().world.x) < 0.01f);
    b.click("console-error");
    JAGE_CHECK(b.find("console-detail") == nullptr && b.s.console_view.selected == 0);
}

// The list follows the newest entry while it stands at its end, and stays where a person scrolled it
JAGE_TEST(console, new_entries_do_not_move_a_list_somebody_scrolled) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    for (int i = 0; i < 200; ++i) b.s.log(Severity::Info, "game", "line " + std::to_string(i));
    b.frames();
    const auto offset = [&] { const jage::ui::Element* e = b.find("console-rows"); return e != nullptr ? b.doc().list_scroll_offset(*e) : -1.0f; };
    const float end = offset();
    b.s.log(Severity::Info, "game", "one more");
    b.frames();
    JAGE_CHECK(end > 1000 && offset() > end);
    jage::ui::Element* rows = b.doc().root().find("console-rows");
    JAGE_CHECK(rows != nullptr && b.doc().set_list_scroll_offset(*rows, 440));
    b.frames();
    for (int i = 0; i < 5; ++i) { b.s.log(Severity::Info, "game", "streamed " + std::to_string(i)); b.frames(1); }
    b.frames();
    JAGE_CHECK(std::fabs(offset() - 440) < 1);
    // a chosen entry stands whole above the detail that opened with it, also one with a stack
    b.s.log(Severity::Error, "managed", "threw: the crane has no load\n   at Harbour.Crane.Lift(Int32 load) in /_/Harbour/Crane.cs:line 41\n   at Harbour.Cranes.OnUpdate(SystemContext& ctx) in /_/Harbour/Harbour.cs:line 118\n   at Jage.Dispatch.Main()");
    const std::uint64_t stacked = b.s.console().back().sequence;
    b.s.log(Severity::Info, "game", "after it");
    for (const std::uint64_t sequence : {b.s.console()[150].sequence, stacked}) {
        JAGE_CHECK(b.s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(sequence))}})).ok);
        b.frames(6);
        const jage::ui::Element* row = b.find("console-entry-" + std::to_string(sequence)), *view = b.find("console-list"), *head = b.find("console-detail-head");
        JAGE_CHECK(head != nullptr && view != nullptr && view->box().world.y + view->box().world.height <= head->box().world.y + 0.5f);
        JAGE_CHECK(row != nullptr && view != nullptr && row->box().world.y >= view->box().world.y - 0.5f && row->box().world.y + row->box().world.height <= view->box().world.y + view->box().world.height + 0.5f);
    }
}

JAGE_TEST(console, clear_on_play_starts_each_play_empty_and_is_kept_with_the_project) {
    const jage::test::TempDir dir("console-play", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "console", error));
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
        const auto holds = [&](std::string_view text) { return std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.message == text; }); };
        s.log(Severity::Info, "test", "before");
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok && holds("before") && s.run("play.stop").ok);
        JAGE_CHECK(s.run("console.view", obj({{"clear_on_play", j::Value(true)}, {"collapse", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok && !holds("before") && s.run("play.stop").ok && s.save_preferences(error));
    }
    ed::Session again;
    again.autosave_enabled = false;
    JAGE_CHECK(again.open_project(dir.path(), error) && again.console_view.clear_on_play && !again.console_view.collapse && again.console_view.info);
}

// A C# exception in Play: its stack stands in the detail with the line that threw.
JAGE_TEST(console, an_exception_of_the_game_names_the_line_that_threw) {
    const jage::test::TempDir dir("console-exception", false);
    const std::string& root = dir.path();
    std::string error;
    jage::scripting::Toolchain toolchain;
    if (!jage::test::require_csharp(toolchain)) return;
    JAGE_CHECK(jage::scene::Project::create(root, "Boom", error) && p::create_directories(p::join(root, "source")));
    JAGE_CHECK(p::write_text(p::join(root, "source/Boom.cs"), "[assembly: Jage.Game(typeof(Boom.Game))]\nnamespace Boom;\npublic sealed class Game : Jage.IGame {\n    public void Setup(Jage.GameSetup game) => game.Add(new Fuse());\n}\n"
                                                              "public sealed class Fuse : Jage.ISystem {\n    public void Declare(Jage.SystemBuilder b) => b.Name(\"Boom.fuse\").Doc(\"throws\");\n    public void OnUpdate(ref Jage.SystemContext ctx) {\n"
                                                              "        throw new System.InvalidOperationException(\"the fuse\");\n    }\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const ed::CommandResult played = s.run("play.start");
    if (!played.ok) std::printf("    %s\n", played.error.c_str());
    JAGE_CHECK(played.ok);
    const auto thrown = [&] { return std::ranges::find_if(s.console(), [](const ed::ConsoleEntry& e) { return e.severity >= Severity::Error && e.message.find("the fuse") != std::string::npos; }); };
    for (int i = 0; i < 20 && thrown() == s.console().end(); ++i) s.tick(0.05f);
    const auto e = thrown();
    JAGE_CHECK(e != s.console().end());
    if (e != s.console().end()) {
        std::printf("    %s\n    %s:%d\n", e->message.substr(0, 400).c_str(), e->file.c_str(), e->line);
        JAGE_CHECK(e->file == p::join(root, "source/Boom.cs") && e->line == 9);
        const ed::CommandResult chosen = s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(e->sequence))}}));
        JAGE_CHECK(chosen.ok && chosen.value.find("frames")->as_array().size() >= 2);
        const ed::CommandResult open = s.run("console.open", obj({{"frame", j::Value(0)}, {"dry_run", j::Value(true)}}));
        if (!open.ok) std::printf("    %s\n", open.error.c_str());
        JAGE_CHECK(open.ok && j::write(open.value).find("Boom.cs") != std::string::npos && !s.run("console.open", obj({{"frame", j::Value(1)}, {"dry_run", j::Value(true)}})).ok);
    }
    s.stop();
    s.shutdown();
}

// 5000 entries: a search and the frame that shows it stay inside a 60 Hz frame
JAGE_TEST(console, a_full_console_is_searched_within_a_frame) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    for (int i = 0; i < 4999; ++i) b.s.log(i % 7 == 0 ? Severity::Warning : Severity::Info, i % 2 == 0 ? "assets" : "game", "entry " + std::to_string(i) + " of a long session with a path assets/models/harbour/crane_" + std::to_string(i) + ".glb");
    b.frames();
    JAGE_CHECK(b.rows() == 4999);
    int n = 0;
    jage::test::timing_bound("editor.console search in 5000 entries", jage::test::Bound::AtMost, 16.6, "ms", [&] {
        double best = 1e9;
        for (int i = 0; i < 5; ++i) {
            const std::int64_t start = p::monotonic_ns();
            (void)b.s.run("console.view", obj({{"search", j::Value("crane_" + std::to_string(10 + n++ % 80))}}));
            JAGE_CHECK(b.app->frame(0.016f));
            best = std::min(best, static_cast<double>(p::monotonic_ns() - start) / 1e6);
        }
        return best;
    });
    JAGE_CHECK(b.rows() > 0 && b.rows() < 200);
}

JAGE_TEST(console, the_editor_log_starts_new_where_none_was_and_the_one_before_stays) {
    EditorLog l;
    JAGE_CHECK(p::write_text(l.prev, "older\n"));
    JAGE_CHECK(l.s.open_editor_log(l.logs) && l.s.console_log_file() == l.log && p::is_regular_file(l.log));
    JAGE_CHECK(text_at(l.prev) == "older\n" && !l.warned(""));
}

JAGE_TEST(console, the_last_editor_log_moves_over_the_one_before_even_cut_off) {
    for (const std::string_view last : {kLastSession, kLastSession.substr(0, 9), std::string_view(), std::string_view(R"({"format":"jage-console-log","version":1})")}) {
        EditorLog l;
        JAGE_CHECK(p::write_text(l.log, last) && p::write_text(l.prev, "older\n"));
        JAGE_CHECK(l.s.open_editor_log(l.logs) && l.s.console_log_file() == l.log && text_at(l.log).starts_with(R"({"format":"jage-console-log","version":1})"));
        JAGE_CHECK(text_at(l.prev) == last && !l.warned(""));
    }
}

JAGE_TEST(console, what_is_no_editor_log_at_editor_log_stays_and_no_log_is_written) {
    for (const bool folder : {false, true}) {
        EditorLog l;
        JAGE_CHECK(p::write_text(l.prev, "older\n"));
        JAGE_CHECK(folder ? p::create_directories(p::join(l.log, "kept")) : p::write_text(l.log, "my notes\n"));
        JAGE_CHECK(!l.s.open_editor_log(l.logs) && l.s.console_log_file().empty());
        JAGE_CHECK(text_at(l.prev) == "older\n" && (folder ? p::is_directory(p::join(l.log, "kept")) : text_at(l.log) == "my notes\n"));
        JAGE_CHECK(l.warned(l.log + (folder ? " is no file" : " is no console log of the editor")) && l.warned("no console log is written"));
    }
}

JAGE_TEST(console, a_link_at_the_editor_log_is_removed_never_moved_or_followed) {
    EditorLog l;
    const std::string outside = l.dir.child("outside.txt");
    JAGE_CHECK(p::write_text(outside, "not the editor's\n") && p::write_text(l.prev, "older\n"));
    if (!linked(outside, l.log)) return;
    JAGE_CHECK(l.s.open_editor_log(l.logs) && p::is_regular_file(l.log) && l.s.console_log_file() == l.log);
    JAGE_CHECK(text_at(outside) == "not the editor's\n" && !p::is_link(l.prev) && text_at(l.prev) == "older\n");
    JAGE_CHECK(l.warned("removed the link at " + l.log) && text_at(l.log).find("removed the link at") != std::string::npos);
}

JAGE_TEST(console, a_dangling_link_at_the_editor_log_is_removed_and_the_log_starts_new) {
    EditorLog l;
    const std::string gone = l.dir.child("gone.log");
    if (!linked(gone, l.log)) return;
    JAGE_CHECK(l.s.open_editor_log(l.logs) && p::is_regular_file(l.log) && !p::exists(gone) && !p::is_link(gone));
    JAGE_CHECK(l.warned("removed the link at " + l.log) && l.warned("gone.log"));
}

JAGE_TEST(console, a_read_only_log_folder_keeps_the_last_log_as_it_is) {
    EditorLog l;
    JAGE_CHECK(p::write_text(l.log, kLastSession) && p::write_text(l.prev, "older\n") && p::set_file_mode(l.logs, 0555));
    const std::string probe = p::join(l.logs, "probe");
    if (p::create_exclusive(probe, {}, nullptr, false)) {
        std::printf("    this user writes into a read-only folder (root, or Windows): not checked\n");
        JAGE_CHECK(p::remove_file(probe) && p::set_file_mode(l.logs, 0755));
        return;
    }
    JAGE_CHECK(!l.s.open_editor_log(l.logs) && l.s.console_log_file().empty());
    JAGE_CHECK(text_at(l.log) == kLastSession && text_at(l.prev) == "older\n" && l.warned("cannot move to " + l.prev));
    JAGE_CHECK(p::set_file_mode(l.logs, 0755));
}

JAGE_TEST(console, a_refused_move_of_the_last_log_keeps_it_as_it_is_and_writes_none) {
    EditorLog l;
    JAGE_CHECK(p::write_text(l.log, kLastSession) && p::create_directories(l.prev) && p::write_text(p::join(l.prev, "kept.txt"), "older\n"));
    JAGE_CHECK(!l.s.open_editor_log(l.logs) && l.s.console_log_file().empty());
    JAGE_CHECK(text_at(l.log) == kLastSession && text_at(p::join(l.prev, "kept.txt")) == "older\n" && l.warned("cannot move to " + l.prev));
}
