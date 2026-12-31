#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/process.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// A long piece of work run as a child with --progress, its records read on a thread of its own (manual 04, "Operations").
struct OperationDesc {
    std::string title;                // what the owner shows: "Install engine 0.4.0"
    ProgramClass program_class = ProgramClass::Unstated;  // Unstated: the start is refused
    std::string program;              // the editor's own binary, an engine's jage, a tool's console program
    std::vector<std::string> args;    // --progress is added
    std::string group;                // engine, module, build, package, play or hub: one operation per group at a time
};
// How a cancel ends an operation; by default it ends the child's tree at once.
struct OperationStop {
    bool close_records = false;       // Cancel closes the records pipe: the child stops itself at its next record
    int kill_after_ms = 0;            // with close_records and no committing step, above 0: the tree is ended this long after the close
    std::string committing_step = {}; // once the child wrote this step it is never ended: Cancel is refused and it runs to its end
};
struct OperationState {
    enum class Stage : std::uint8_t { Running, Succeeded, Failed, Cancelled };
    std::uint64_t id = 0;
    std::string title, group, step, error;
    std::uint64_t done = 0, total = 0;
    Stage stage = Stage::Running;     // running until the process ended, its result line written or not: any other stage lets the group's next start through
    bool cancellable = true;          // false once the child wrote its committing step
    bool stops_itself = false;        // started with close_records: a cancel ends when the child reaches its next record
    bool stopping = false;            // Cancel closed the records; the child stops at its next record
    bool cancel_asked = false;        // a Cancel was taken; one after the child's success record leaves the stage succeeded
    core::json::Value result;         // the last record's result once the process ended
    double seconds = 0;
    int exit_code = -1;
};
struct OperationProgress {
    std::uint64_t id = 0;
    OperationState::Stage stage = OperationState::Stage::Running;
    std::string step;
    std::uint64_t done = 0, total = 0;
};
[[nodiscard]] std::string_view stage_name(OperationState::Stage stage) noexcept;

// The groups whose owner holds <locks>/<group>.lock for the run (hub). The children of engine and module take that lock themselves, as a run
// from a terminal does, so the owner holds nothing for them and a second process's child is refused by its own last record.
[[nodiscard]] bool owner_holds_lock(std::string_view group) noexcept;

class Operations {
public:
    // `locks`: the folder of the group lock files (<home>/locks); empty: one operation per group in this owner only.
    // `kept_ended`: how many ended operations list and wait still know, the newest; older ones are dropped at the next start.
    explicit Operations(std::string locks = {}, std::size_t kept_ended = 32);
    ~Operations();  // cancels what runs and waits for it
    Operations(const Operations&) = delete;
    Operations& operator=(const Operations&) = delete;
    void set_lock_folder(std::string locks);
    void set_lock_folder_resolver(std::function<std::string()> resolve);
    [[nodiscard]] const std::string& lock_folder() const noexcept { return locks_; }
    // The child's stderr lines and the {"output"} records, by the owner's log; empty: core::emit under the group.
    std::function<void(core::Severity severity, std::string_view group, std::string_view line)> log;
    // The new operation's id, 0 with `error` when its group runs one here (or, for hub, in another process) or the child does not start.
    [[nodiscard]] std::uint64_t start(const OperationDesc& desc, std::string& error, const OperationStop& stop = {});
    [[nodiscard]] std::vector<OperationState> list() const;
    [[nodiscard]] bool find(std::uint64_t id, OperationState& out) const;
    bool cancel(std::uint64_t id);  // ends the child's whole tree; false when it is unknown, ended or past its committing step
    // Drains the reader queues on the caller's thread; true when a line came or an operation ended.
    bool poll();
    // Polls until the operation ended or `timeout_ms` passed (negative: no limit); false when it is unknown or still runs.
    bool wait(std::uint64_t id, int timeout_ms, OperationState& out);
    [[nodiscard]] bool running(std::string_view group) const;
    // Monotonic counter bumped when an operation starts, progresses, ends or is cancelled.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    // Newest operation id of `group` (ended only when `ended_only`), or 0 when none.
    [[nodiscard]] std::uint64_t latest_id(std::string_view group, bool ended_only = false) const noexcept;
    // Progress fields of `id` without copying its result JSON.
    [[nodiscard]] bool progress(std::uint64_t id, OperationProgress& out) const;
    struct Run;  // one operation with its child and reader thread
private:
    std::string locks_;
    std::function<std::string()> resolve_locks_;
    std::size_t kept_ended_;
    std::vector<std::unique_ptr<Run>> runs_;
    std::uint64_t next_id_ = 1;
    std::uint64_t revision_ = 1;
    void finish(Run& r);
};

}  // namespace jage::platform

JAGE_FP_STRICT_END
