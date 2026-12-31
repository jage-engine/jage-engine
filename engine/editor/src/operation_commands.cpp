// operation.* editor commands: the child runs with --progress the editor started, listed, waited for and cancelled (manual 14, "Operations").
#include <string>

#include "engine_parts.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {

using core::json::Array;
using core::json::Object;
using core::json::Value;

Value operation_json(const platform::OperationState& o) {
    Object v{{"id", Value(o.id)}, {"title", Value(o.title)}, {"group", Value(o.group)}, {"stage", Value(platform::stage_name(o.stage))},
             {"step", Value(o.step)}, {"done", Value(o.done)}, {"total", Value(o.total)}, {"seconds", Value(o.seconds)}, {"cancellable", Value(o.cancellable)}, {"stopping", Value(o.stopping)}};
    if (o.stage == platform::OperationState::Stage::Succeeded || !o.result.is_null()) v.emplace_back("result", o.result);
    if (!o.error.empty()) v.emplace_back("error", Value(o.error));
    return Value(std::move(v));
}

namespace {

CommandResult wait_for(Session& s, std::uint64_t id, int timeout_ms) {
    platform::OperationState o;
    if (!s.operations().wait(id, timeout_ms, o)) {
        if (o.id == 0) return CommandResult::fail("no operation " + std::to_string(id) + " runs or ran in this editor: operation.list names them");
        CommandResult still = CommandResult::success(operation_json(o));
        return still;
    }
    s.touch("operations");
    s.finish_operations();
    if (o.stage == platform::OperationState::Stage::Succeeded) return CommandResult::success(operation_json(o));
    CommandResult failed = CommandResult::fail(o.error);
    failed.value = operation_json(o);
    return failed;
}

bool operation_id(const CommandArgs& a, std::uint64_t& id, std::string& error) { return a.whole("id", 0, 1, kMaxWholeArg, id, error); }

CommandResult operation_list(Session& s, const CommandArgs&) {
    (void)s.operations().poll();
    Array list;
    for (const platform::OperationState& o : s.operations().list()) list.push_back(operation_json(o));
    return CommandResult::success(Value(Object{{"operations", Value(std::move(list))}}));
}

CommandResult operation_cancel(Session& s, const CommandArgs& a) {
    std::uint64_t id = 0;
    std::string error;
    if (!operation_id(a, id, error)) return CommandResult::fail("operation.cancel: " + error);
    if (!s.operations().cancel(id)) {
        platform::OperationState known;
        if (s.operations().find(id, known) && known.stage == platform::OperationState::Stage::Running)
            return CommandResult::fail("\"" + known.title + "\" is writing the project and cannot be cancelled: it ends by itself");
        return CommandResult::fail("operation " + std::to_string(id) + " does not run: operation.list names the running ones");
    }
    platform::OperationState o;
    // a child that stops itself may first finish a feed read: with a frame loop the answer is its state at once, the end reports itself
    if (s.frame_loop && s.operations().find(id, o) && o.stops_itself) {
        s.touch("operations");
        return CommandResult::success(operation_json(o));
    }
    const bool ended = s.operations().wait(id, 10'000, o);
    s.touch("operations");
    // a cancel that worked, or an operation that ended by itself in the meantime, is the answer
    if (ended && (o.stage == platform::OperationState::Stage::Cancelled || o.stage == platform::OperationState::Stage::Succeeded)) return CommandResult::success(operation_json(o));
    CommandResult failed = CommandResult::fail(ended ? o.error : "operation " + std::to_string(id) + " did not end within 10 s of its cancel");
    failed.value = operation_json(o);
    return failed;
}

CommandResult operation_wait(Session& s, const CommandArgs& a) {
    std::uint64_t id = 0, timeout = 0;
    std::string error;
    if (!operation_id(a, id, error)) return CommandResult::fail("operation.wait: " + error);
    if (!a.whole("timeout", 0, 0, 86'400, timeout, error)) return CommandResult::fail("operation.wait: " + error);
    return wait_for(s, id, timeout == 0 ? -1 : static_cast<int>(timeout * 1000));
}

CommandResult work_list(Session& s, const CommandArgs&) {
    core::json::Array out;
    for (const Session::RunningWork& w : s.running_work())
        out.emplace_back(Object{{"id", Value(w.id)}, {"title", Value(w.title)}, {"step", Value(w.step)}, {"done", Value(w.done)}, {"total", Value(w.total)}, {"cancellable", Value(w.cancellable)}, {"cancel_asked", Value(w.cancel_asked)}, {"seconds", Value(w.seconds)}});
    return CommandResult::success(Value(std::move(out)));
}
CommandResult work_cancel(Session& s, const CommandArgs& a) {
    std::string error;
    return s.cancel_work(a.str("id"), error) ? CommandResult::success() : CommandResult::fail(error);
}
constexpr CommandParam kNoWork[] = {{"", "", "", false}};
constexpr CommandParam kWorkId[] = {{"id", "string", "the work's id from work.list", true}};

constexpr CommandParam kId[] = {{"id", "number", "the operation's id, as the command that started it or operation.list gives it", true}};
constexpr CommandParam kWait[] = {
    {"id", "number", "the operation's id, as the command that started it or operation.list gives it", true},
    {"timeout", "number", "seconds to wait at most; 0 or absent: until it ends. Past it the state returns with stage running", false},
};

}  // namespace

CommandResult start_operation(Session& s, const platform::OperationDesc& desc, bool wait, Session::OperationEnded ended, const platform::OperationStop& stop) {
    std::string error;
    const std::uint64_t id = s.operations().start(desc, error, stop);
    if (id == 0) return CommandResult::fail(error);
    if (desc.group == "build") note_build(desc);
    if (ended) s.after_operation(id, std::move(ended));
    s.touch("operations");
    if (wait || !s.frame_loop) return wait_for(s, id, -1);
    return CommandResult::success(Value(Object{{"operation", Value(id)}}));
}

void link_operation_editor_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("operation.list", "List Operations", "Operations", "", "the operations this editor started (installs, builds, module work run as a child with --progress), running and ended, with their step, bytes done of total and result or error", {}, &jage::editor::operation_list, false, false, false, None);
JAGE_EDITOR_COMMAND("operation.cancel", "Cancel Operation", "Operations", "", "ends a running operation's child and what it started; its install wrote beside its target, so nothing is left where a build looks; answers ok with its state, stage cancelled, once it ended; a package operation stops at its next step (with a frame loop the answer is its running state with stopping at once) and is refused past its step write", jage::editor::kId, &jage::editor::operation_cancel, false, false, false, None);
JAGE_EDITOR_COMMAND("operation.wait", "Wait for Operation", "Operations", "", "blocks until the operation ends and returns its result, or its error as the failure; with timeout returns the running state when it passes", jage::editor::kWait, &jage::editor::operation_wait, false, false, false, None);
JAGE_EDITOR_COMMAND("work.list", "List Running Work", "Operations", "", "everything long that runs now, as the status bar shows it: imports, packs, bakes, operations and background jobs, the newest first, with step, count and whether it can be cancelled", jage::editor::kNoWork, &jage::editor::work_list, false, false, false, None);
JAGE_EDITOR_COMMAND("work.cancel", "Cancel Running Work", "Operations", "", "asks one running work to stop; it ends at its next safe point", jage::editor::kWorkId, &jage::editor::work_cancel, false, false, false, None);
