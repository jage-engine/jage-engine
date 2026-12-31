#include "jage/platform/confine.hpp"
#include "jage/platform/operations.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {

namespace {
// what still holds a pipe after the child ended or was killed is read this long, then the reader ends
constexpr std::int64_t kDrainNs = 2'000'000'000;
constexpr std::int64_t kKilledWaitNs = 5'000'000'000;

// complete lines of `pending` moved into `lines`, the rest kept; a carriage return before the newline goes
void take_lines(std::string& pending, std::vector<std::string>& lines) {
    std::size_t start = 0;
    for (std::size_t nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n', start)) {
        std::string line = pending.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = nl + 1;
    }
    pending.erase(0, start);
}
}  // namespace

std::string_view stage_name(OperationState::Stage stage) noexcept {
    switch (stage) {
        case OperationState::Stage::Running: return "running";
        case OperationState::Stage::Succeeded: return "succeeded";
        case OperationState::Stage::Failed: return "failed";
        case OperationState::Stage::Cancelled: return "cancelled";
    }
    return "running";
}

bool owner_holds_lock(std::string_view group) noexcept { return group == "hub"; }

struct Operations::Run {
    OperationState state;
    std::unique_ptr<Process> process = std::make_unique<Process>();
    FileLock lock;
    ThreadHandle thread;
    std::int64_t started_ns = 0;
    std::atomic<bool> cancel{false};
    std::atomic<bool> committing{false};  // the reader thread saw the committing step
    std::atomic<bool> stopping{false};    // the reader thread closed the records
    bool close_records = false;
    std::int64_t kill_after_ns = 0;
    std::string committing_record;        // the record's start as the child writes it
    // reader thread to owner, under `mu`
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::string> out_lines, err_lines;
    bool ended = false;
    int exit_code = -1;
    // the owner's alone
    bool finished = false;
    core::json::Value last_record;        // the child's record with `ok`; the state takes it once the process ended
    std::string committing_step;
    std::string last_line;
};

namespace {
void read_run(void* arg) {
    auto& r = *static_cast<Operations::Run*>(arg);
    Process& child = *r.process;
    std::string out_pending, err_pending;
    bool out_open = true, err_open = true;
    std::int64_t killed_ns = 0, ended_ns = 0, closed_ns = 0;
    const auto publish = [&r](std::vector<std::string>& out_lines, std::vector<std::string>& err_lines) {
        if (!r.committing_record.empty())
            for (const std::string& l : out_lines)
                if (l.starts_with(r.committing_record)) r.committing.store(true, std::memory_order_release);
        if (out_lines.empty() && err_lines.empty()) return;
        {
            const std::lock_guard<std::mutex> hold(r.mu);
            for (std::string& l : out_lines) r.out_lines.push_back(std::move(l));
            for (std::string& l : err_lines) r.err_lines.push_back(std::move(l));
        }
        r.cv.notify_all();
        wake_events();
    };
    const auto take_cancel = [&] {
        if (killed_ns != 0 || !r.cancel.load(std::memory_order_acquire) || r.committing.load(std::memory_order_acquire)) return;
        const std::int64_t now = monotonic_ns();
        if (r.close_records && closed_ns == 0) {
            // what the child wrote before the close is read first: a committing step among it keeps the child running
            std::string rest;
            if (out_open) out_open = child.read(rest, 0);
            out_pending += rest;
            std::vector<std::string> out_lines, err_lines;
            take_lines(out_pending, out_lines);
            publish(out_lines, err_lines);
            if (r.committing.load(std::memory_order_acquire)) return;
            child.close_stdout();
            out_open = false;
            out_pending.clear();
            closed_ns = now;
            r.stopping.store(true, std::memory_order_release);
            r.cv.notify_all();
            wake_events();
            return;
        }
        // a committing record lost unread at the close may stand before writes a kill would cut: such a child is never ended
        if (closed_ns != 0 && (!r.committing_record.empty() || r.kill_after_ns == 0 || now - closed_ns < r.kill_after_ns)) return;
        child.kill();
        killed_ns = now;
    };
    while (out_open || err_open) {
        std::string out, err;
        if (out_open) out_open = child.read(out, err_open ? 50 : 100);
        if (err_open) err_open = child.read_stderr(err, out_open ? 0 : 100);
        out_pending += out;
        err_pending += err;
        std::vector<std::string> out_lines, err_lines;
        take_lines(out_pending, out_lines);
        take_lines(err_pending, err_lines);
        if (!out_open && !out_pending.empty()) out_lines.push_back(std::exchange(out_pending, {}));
        if (!err_open && !err_pending.empty()) err_lines.push_back(std::exchange(err_pending, {}));
        publish(out_lines, err_lines);
        take_cancel();
        const std::int64_t now = monotonic_ns();
        if (ended_ns == 0 && !child.running()) ended_ns = now;
        // a process outside the child's tree that holds a pipe keeps the operation for a bounded drain only
        if ((ended_ns != 0 && now - ended_ns > kDrainNs) || (killed_ns != 0 && now - killed_ns > kDrainNs)) break;
    }
    // a child that closed both streams and runs on is still cancelled
    while (child.running()) {
        take_cancel();
        if (killed_ns != 0 && monotonic_ns() - killed_ns > kKilledWaitNs) break;
        (void)child.wait(100);
    }
    const int code = child.wait(0);
    {
        const std::lock_guard<std::mutex> hold(r.mu);
        r.exit_code = code;
        r.ended = true;
    }
    r.cv.notify_all();
    wake_events();
}

// a stderr line of a jage child reads "<subsystem>: <message>" (the CLI's sink, chapter 02): logged under that subsystem
bool split_subsystem(std::string_view line, std::string_view& subsystem, std::string_view& message) {
    const std::size_t colon = line.find(": ");
    if (colon == 0 || colon == std::string_view::npos || colon > 32) return false;
    for (const char c : line.substr(0, colon))
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
    subsystem = line.substr(0, colon);
    message = line.substr(colon + 2);
    return true;
}
}  // namespace

