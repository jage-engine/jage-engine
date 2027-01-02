#include <atomic>
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/progress.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "held_flush.hpp"
#if defined(JAGE_TEST_SEND_QUIT)
#include "send_quit.hpp"
#endif

namespace {
// The first `whole` new contents beside their places are flushed, every later one waits: a save that is killed in the middle.
std::atomic<int> whole{0};
void hold_beside(int count) {
    whole = count;
    jage::platform::detail::set_flush_pause([](void*, std::string_view path) {
        if (path.find(".tmp-") == std::string_view::npos || whole.fetch_sub(1) > 0) return;
        for (int i = 0; i < 600; ++i) jage::platform::sleep_ns(100'000'000);
    }, nullptr);
}

bool removes_copies(const jage::editor::Session& s) {
    return std::ranges::any_of(s.background(), [](const auto& job) { return job.key.starts_with("recovery-gone"); });
}

int session_child(const char* project) {
    namespace ed = jage::editor;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    std::string error;
    const bool open = s.open_project(project, error) && s.open_scene("main", error) != nullptr;
    std::optional<ed::test::HeldCopy> held_copy;
    std::optional<ed::test::HeldSave> held_save;
    std::printf("%s\n", open ? "ready" : error.c_str());
    std::fflush(stdout);
    for (std::string line; open && std::getline(std::cin, line);) {
        std::string answer = "ok";
        if (line.starts_with("tick ")) s.tick(std::strtof(line.c_str() + 5, nullptr));
        else if (line.starts_with("hold-beside ")) hold_beside(std::atoi(line.c_str() + 12));
        else if (line == "window") s.frame_loop = s.watch_in_background = true;
        else if (line == "hold-copy") held_copy.emplace();
        else if (line == "hold-save") held_save.emplace();
        else if (line == "finish-save") for (held_save.reset(); s.saving(); jage::platform::sleep_ns(1'000'000)) s.tick(0);
        else if (line == "settle-copy") while (s.background_running("recovery-copy")) { s.tick(0); jage::platform::sleep_ns(1'000'000); }
        else if (line == "settle-save") while (s.saving() || removes_copies(s)) { s.tick(0); jage::platform::sleep_ns(1'000'000); }
        else if (line == "past-the-end") {
            std::vector<int> four = {1, 2, 3, 4};
            four.reserve(8);
            volatile std::size_t at = four.size();
            answer = "read " + std::to_string(four[at]);
        }
        else if (line.starts_with("run ")) {
            const std::size_t space = line.find(' ', 4);
            jage::core::json::Value args;
            jage::core::json::ParseError parse;
            if (space == std::string::npos || !jage::core::json::parse(line.substr(space + 1), args, parse)) answer = "not JSON";
            else if (const ed::CommandResult r = s.run(line.substr(4, space - 4), args); !r.ok) answer = "refused: " + r.error;
        } else answer = "unknown";
        std::printf("%s\n", answer.c_str());
        std::fflush(stdout);
    }
    return jage::test::finish_child(open ? 0 : 1);
}

// A world every linked module stepped, held by a static older than their function statics: exit() destroys those first.
int world_at_exit() {
    static jage::ecs::World world;
    (void)world.create<jage::scene::Transform>();
    jage::sim::Simulation sim(world);
    (void)sim.step_once();
    // stepped last, so no module's cache of its last world answers for the one that ends in exit()
    jage::ecs::World other;
    jage::sim::Simulation last(other);
    (void)last.step_once();
    std::printf("stepped\n");
    std::fflush(stdout);
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
#if defined(JAGE_TEST_SEND_QUIT)
    // send-quit <pid>: the quit Apple event to that process
    if (argc > 2 && std::string_view(argv[1]) == "send-quit") return jage_test_send_quit(static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 10)), "");
