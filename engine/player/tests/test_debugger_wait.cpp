// A run with --wait-for-debugger stands before the game's first line while its window's thread goes on; a debugger or a closed window ends the wait (manual 22).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "../src/startup.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "pretended_debugger.hpp"

namespace {
namespace p = jage::platform;
namespace pl = jage::player;

// what the run said, and the sink before it
struct Lines {
    std::vector<std::string> said;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    Lines() {
        before = jage::core::diagnostic_sink(&before_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<Lines*>(user)->add(d); }, this);
    }
    ~Lines() { jage::core::set_diagnostic_sink(before, before_user); }
    Lines(const Lines&) = delete;
    Lines& operator=(const Lines&) = delete;
    void add(const jage::core::Diagnostic& d) {
        const std::lock_guard<std::mutex> lock(mutex);
        said.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
    }
    std::string find(std::string_view text) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = std::ranges::find_if(said, [&](const std::string& s) { return s.find(text) != std::string::npos; });
        return it == said.end() ? std::string() : *it;
    }
    std::mutex mutex;
};

struct Ended {
    pl::Report report;
    std::vector<pl::StartupEvent> marks;
    int frames_waited = 0;  // calls of frame() that came back while the run waited
};

// Plays three steps of a project whose Setup says so; `during` runs once the run has waited for forty frames of its window's thread.
template <class During> bool play_waiting(Lines& lines, Ended& out, During&& during) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return false;
    const p::ScopedTempDir temp("debugger-wait");
    const std::string root = temp.child("game");
    std::string error;
    const bool made = jage::scene::Project::create(root, "WaitedFor", error) && p::create_directories(p::join(root, "source")) &&
                      p::write_text(p::join(root, "source/Game.cs"),
                                    "[assembly: Jage.Game(typeof(WaitedFor.Game))]\nnamespace WaitedFor;\npublic sealed class Game : Jage.IGame {\n"
                                    "    public void Setup(Jage.GameSetup game) => Jage.Log.Info(\"waited\", \"the game's first line ran\");\n}\n");
    if (!made) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made);
    pl::Options options;
    options.project = root;
    options.headless = true;
    options.window = false;
    options.development = true;
    options.fixed_hz = 60;
    options.frames = 3;
    options.wait_for_debugger = true;
    options.code_beside = [root](std::vector<std::string>& assemblies, std::string& why) {
        std::string own;
        if (!jage::scripting::project_code_assembly(root, own, why, false, {}, true, true)) return false;
        assemblies.push_back(own);
        return true;
    };
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(300.0);
        bool told = false;
        while (game.frame() && deadline.open()) {
            if (told || !pl::startup::marked("debugger_awaited")) continue;
            if (++out.frames_waited < 40) continue;
            told = true;
            JAGE_CHECK(!pl::startup::marked("game_code_loaded") && lines.find("the game's first line ran").empty());
            during();
        }
        JAGE_CHECK(told && deadline.open());
        out.report = game.report();
    }
    out.marks = pl::startup::events();
    pl::startup::end_run();
    jage::jobs::stop();
    if (!out.report.failure.empty()) std::printf("    %s\n", out.report.failure.c_str());
    return true;
}
std::int64_t at(const Ended& run, std::string_view mark) {
    for (const pl::StartupEvent& m : run.marks) if (m.name == mark) return m.ns;
    return -1;
}
}  // namespace

JAGE_TEST(debugger_wait, the_game_starts_once_a_debugger_is_attached_and_the_frames_go_on_till_then) {
    Lines lines;
    Ended run;
    if (!play_waiting(lines, run, [] { jage::test::pretend_debugger(true); })) return;
    jage::test::pretend_debugger(false);
    const std::string named = lines.find("the game waits before its first line");
    JAGE_CHECK(named.find("process " + std::to_string(p::current_process_id()) + ".") != std::string::npos && named.starts_with("debugger: "));
    JAGE_CHECK(!lines.find("a debugger is attached after").empty() && !lines.find("the game's first line ran").empty());
    JAGE_CHECK(run.report.failure.empty() && run.report.exit_code == 0 && run.report.frames == 3);
    JAGE_CHECK(at(run, "debugger_awaited") > 0 && at(run, "debugger_attached") > at(run, "debugger_awaited") && at(run, "game_code_loaded") > at(run, "debugger_attached"));
    // the code the run waited with is Debug code, read before the wait
    JAGE_CHECK(at(run, "code_read") > 0 && at(run, "code_read") < at(run, "debugger_awaited") && run.report.units.size() == 1 && run.report.units[0].find("/out-debug/") != std::string::npos);
}

JAGE_TEST(debugger_wait, a_closed_window_ends_the_wait_and_the_game_never_runs) {
    Lines lines;
    Ended run;
    if (!play_waiting(lines, run, [] {
            p::Event close;
            close.type = p::EventType::WindowClose;
            p::backend::queue_event(close);
        })) return;
    JAGE_CHECK(run.report.failure.empty() && run.report.exit_code == 0 && run.report.frames == 0 && run.report.units.empty());
    JAGE_CHECK(lines.find("the game's first line ran").empty() && at(run, "debugger_attached") < 0 && at(run, "game_code_loaded") < 0);
}