Operations::Operations(std::string locks, std::size_t kept_ended) : locks_(std::move(locks)), kept_ended_(kept_ended) {}

Operations::~Operations() {
    for (auto& r : runs_)
        if (!r->finished) r->cancel.store(true, std::memory_order_release);
    for (auto& r : runs_)
        if (!r->finished) { join_thread(r->thread); r->lock.release(); r->process.reset(); }
}

void Operations::set_lock_folder(std::string locks) { locks_ = std::move(locks); resolve_locks_ = {}; }
void Operations::set_lock_folder_resolver(std::function<std::string()> resolve) { locks_.clear(); resolve_locks_ = std::move(resolve); }

bool Operations::running(std::string_view group) const {
    return std::any_of(runs_.begin(), runs_.end(), [&](const auto& r) { return !r->finished && r->state.group == group; });
}

std::uint64_t Operations::latest_id(std::string_view group, bool ended_only) const noexcept {
    std::uint64_t hi = 0;
    for (const auto& r : runs_) {
        if (r->state.group != group) continue;
        if (ended_only && !r->finished) continue;
        if (r->state.id > hi) hi = r->state.id;
    }
    return hi;
}

bool Operations::progress(std::uint64_t id, OperationProgress& out) const {
    for (const auto& r : runs_) {
        if (r->state.id != id) continue;
        out.id = r->state.id;
        out.stage = r->state.stage;
        out.step = r->state.step;
        out.done = r->state.done;
        out.total = r->state.total;
        return true;
    }
    return false;
}

