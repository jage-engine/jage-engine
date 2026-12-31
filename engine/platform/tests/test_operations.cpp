#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#endif

namespace p = jage::platform;
using Stage = jage::platform::OperationState::Stage;

namespace {
p::OperationDesc child(std::string title, std::vector<std::string> args, std::string group = "engine") {
    args.insert(args.begin(), "operation-child");
    return p::OperationDesc{std::move(title), p::ProgramClass::Engine, p::executable_path(), std::move(args), std::move(group)};
}
}  // namespace

JAGE_TEST(operations, progress_output_and_stderr_reach_the_owner_and_wait_returns_the_result) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops(home.child("locks"));
    std::vector<std::string> logged;
    ops.log = [&](jage::core::Severity, std::string_view group, std::string_view line) { logged.push_back(std::string(group) + "|" + std::string(line)); };
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 1", {"succeed"}), error);
    JAGE_CHECK(id != 0 && error.empty());
    p::OperationState o;
    JAGE_CHECK(ops.wait(id, 30000, o));
    JAGE_CHECK(o.stage == Stage::Succeeded && o.exit_code == 0);
    JAGE_CHECK(o.step == "copy" && o.done == 3 && o.total == 3);
    JAGE_CHECK(o.result.find("answer") != nullptr && o.result.find("answer")->as_int() == 42 && o.seconds == 0.25);
    const auto has = [&](std::string_view line) { for (const std::string& l : logged) if (l == line) return true; return false; };
    JAGE_CHECK(has("engine|the child says hello"));
    // an output record that names its subsystem is logged under it
    JAGE_CHECK(has("device|the started app says hello"));
    // the child's stderr line under its own subsystem, one prefix
    JAGE_CHECK(has("platform|a warning of the child"));
    JAGE_CHECK(ops.list().size() == 1 && !ops.running("engine"));
}

JAGE_TEST(operations, a_failure_arrives_with_the_childs_sentence) {
    p::Operations ops;
    std::string error;
    const std::uint64_t id = ops.start(child("Install linux", {"fail"}, "module"), error);
    p::OperationState o;
    JAGE_CHECK(id != 0 && ops.wait(id, 30000, o));
    JAGE_CHECK(o.stage == Stage::Failed && o.exit_code == 1 && o.error == "the child refused: no such package");
}

JAGE_TEST(operations, cancel_ends_the_child_and_leaves_no_target) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops(home.child("locks"));
    const std::string target = home.child("engine");
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 3", {"hold", target}), error);
    JAGE_CHECK(id != 0);
    p::OperationState o;
    // the child is unpacking once its first record arrived
    for (int i = 0; i < 300 && o.step.empty(); ++i) { (void)ops.wait(id, 100, o); }
    JAGE_CHECK(o.step == "unpack" && o.stage == Stage::Running);
    JAGE_CHECK(ops.cancel(id));
    JAGE_CHECK(ops.wait(id, 10000, o));
    JAGE_CHECK(o.stage == Stage::Cancelled);
    JAGE_CHECK(!p::exists(target));
    JAGE_CHECK(!ops.cancel(id));
}