#endif
    // session-child <project>: an editor session on main in a process of its own; `run <command> <json>`, `tick <seconds>`, `hold-beside <count>` and `past-the-end` lines, each answered
    if (argc > 2 && std::string_view(argv[1]) == "session-child") return session_child(argv[2]);
    // world-at-exit: a world that ends after main (editor.physics)
    if (argc > 1 && std::string_view(argv[1]) == "world-at-exit") return world_at_exit();
    // lock-hold <lock-file> <note>: holds a project FileLock in another process until stdin closes or receives a line
    if (argc > 3 && std::string_view(argv[1]) == "lock-hold") {
        jage::platform::FileLock lock;
        const bool ok = jage::platform::create_directories(std::string(jage::platform::parent_path(argv[2]))) &&
                        lock.acquire(argv[2]) && lock.write_note(argv[3]);
        std::printf("%s\n", ok ? "locked" : "failed");
        std::fflush(stdout);
        std::string line;
        if (ok) (void)std::getline(std::cin, line);
        return jage::test::finish_child(ok ? 0 : 1);
    }
    // mcp-mark <file>: writes mcp or typed, as this process takes its caller (editor.tool_starts)
    if (argc > 2 && std::string_view(argv[1]) == "mcp-mark") return jage::test::finish_child(jage::platform::write_text(argv[2], jage::core::mcp_call() ? "mcp\n" : "typed\n") ? 0 : 1);
    // reach-<name> ...: a command of this program, run as jage runs its own for an MCP call (editor.mcp_reach)
    if (argc > 1 && std::string_view(argv[1]).starts_with("reach-")) {
        bool confined = false;
        if (std::string refusal; !jage::platform::adopt_confinement(confined, refusal)) return jage::test::finish_child(9);
        const std::vector<std::string_view> args(argv + 2, argv + argc);
        return jage::test::run_command_child(argv[1], args);
    }
    // launch-hold <pid-file>: stand-in desktop executable that writes its pid and sleeps, for build.and-run cancel
    if (argc > 2 && std::string_view(argv[1]) == "launch-hold") {
        (void)jage::platform::write_text(argv[2], std::to_string(jage::platform::current_process_id()) + "\n");
        std::printf("standin ready\n");
        std::fflush(stdout);
        for (int i = 0; i < 150; ++i) jage::platform::sleep_ns(100'000'000);
        return jage::test::finish_child(0);
    }
    // build ... --launch ... --progress with JAGE_TEST_DESKTOP_LAUNCH_PID_FILE: runs host exporter desktop_launch on launch-hold
    if (argc > 2 && std::string_view(argv[1]) == "build" && std::string_view(argv[argc - 1]) == "--progress") {
        std::string pid_file;
        if (jage::platform::get_env("JAGE_TEST_DESKTOP_LAUNCH_PID_FILE", pid_file) && !pid_file.empty()) {
            std::string args_file;
            if (jage::platform::get_env("JAGE_TEST_BUILD_ARGS_FILE", args_file) && !args_file.empty()) {
                std::string joined;
                for (int i = 1; i < argc; ++i) joined += std::string(argv[i]) + "\n";
                (void)jage::platform::write_text(args_file, joined);
            }
            const jage::build::Exporter* exp = jage::build::find_exporter(jage::build::host_platform());
            if (exp == nullptr) return 2;
            jage::build::BuildOptions bo;
            bo.platform = std::string(jage::build::host_platform());
            bo.exporter_options.emplace_back("launch", "on");
            bo.run_arguments = {"launch-hold", pid_file};
            jage::build::BuildResult br;
            br.executable = jage::platform::executable_path();
            jage::core::json::Object report;
            int code = -1;
            std::string err;
            (void)exp->launch(bo, br, true, report, code, err);
            return jage::test::finish_child(code < 0 ? 1 : code);
        }
    }
    // new-hold-copy <folder> <name> <template> <marker> --progress: runs new_project on a template and holds mid-copy after 5 files
    if (argc > 5 && std::string_view(argv[1]) == "new-hold-copy") {
        jage::core::Progress progress(true);
        const std::string folder(argv[2]), name(argv[3]), tpl(argv[4]), marker(argv[5]);
        bool reader_gone = false;
        std::string error;
        const jage::editor::NewProjectStep on_step = [&](std::string_view step, std::uint64_t done, std::uint64_t total) {
            if (!progress.step(step, done, total)) { reader_gone = true; return false; }
            if (step == "copy" && done == 5) {
                (void)jage::platform::write_text(marker, "mid-copy\n");
                for (int i = 0; i < 300; ++i) {
                    jage::platform::sleep_ns(50'000'000);
                    if (!progress.step(step, done, total)) { reader_gone = true; return false; }
                }
            }
            return true;
        };
        if (!jage::editor::new_project(folder, name, tpl, error, on_step)) {
            if (reader_gone) error = "stopped: nothing reads the progress records any more";
            return jage::test::finish_child(progress.refuse(error, 1));
        }
        jage::core::json::Object o;
        o.emplace_back("project", jage::core::json::Value(jage::platform::normalize(folder)));
        o.emplace_back("name", jage::core::json::Value(name));
        o.emplace_back("template", jage::core::json::Value(tpl));
        return jage::test::finish_child(progress.succeed(jage::core::json::Value(std::move(o))));
    }
    // operation-hold --progress: an operation's child that reports a step and holds 30 s, for operation.cancel
    if (argc > 1 && std::string_view(argv[1]) == "operation-hold") {
        std::printf("{\"progress\": {\"step\": \"unpack\", \"done\": 0, \"total\": 1}}\n");
        std::fflush(stdout);
        for (int i = 0; i < 300; ++i) jage::platform::sleep_ns(100'000'000);
        return jage::test::finish_child(0);
    }
    // operation-lacks: an operation's child that ends for lack of an engine part
    if (argc > 1 && std::string_view(argv[1]) == "operation-lacks") {
        std::printf("{\"ok\": false, \"error\": \"this engine lacks its part dotnet (the .NET SDK)\"}\n");
        return jage::test::finish_child(1);
    }
    // build ... --progress: a phone's build on an engine without that phone's player, which goes on where it may load it
    if (argc > 2 && std::string_view(argv[1]) == "build" && std::string_view(argv[argc - 1]) == "--progress") {
        bool loads = false;
        for (int i = 2; i < argc; ++i) loads = loads || std::string_view(argv[i]) == "--load-player";
        if (loads) std::printf("{\"ok\": true, \"result\": {\"platform\": \"android\", \"out\": \"out\"}, \"seconds\": 0}\n");
        else std::printf("{\"ok\": false, \"error\": \"build failed: this engine lacks its part android-arm64-v8a (the player for Android)\"}\n");
        return jage::test::finish_child(loads ? 0 : 1);
    }
    // package <command> ... --progress: a jage package past its step write, which holds until the file JAGE_TEST_PACKAGE_GATE names exists
    if (argc > 2 && std::string_view(argv[1]) == "package" && std::string_view(argv[argc - 1]) == "--progress") {
        std::string gate;
        if (!jage::platform::get_env("JAGE_TEST_PACKAGE_GATE", gate) || gate.empty()) return 2;
        std::printf("{\"progress\":{\"step\":\"write\",\"done\":0,\"total\":0}}\n");
        std::fflush(stdout);
        for (int i = 0; i < 300 && !jage::platform::exists(gate); ++i) jage::platform::sleep_ns(100'000'000);
        std::printf("{\"ok\":true,\"result\":{},\"seconds\":0}\n");
        std::fflush(stdout);
        return jage::test::finish_child(0);
    }
    // script build ... --progress: the engine's jage run as is, then 1 s held after its last record, as a compile whose process ends late
    if (argc > 2 && std::string_view(argv[1]) == "script" && std::string_view(argv[argc - 1]) == "--progress") {
        std::vector<std::string_view> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        jage::platform::ProcessResult r;
        if (!jage::platform::run_process(jage::platform::ProgramClass::Engine, JAGE_CLI_BINARY, args, r)) return 2;
        std::fputs(r.stdout_text.c_str(), stdout);
        std::fputs(r.stderr_text.c_str(), stderr);
        std::fflush(stdout);
        std::fflush(stderr);
        jage::platform::sleep_ns(1'000'000'000);
        return jage::test::finish_child(r.exit_code);
    }
    // no suite reads or writes the tour state of the account that runs it
    const jage::test::TempDir state("editor-state");
    if (!jage::platform::set_env("JAGE_EDITOR_STATE", jage::platform::join(state.path(), "editor-state.json"))) return 1;
    // the debug channel's folder is this run's own: one left in a kept build tree by another user is refused (manual 44, "Discovery")
    if (!jage::platform::set_env("JAGE_DEBUG_DIR", jage::platform::join(state.path(), "debug"))) return 1;
    jage::test::device_tools(JAGE_STANDIN_ADB, JAGE_STANDIN_XCRUN);
    return jage::test::run(argc, argv);
}