std::uint64_t Operations::start(const OperationDesc& desc, std::string& error, const OperationStop& stop) {
    for (const auto& r : runs_)
        if (!r->finished && r->state.group == desc.group) {
            error = "the " + desc.group + " operation \"" + r->state.title + "\" is running: wait for it or cancel it";
            return 0;
        }
    // the oldest ended ones beyond kept_ended go, so a long session keeps no list without end
    std::size_t ended = static_cast<std::size_t>(std::count_if(runs_.begin(), runs_.end(), [](const auto& r) { return r->finished; }));
    for (auto it = runs_.begin(); it != runs_.end() && ended > kept_ended_;) {
        if ((*it)->finished) { it = runs_.erase(it); --ended; }
        else ++it;
    }
    auto run = std::make_unique<Run>();
    if (owner_holds_lock(desc.group)) {
        const std::string locks = !locks_.empty() ? locks_ : (resolve_locks_ ? resolve_locks_() : std::string());
        if (!locks.empty()) {
            const std::string file = join(locks, desc.group + ".lock");
            bool busy = false;
            const EngineRootAccess own_folder(EngineRoot::Platform, locks);
            if (!create_directories(locks) || !run->lock.acquire(file, &busy)) {
                std::string note;
                (void)FileLock::read_note(file, note);
                const bool here = note.ends_with(", process " + std::to_string(current_process_id()));
                error = !busy ? "cannot lock " + file
                              : std::string(here ? "this process" : "another process") + " runs the " + desc.group + " operation " + (note.empty() ? std::string("of ") + file : note) +
                                    ": wait for it or cancel it there";
                return 0;
            }
            (void)run->lock.write_note("\"" + desc.title + "\", process " + std::to_string(current_process_id()));
        }
    }
    std::vector<std::string_view> args(desc.args.begin(), desc.args.end());
    args.emplace_back("--progress");
    if (!run->process->start(desc.program_class, desc.program, args, {}, true, {}, ProcessTree::Whole)) {
        error = "cannot start " + desc.program + " for \"" + desc.title + "\"";
        return 0;
    }
    run->process->close_stdin();
    run->state.id = next_id_++;
    run->state.title = desc.title;
    run->state.group = desc.group;
    run->close_records = stop.close_records;
    run->kill_after_ns = static_cast<std::int64_t>(stop.kill_after_ms) * 1'000'000;
    run->state.stops_itself = stop.close_records;
    run->committing_step = stop.committing_step;
    if (!stop.committing_step.empty()) {
        std::string record = core::json::write_line(core::json::Value(core::json::Object{{"progress", core::json::Value(core::json::Object{{"step", core::json::Value(stop.committing_step)}})}}));
        while (!record.empty() && (record.back() == '\n' || record.back() == '\r' || record.back() == '}')) record.pop_back();
        run->committing_record = std::move(record);
    }
    run->started_ns = monotonic_ns();
    if (!start_thread_with_stack(ThreadKind::Work, std::size_t{1} << 20, &read_run, run.get(), run->thread)) {
        run->process->kill();
        (void)run->process->wait(5000);
        error = "cannot start a reader thread for \"" + desc.title + "\"";
        return 0;
    }
    runs_.push_back(std::move(run));
    ++revision_;
    return runs_.back()->state.id;
}

std::vector<OperationState> Operations::list() const {
    std::vector<OperationState> out;
    out.reserve(runs_.size());
    for (const auto& r : runs_) out.push_back(r->state);
    return out;
}

bool Operations::find(std::uint64_t id, OperationState& out) const {
    for (const auto& r : runs_)
        if (r->state.id == id) { out = r->state; return true; }
    return false;
}

bool Operations::cancel(std::uint64_t id) {
    for (auto& r : runs_)
        if (r->state.id == id && !r->finished) {
            if (!r->state.cancellable || r->committing.load(std::memory_order_acquire)) return false;
            r->cancel.store(true, std::memory_order_release);
            r->state.cancel_asked = true;
            ++revision_;
            return true;
        }
    return false;
}

void Operations::finish(Run& r) {
    join_thread(r.thread);
    // its pipes, its handles and what its tree left go with it
    r.process.reset();
    r.lock.release();
    r.finished = true;
    r.state.exit_code = r.exit_code;
    const core::json::Value* ok = r.last_record.find("ok");
    const bool recorded = ok != nullptr, succeeded = recorded && ok->as_bool();
    if (const core::json::Value* s = r.last_record.find("seconds"); s != nullptr && s->is_number()) r.state.seconds = s->as_double();
    else if (!recorded) r.state.seconds = static_cast<double>(monotonic_ns() - r.started_ns) / 1e9;
    // a child past its committing step reports its own end, a failure in its writes included
    const bool cancelled = r.cancel.load(std::memory_order_acquire) && !r.committing.load(std::memory_order_acquire);
    if (succeeded && r.exit_code != 0 && !cancelled) {
        r.state.stage = OperationState::Stage::Failed;
        r.state.error = "\"" + r.state.title + "\" wrote its result and ended with exit code " + std::to_string(r.exit_code);
        return;
    }
    if (const core::json::Value* res = r.last_record.find("result"); res != nullptr) r.state.result = *res;
    if (succeeded) {
        r.state.stage = OperationState::Stage::Succeeded;
    } else if (cancelled) {
        r.state.stage = OperationState::Stage::Cancelled;
        r.state.error = "\"" + r.state.title + "\" was cancelled";
    } else if (recorded) {
        r.state.stage = OperationState::Stage::Failed;
        const core::json::Value* e = r.last_record.find("error");
        r.state.error = e != nullptr && e->type() == core::json::Type::String ? e->as_string() : "\"" + r.state.title + "\" failed without a sentence";
    } else {
        r.state.stage = OperationState::Stage::Failed;
        r.state.error = "\"" + r.state.title + "\" ended with exit code " + std::to_string(r.exit_code) + " and no result" + (r.last_line.empty() ? std::string() : ", its last line: " + r.last_line);
    }
}