// With a stop grace Cancel closes the records pipe: the child stops at its next record by itself, no kill.
JAGE_TEST(operations, cancel_with_a_grace_closes_the_records_and_the_child_stops_itself) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops;
    const std::string marker = home.child("stopped");
    const p::OperationDesc desc = child("Remove package kit", {"steps", marker}, "package");
    std::string error;
    const std::uint64_t id = ops.start(desc, error, p::OperationStop{true, 0, "write"});
    p::OperationState o;
    for (int i = 0; i < 300 && o.step.empty(); ++i) { (void)ops.wait(id, 100, o); }
    JAGE_CHECK(id != 0 && o.step == "install" && o.cancellable);
    JAGE_CHECK(ops.cancel(id));
    JAGE_CHECK(ops.wait(id, 30'000, o));
    JAGE_CHECK(o.stage == Stage::Cancelled && o.stopping && o.stops_itself && o.exit_code == 1 && p::exists(marker));
}

// Past its committing step a child is never ended: Cancel is refused, the state says so, and it writes both files.
JAGE_TEST(operations, past_the_committing_step_cancel_is_refused_and_the_child_ends_by_itself) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops;
    const std::string file = home.child("project");
    const p::OperationDesc desc = child("Remove package kit", {"commit", file}, "package");
    std::string error;
    const std::uint64_t id = ops.start(desc, error, p::OperationStop{true, 0, "write"});
    p::OperationState o;
    for (int i = 0; i < 300 && o.step.empty(); ++i) { (void)ops.wait(id, 100, o); }
    JAGE_CHECK(id != 0 && o.step == "write" && !o.cancellable && o.stage == Stage::Running);
    JAGE_CHECK(!ops.cancel(id));
    JAGE_CHECK(ops.wait(id, 30'000, o));
    JAGE_CHECK(o.stage == Stage::Succeeded && p::exists(file + ".first") && p::exists(file + ".second"));
}

// A cancel the owner sends before it polled the committing record: the reader thread finds the record and the child still ends by itself.
JAGE_TEST(operations, a_cancel_before_the_owner_saw_the_committing_step_never_ends_the_child) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops;
    const std::string file = home.child("project");
    std::string error;
    const std::uint64_t id = ops.start(child("Remove package kit", {"commit", file}, "package"), error, p::OperationStop{true, 0, "write"});
    JAGE_CHECK(id != 0);
    // the child wrote its record before its first file; no poll has run
    for (const jage::test::HangDeadline wait; !p::exists(file + ".first") && wait.open();) p::sleep_ns(10'000'000);
    JAGE_CHECK(p::exists(file + ".first"));
    (void)ops.cancel(id);
    p::OperationState o;
    JAGE_CHECK(ops.wait(id, 30'000, o));
    JAGE_CHECK(o.stage == Stage::Succeeded && p::exists(file + ".second"));
}

// A child that writes no record within the grace is ended after it, as a cancel without one ends it at once.
JAGE_TEST(operations, a_child_silent_past_the_grace_is_ended) {
    jage::test::TempDir home("jage-operations");
    p::Operations ops;
    const std::string target = home.child("engine");
    const p::OperationDesc desc = child("Install engine 4", {"hold", target});
    std::string error;
    const std::uint64_t id = ops.start(desc, error, p::OperationStop{true, 300, {}});
    p::OperationState o;
    for (int i = 0; i < 300 && o.step.empty(); ++i) { (void)ops.wait(id, 100, o); }
    JAGE_CHECK(id != 0 && o.step == "unpack");
    JAGE_CHECK(ops.cancel(id));
    JAGE_CHECK(ops.wait(id, 10'000, o));
    JAGE_CHECK(o.stage == Stage::Cancelled && !p::exists(target));
}

JAGE_TEST(operations, a_second_start_in_a_group_is_refused_here_and_a_hub_operation_from_another_process) {
    jage::test::TempDir home("jage-operations");
    const std::string locks = home.child("locks");
    p::Operations ops(locks);
    std::string error;
    const std::uint64_t id = ops.start(child("Update hub 1", {"hold", home.child("hub")}, "hub"), error);
    JAGE_CHECK(id != 0);
    std::string refused;
    JAGE_CHECK(ops.start(child("Update hub 2", {"succeed"}, "hub"), refused) == 0);
    JAGE_CHECK(refused.find("\"Update hub 1\" is running") != std::string::npos);
    // another owner in this process names this process
    p::Operations second(locks);
    JAGE_CHECK(second.start(child("Update hub 3", {"succeed"}, "hub"), refused) == 0);
    JAGE_CHECK(refused.starts_with("this process runs the hub operation \"Update hub 1\""));
    // another group runs beside it
    const std::uint64_t other = ops.start(child("Build", {"succeed"}, "build"), error);
    JAGE_CHECK(other != 0);
    const std::string self = p::executable_path();
    const std::string_view args[] = {"operation-second", locks, self};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, args, r) && r.exit_code == 0);
    JAGE_CHECK(r.stdout_text.find("another process runs the hub operation \"Update hub 1\", process " + std::to_string(p::current_process_id())) != std::string::npos);
    p::OperationState o;
    JAGE_CHECK(ops.cancel(id) && ops.wait(id, 10000, o) && o.stage == Stage::Cancelled);
    JAGE_CHECK(ops.wait(other, 30000, o) && o.stage == Stage::Succeeded);
    // the lock went with the operation
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self, args, r) && r.exit_code == 1 && r.stdout_text == "started\n");
}

// The groups engine and module hold no lock in the owner: their child takes it, as a run from a terminal does.
JAGE_TEST(operations, an_engine_operation_holds_no_lock_in_its_owner) {
    jage::test::TempDir home("jage-operations");
    const std::string locks = home.child("locks");
    p::Operations ops(locks);
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 1", {"hold", home.child("engine")}), error);
    JAGE_CHECK(id != 0 && !p::owner_holds_lock("engine") && !p::owner_holds_lock("module") && p::owner_holds_lock("hub"));
    JAGE_CHECK(p::create_directories(locks));
    p::FileLock lock;
    JAGE_CHECK(lock.acquire(p::join(locks, "engine.lock")));
    lock.release();
    p::OperationState o;
    JAGE_CHECK(ops.cancel(id) && ops.wait(id, 10000, o) && o.stage == Stage::Cancelled);
}

// Cancel ends what the child started too: its grandchild is gone once the operation reports cancelled.
JAGE_TEST(operations, cancel_ends_the_childs_whole_tree) {
    p::Operations ops;
    std::vector<std::string> logged;
    ops.log = [&](jage::core::Severity, std::string_view, std::string_view line) { logged.emplace_back(line); };
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 4", {"hold-tree"}), error);
    JAGE_CHECK(id != 0);
    p::OperationState o;
    for (int i = 0; i < 300 && logged.empty(); ++i) (void)ops.wait(id, 100, o);
    std::uint32_t grandchild = 0;
    JAGE_CHECK(logged.size() == 1 && logged[0].starts_with("grandchild "));
    if (logged.empty()) return;
    grandchild = static_cast<std::uint32_t>(std::strtoul(logged[0].c_str() + 11, nullptr, 10));
    JAGE_CHECK(grandchild != 0 && p::process_alive(grandchild));
    JAGE_CHECK(ops.cancel(id) && ops.wait(id, 10000, o) && o.stage == Stage::Cancelled);
    const jage::test::HangDeadline wait;
    while (p::process_alive(grandchild) && wait.open()) p::sleep_ns(50'000'000);
    JAGE_CHECK(!p::process_alive(grandchild));
}

// A process outside the child's tree that holds its stdout keeps the operation for the bounded drain only, not for its 20 s.
JAGE_TEST(operations, a_process_holding_the_pipe_after_the_child_ended_does_not_keep_the_operation_running) {
    p::Operations ops;
    std::string error;
    const std::int64_t started = p::monotonic_ns();
    const std::uint64_t id = ops.start(child("Install engine 5", {"orphan-pipe"}), error);
    p::OperationState o;
    JAGE_CHECK(id != 0 && ops.wait(id, 15000, o) && o.stage == Stage::Succeeded);
    JAGE_CHECK(jage::test::hang_guard("an operation whose ended child left its stdout to another process (2 s drain, 20 s held)", static_cast<double>(p::monotonic_ns() - started) / 1e9, 10, "s"));
}

// Bug: a result line alone turned the stage to succeeded while the next start of the group was still refused.
JAGE_TEST(operations, an_operation_runs_until_its_process_ended_and_the_next_start_of_its_group_is_then_taken) {
    jage::test::TempDir tmp("jage-operations-linger");
    const std::string go = tmp.child("go");
    p::Operations ops;
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 7", {"ok-then-linger", go}), error);
    p::OperationState o;
    // the child waits for the file, so its result is in and its process alive when the wait gives up
    JAGE_CHECK(id != 0 && !ops.wait(id, 2000, o));
    JAGE_CHECK(o.stage == Stage::Running && ops.running("engine") && ops.start(child("Install engine 8", {"succeed"}), error) == 0);
    JAGE_CHECK(p::write_text(go, "") && ops.wait(id, 30000, o));
    JAGE_CHECK(o.stage == Stage::Succeeded && o.result.find("answer") != nullptr && o.result.find("answer")->as_int() == 7);
    const std::uint64_t next = ops.start(child("Install engine 8", {"succeed"}), error);
    JAGE_CHECK(next != 0 && ops.wait(next, 30000, o) && o.stage == Stage::Succeeded);
}

// A result record followed by a failing exit code is a failure.
JAGE_TEST(operations, a_result_with_a_failing_exit_code_fails) {
    p::Operations ops;
    std::string error;
    const std::uint64_t id = ops.start(child("Install engine 6", {"ok-then-exit-3"}), error);
    p::OperationState o;
    JAGE_CHECK(id != 0 && ops.wait(id, 30000, o) && o.stage == Stage::Failed && o.exit_code == 3);
    JAGE_CHECK(o.error == "\"Install engine 6\" wrote its result and ended with exit code 3");
}

#if !defined(_WIN32)
namespace {
int open_descriptors() {
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd)
        if (::fcntl(fd, F_GETFD) != -1) ++n;
    return n;
}
}  // namespace
#endif