bool Operations::poll() {
    bool any = false;
    const auto write_log = [this](core::Severity severity, std::string_view group, std::string_view line) {
        if (log) log(severity, group, line);
        else core::emit(severity, group, line);
    };
    for (std::size_t i = 0; i < runs_.size(); ++i) {
        Run& r = *runs_[i];
        if (r.finished) continue;
        std::vector<std::string> out, err;
        bool ended = false;
        {
            const std::lock_guard<std::mutex> hold(r.mu);
            out.swap(r.out_lines);
            err.swap(r.err_lines);
            ended = r.ended;
        }
        any = any || !out.empty() || !err.empty() || ended;
        if (!r.state.stopping && r.stopping.load(std::memory_order_acquire)) { r.state.stopping = true; any = true; }
        // the child's diagnostics: the CLI writes warnings and errors there alike, so both arrive at Warning
        for (const std::string& line : err) {
            std::string_view subsystem, message;
            if (split_subsystem(line, subsystem, message)) write_log(core::Severity::Warning, subsystem, message);
            else write_log(core::Severity::Warning, r.state.group, line);
        }
        for (const std::string& line : out) {
            if (line.empty()) continue;
            core::json::Value v;
            core::json::ParseError pe;
            if (!core::json::parse(line, v, pe) || v.type() != core::json::Type::Object) {
                write_log(core::Severity::Info, r.state.group, line);
                r.last_line = line;
                continue;
            }
            if (const core::json::Value* p = v.find("progress"); p != nullptr && p->type() == core::json::Type::Object) {
                if (const core::json::Value* s = p->find("step"); s != nullptr && s->type() == core::json::Type::String) {
                    r.state.step = s->as_string();
                    if (!r.committing_step.empty() && r.state.step == r.committing_step) r.state.cancellable = false;
                }
                if (const core::json::Value* d = p->find("done"); d != nullptr && d->is_number()) r.state.done = d->as_uint();
                if (const core::json::Value* t = p->find("total"); t != nullptr && t->is_number()) r.state.total = t->as_uint();
            } else if (const core::json::Value* o = v.find("output"); o != nullptr && o->type() == core::json::Type::String) {
                const core::json::Value* by = v.find("subsystem");
                write_log(core::Severity::Info, by != nullptr && by->type() == core::json::Type::String && !by->as_string().empty() ? std::string_view(by->as_string()) : std::string_view(r.state.group), o->as_string());
            } else if (const core::json::Value* ok = v.find("ok"); ok != nullptr && ok->type() == core::json::Type::Bool) {
                r.last_record = std::move(v);
            }
        }
        if (ended) finish(r);
    }
    if (any) ++revision_;
    return any;
}

bool Operations::wait(std::uint64_t id, int timeout_ms, OperationState& out) {
    const std::int64_t until = timeout_ms < 0 ? -1 : monotonic_ns() + static_cast<std::int64_t>(timeout_ms) * 1'000'000;
    Run* run = nullptr;
    for (auto& r : runs_)
        if (r->state.id == id) run = r.get();
    if (run == nullptr) return false;
    for (;;) {
        (void)poll();
        if (run->finished) { out = run->state; return true; }
        const std::int64_t now = monotonic_ns();
        if (until >= 0 && now >= until) { out = run->state; return false; }
        const std::int64_t slice_ms = until < 0 ? 100 : std::min<std::int64_t>(100, (until - now) / 1'000'000 + 1);
        std::unique_lock<std::mutex> hold(run->mu);
        run->cv.wait_for(hold, std::chrono::milliseconds(slice_ms), [run] { return run->ended || !run->out_lines.empty() || !run->err_lines.empty(); });
    }
}

}  // namespace jage::platform