// An ended operation gives back its pipes and handles, and the owner keeps only the newest ended ones.
JAGE_TEST(operations, ended_operations_release_their_pipes_and_only_the_newest_stay_listed) {
    p::Operations ops({}, 2);
    std::vector<std::uint64_t> ids;
    p::OperationState o;
    // the first operation sets up what stays for the process (the event wake), the count starts after it
    std::string warm_error;
    const std::uint64_t warm = ops.start(child("Build warm", {"succeed"}, "build"), warm_error);
    JAGE_CHECK(warm != 0 && ops.wait(warm, 30000, o));
    ids.push_back(warm);
#if !defined(_WIN32)
    const int before = open_descriptors();
#endif
    for (int i = 0; i < 4; ++i) {
        std::string error;
        const std::uint64_t id = ops.start(child("Build " + std::to_string(i), {"succeed"}, "build"), error);
        JAGE_CHECK(id != 0 && ops.wait(id, 30000, o) && o.stage == Stage::Succeeded);
        ids.push_back(id);
    }
#if !defined(_WIN32)
    JAGE_CHECK(open_descriptors() == before);
#endif
    JAGE_CHECK(ops.list().size() == 3 && !ops.find(ids[0], o) && !ops.find(ids[1], o) && ops.find(ids[2], o) && ops.find(ids[4], o));
    JAGE_CHECK(ops.revision() > 1 && ops.latest_id("build") == ids[4] && ops.latest_id("build", true) == ids[4]);
    p::OperationProgress prog;
    JAGE_CHECK(ops.progress(ids[4], prog) && prog.id == ids[4] && prog.stage == Stage::Succeeded);
}
