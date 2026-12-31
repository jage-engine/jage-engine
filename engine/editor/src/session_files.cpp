// File transactions of a session (manual 14): the undo step of one, the question about later edits, the recovery at open.
#include "jage/editor/session_files.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "held_prefabs.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"

namespace jage::editor {
namespace {
class FilesStep;
// The file steps that live, by their effect: a history knows its effects by that type alone.
struct FilesSteps {
    std::mutex mutex;
    std::map<const scene::UndoEffect*, FilesStep*> all;
};
FilesSteps& files_steps() { static FilesSteps* const steps = new FilesSteps; return *steps; }  // never freed: a session that ends with the process still asks it

class FilesStep final : public scene::UndoEffect {
public:
    FilesStep(Session& s, std::shared_ptr<FileTransaction> files, std::size_t weight) : session_(s), files_(std::move(files)), weight_(weight) {
        const std::lock_guard lock(files_steps().mutex);
        files_steps().all.emplace(this, this);
    }
    ~FilesStep() override {
        const std::lock_guard lock(files_steps().mutex);
        files_steps().all.erase(this);
    }
    FilesStep(const FilesStep&) = delete;
    FilesStep& operator=(const FilesStep&) = delete;
    // The step that followed this one becomes a part of it; its own entry is let go.
    [[nodiscard]] bool absorb(FilesStep& newer) {
        if (&newer == this || &session_ != &newer.session_ || ahead_ || newer.ahead_ || files_ == nullptr || newer.files_ == nullptr || !files_->absorb(*newer.files_)) return false;
        weight_ = std::max(weight_, newer.weight_);
        session_.release_beside(std::exchange(newer.files_, nullptr));
        return true;
    }
    bool leads() const noexcept override { return true; }
    bool undo(std::string& error) override { return turn(false, error); }
    bool redo(std::string& error) override { return turn(true, error); }
    bool begin(bool redo, std::function<void()> then) override {
        if (files_ == nullptr || ahead_ || session_.files_choice == FilesChoice::Skip || files_->applied() == redo) return false;
        const bool large = weight_ > Session::kFilesBesideFrame;
        if (large ? !session_.frame_loop || session_.unattended() : !session_.beside_frame() || session_.answers_now()) return false;
        return start(redo, session_.files_choice, std::move(then));
    }

private:
    static OnChange on_change(std::optional<FilesChoice> c) { return c == FilesChoice::Leave ? OnChange::Leave : c == FilesChoice::Replace ? OnChange::Replace : OnChange::Refuse; }
    bool start(bool forward, std::optional<FilesChoice> choice, std::function<void()> then) {
        FileResult r;
        std::unique_ptr<FileRun> run = FileRun::begin(files_, forward, on_change(choice), r);
        if (run == nullptr) return false;  // undo or redo says why
        std::string error;
        return session_.start_file_run(std::move(run), true, forward ? "Redo" : "Undo", [this, keep = files_, forward, choice, then = std::move(then)](Session& s, FileRun& ended) {
            FileResult result;
            (void)ended.end(result);
            if (!result.ok && !choice && result.about_files() && s.ask_changed_files && !s.asks_nobody()) {
                const std::optional<FilesChoice> now = s.ask_changed_files(result.text(), result.changed_since());
                if (!now) { s.file_turn->reason = "cancelled, nothing was changed"; return; }
                if (now != FilesChoice::Skip) { if (!start(forward, now, then)) s.file_turn->reason = why(result); return; }
                note_skipped();
            } else if (!result.ok) { s.file_turn->reason = why(result); return; }
            else {
                note(result, choice);
                s.file_turn->ahead = keep;
                s.file_turn->on_change = on_change(choice);
            }
            ahead_ = true;
            then();
            ahead_ = false;
        }, error, false, weight_ <= Session::kFilesBesideFrame);
    }
    void note(const FileResult& r, std::optional<FilesChoice> choice) {
        for (const std::string& left : r.left) session_.log(core::Severity::Info, "files", left + " keeps its later edit");
        if (choice == FilesChoice::Replace) session_.log(core::Severity::Info, "files", "the content the undo took away lies in cache/recovery/kept/" + files_->kept_id() + "/after until the entry is cleaned");
    }
    void note_skipped() { session_.log(core::Severity::Info, "files", "the files of this step stay as they are"); }
    bool turn(bool forward, std::string& error) {
        if (files_ == nullptr) return true;                    // another step took them into itself
        if (ahead_) { if (files_->applied() == forward) session_.touch("files"); return true; }  // the session restores them on refusal
        if (files_->applied() == forward) return true;         // an undo skipped them
        std::optional<FilesChoice> choice = session_.files_choice;
        FileResult r;
        for (;;) {
            if (choice == FilesChoice::Skip) { note_skipped(); return true; }
            r = forward ? files_->redo(on_change(choice)) : files_->undo(on_change(choice));
            if (r.ok) { note(r, choice); session_.touch("files"); return true; }  // the scene may not change, what shows the files does
            if (choice || !r.about_files() || !session_.ask_changed_files || session_.asks_nobody()) break;
            choice = session_.ask_changed_files(r.text(), r.changed_since());
            if (!choice) { error = "cancelled, nothing was changed"; return false; }
        }
        error = why(r);
        return false;
    }
    static std::string why(const FileResult& r) {
        return r.text() + "\nnothing was changed; " + (r.changed_since() ? "files=leave keeps these files as they are, files=replace takes them along and keeps their content for the way back, " : "") + "files=skip leaves all files of this step as they are and goes on";
    }
    Session& session_;
    std::shared_ptr<FileTransaction> files_;
    bool ahead_ = false;  // the files went ahead beside the frame
    std::size_t weight_;
};
}  // namespace

struct Session::ProjectSteps {
    scene::Document nothing;  // the steps are files alone
    scene::UndoStack undo{nothing};
};

scene::UndoStack& Session::project_stack() {
    if (project_steps_ == nullptr) { project_steps_ = std::make_shared<ProjectSteps>(); project_steps_->undo.set_side(&side_); }
    return project_steps_->undo;
}

const scene::UndoEffect* Session::newest_outside_step() {
    const OpenDocument* d = active();
    if (d == nullptr) return project_steps_ == nullptr || project_steps_->undo.redo_count() != 0 ? nullptr : project_steps_->undo.next_lead(false).get();
    if (in_edited_world(d->name)) {
        const WorldEditing& w = *world_editing_;
        if (!w.redo.empty() || w.undo.empty() || w.undo.back().size() != 1) return nullptr;
        d = document(w.undo.back().front());
    }
    return d == nullptr || d->undo->redo_count() != 0 ? nullptr : d->undo->next_lead(false).get();
}

std::size_t Session::project_steps_dropped() const noexcept { return project_steps_ == nullptr ? 0 : project_steps_->undo.dropped(); }
std::size_t Session::project_steps(bool redo) const noexcept { return project_steps_ == nullptr ? 0 : redo ? project_steps_->undo.redo_count() : project_steps_->undo.undo_count(); }

scene::UndoStack* Session::project_stack(bool redo) {
    if (project_steps(redo) == 0) return nullptr;
    if (redo) return &project_steps_->undo;  // undone after every step of a scene, so given back before any
    const OpenDocument* d = active();
    const std::size_t own = d == nullptr ? 0 : in_edited_world(d->name) ? world_editing_->undo.size() : d->undo->undo_count();
    return own == 0 ? &project_steps_->undo : nullptr;
}

void Session::forget_project_steps() { project_steps_.reset(); }

void Session::join_files(scene::UndoStack& stack, std::size_t count) {
    stack.absorb_leads(count, [](scene::UndoEffect& older, scene::UndoEffect& newer) {
        FilesStep* first = nullptr;
        FilesStep* next = nullptr;
        {
            const std::lock_guard lock(files_steps().mutex);
            const auto& all = files_steps().all;
            if (const auto it = all.find(&older); it != all.end()) first = it->second;
            if (const auto it = all.find(&newer); it != all.end()) next = it->second;
        }
        return first != nullptr && next != nullptr && first->absorb(*next);
    });
}

void Session::release_beside(std::shared_ptr<FileTransaction> files) {
    static std::atomic<std::uint64_t> released{0};
    if (files == nullptr || !frame_loop || !watch_in_background) return;  // without a window it goes with this call
    const auto held = std::make_shared<std::shared_ptr<FileTransaction>>(std::move(files));
    std::string error;
    (void)start_background("files-released-" + std::to_string(++released), {}, [held] { held->reset(); }, {}, error, JobPanels::Leave);
}

std::string Session::drive_away() const {
    std::string why;
    if (project_ != nullptr) (void)project_->drives().there(why);
    return why;
}

FileTransactionHost Session::file_host() {
    FileTransactionHost host;
    host.root = resolved_root();
    if (std::string error; project_ == nullptr || !project_->cache_file(KeptStore::kFolder, host.kept, error)) host.root.reset();
    host.trash = [](const std::string& full, std::string& error) { return platform::move_to_trash(full, nullptr, error); };
    host.refusal = [this]() -> std::string { return project_ == nullptr ? "no project is open" : playing() ? "play mode runs: stop it first" : drive_away(); };
    return host;
}

std::string Session::files_running() const { return !files_title_.empty() ? files_title_ : edit_files_title_; }

std::vector<std::shared_ptr<scene::UndoEffect>> Session::next_leads(bool redo) {
    std::vector<std::shared_ptr<scene::UndoEffect>> leads;
    const OpenDocument* d = active();
    const scene::UndoStack* const own = project_stack(redo);
    if (own == nullptr && d != nullptr && in_edited_world(d->name)) {
        // the parts of the world's step that lead, in the order it turns: a joined one holds its files beside edits of any document
        const auto& steps = redo ? world_editing_->redo : world_editing_->undo;
        const std::size_t n = steps.empty() ? 0 : steps.back().size();
        std::map<std::string_view, std::size_t> taken;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string& name = steps.back()[redo ? i : n - 1 - i];
            const OpenDocument* part = document(name);
            if (part == nullptr) continue;
            if (auto lead = part->undo->next_lead(redo, taken[name]++); lead != nullptr) leads.push_back(std::move(lead));
        }
        return leads;
    }
    if (auto lead = own != nullptr ? own->next_lead(redo) : d != nullptr ? d->undo->next_lead(redo) : nullptr; lead != nullptr) leads.push_back(std::move(lead));
    return leads;
}

std::shared_ptr<scene::UndoEffect> Session::next_lead(bool redo) {
    const std::vector<std::shared_ptr<scene::UndoEffect>> leads = next_leads(redo);
    return leads.empty() ? nullptr : leads.front();
}

bool Session::begin_files_step(bool redo, scene::Result& r) {
    if (files_went_ahead_) return false;
    const auto effect = next_lead(redo);
    if ((saving() || files_client_ || (taking_back_ && !files_turning_)) && effect == nullptr) return false;  // a save writes copies and a client's files are its own: only a step with files waits
    if (!files_title_.empty()) { r.reason = files_title_ + " still changes its files"; r.kept = true; return true; }
    if (effect == nullptr) return false;
    // what follows the files holds their step, whatever becomes of its scene meanwhile; its run looks for a step left open itself
    const auto then = [this, redo, effect, in = active_] { end_files_step(redo, effect, in); };
    std::vector<std::shared_ptr<scene::UndoEffect>> parts = next_leads(redo);
    if (!redo) std::ranges::reverse(parts);
    file_turn = std::make_shared<FileTurn>();
    if ((parts.size() > 1 && scene::joined_effects(std::move(parts))->begin(redo, then)) || effect->begin(redo, then)) {
        if (files_title_.empty() && !file_turn->reason.empty()) { r.kept = true; r.reason = file_turn->reason; }
        else r.ok = r.running = true;
        return true;
    }
    settle_open_steps(true);  // it may change the documents and their steps
    return false;
}

// In the scene the step was begun in, whichever is active by now.
void Session::end_files_step(bool redo, const std::shared_ptr<scene::UndoEffect>& effect, const std::string& in) {
    const SelectionMark stood = selection_mark();
    const auto shows = [&](const std::string& name) { if (name != active_ && (name.empty() || document(name) != nullptr)) activate(name); return name == active_; };
    if (shows(in) && next_lead(redo) == effect) {
        files_went_ahead_ = true;
        scene::Result result = redo ? this->redo() : undo();
        files_went_ahead_ = false;
        if (!result.ok) file_turn->reason = std::move(result.reason);
    } else file_turn->reason = std::string(redo ? "redo" : "undo") + ": the step is gone from the history";
    auto files = std::move(file_turn->ahead);
    if (files != nullptr && !file_turn->reason.empty()) restore_files_step(redo, std::move(files));
    if (in != stood.document && shows(stood.document)) { select(stood.ids, stood.primary); touch("scene"); }
}

void Session::restore_files_step(bool redo, std::shared_ptr<FileTransaction> files) {
    const auto failed = [turn = file_turn](const std::string& why) { turn->reason += "; could not restore the files: " + why; };
    const OnChange on = file_turn->on_change == OnChange::Leave ? OnChange::Leave : OnChange::Refuse;
    FileResult refused;
    std::unique_ptr<FileRun> run = FileRun::begin(std::move(files), !redo, on, refused);
    if (run == nullptr) { failed(refused.text()); return; }
    const auto restored = [failed](Session& s, FileRun& ended) {
        FileResult result;
        (void)ended.end(result);
        if (!result.ok) failed(result.text());
        s.touch("files");
    };
    std::string error;
    if (!run_files_job(std::move(run), true, "Restore files", restored, error, false, false, FileJob::Restore)) failed(error);
}

void Session::stop_yielding_files() {
    const std::shared_ptr<core::Work> work = files_yield_.lock();
    if (work == nullptr || files_title_.empty()) return;
    work->cancel();
    // what waited for it was meant for the scene that goes
    for (const auto& of : waiting_turns)
        if (const auto turn = of.lock(); turn != nullptr && !turn->runs) turn->ended = files_title_ + " was stopped by a scene that closes or is read again, so what waited for it did not run";
}

void Session::finish_files_step() {
    while (files_turning_ && background_running("files")) {
        stop_yielding_files();
        finish_background_job("files");
    }
}

bool Session::beside_frame() const noexcept { return frame_loop && watch_in_background && (!unattended() || beside_ != 0); }
bool Session::goes_beside(Aside how) const noexcept { return !(how.edits && (replaying() || answers_now())) && (beside_frame() || (how.client && client_beside())); }

bool Session::look_beside_frame(std::string title, std::function<void(core::Work&)> look, std::function<void(Session&, bool cancelled)> then, std::string& error, bool client) {
    return look_beside_frame(std::move(title), std::move(look), std::move(then), error, Aside{.client = client});
}

bool Session::look_beside_frame(std::string title, std::function<void(core::Work&)> look, std::function<void(Session&, bool cancelled)> then, std::string& error, Aside how) {
    if (!files_title_.empty()) { error = files_refusal(); return false; }
    const auto work = std::make_shared<core::Work>(title, how.stops);
    if (!goes_beside(how)) { look(*work); then(*this, false); return true; }
    const bool client = how.client && client_beside();
    if (how.edits) { flush_world_rehome(false); settle_open_steps(true); }
    Seat* const asker = how.edits && how.client ? seat_ : nullptr;
    const std::weak_ptr<std::string> there = asker != nullptr ? asker->away : nullptr;
    if (!start_background("files", title, [look = std::move(look), work] { look(*work); }, [work, asker, there, then = std::move(then)](Session& s) {
            s.files_title_.clear();
            s.files_client_ = s.files_turning_ = false;
            s.files_yield_.reset();
            {
                const SeatScope as_asked(s, there.expired() ? nullptr : asker);
                then(s, work->cancelled() || s.closing_files_);
            }
            s.start_next_save();
        }, error)) return false;
    files_title_ = std::move(title);
    files_client_ = client && !how.edits;  // else the person's undo of plain edits goes on
    files_turning_ = how.edits;
    if (how.yields) files_yield_ = work;
    touch("files");
    return true;
}

std::string Session::edit_refusal() const { return files_turning_ ? files_refusal(": edit when it is done") : std::string(); }

bool Session::start_file_run(std::unique_ptr<FileRun> run, bool turning, std::string title, std::function<void(Session&, FileRun&)> then, std::string& error, bool client, bool small) {
    return run_files_job(std::move(run), turning, std::move(title), std::move(then), error, client, small, FileJob::Start);
}

bool Session::run_files_job(std::shared_ptr<FileRun> shared, bool turning, std::string title, std::function<void(Session&, FileRun&)> then, std::string& error, bool client, bool small, FileJob job) {
    if (!files_title_.empty()) { error = files_refusal(); return false; }
    const auto work = std::make_shared<core::Work>(title, job != FileJob::Restore);
    shared->watch([work](std::string_view stage, std::size_t done, std::size_t of) { work->step(stage, done, of); }, [work] { return work->cancelled(); });
    const auto end = [shared, then](Session& s) {
        s.files_title_.clear();
        s.files_turning_ = s.files_client_ = s.files_small_ = s.files_on_job_ = false;
        then(s, *shared);
        s.start_next_save();
    };
    // a step a killed editor left open is looked for by the job, as a save does: found, nothing runs before the window's thread took it back
    const auto open = std::make_shared<std::atomic<bool>>(false);
    FileTransactionHost store;
    store.kept = file_host().kept;
    const auto files = [shared, open, store, job] {
        if (job == FileJob::Start && !store.kept.empty() && FileTransaction::left_open(store)) { open->store(true, std::memory_order_release); return; }
        shared->files();
    };
    // the states in memory follow between two frames, the journal's end is flushed beside them
    files_on_job_ = true;
    if (!start_background("files", title, files, [shared, end, title, open, turning, then, client, small](Session& s) {
            std::string why;
            if (open->load(std::memory_order_acquire)) {
                s.files_title_.clear();
                s.files_turning_ = s.files_client_ = s.files_small_ = s.files_on_job_ = false;
                (void)s.settle_open_steps(true);  // what could not go back refuses the run by itself
                if (!turning && s.run_files_job(shared, turning, title, then, why, client, small, FileJob::Settled)) return;
                end(s);
                // the settle may have read its scene again, and its step with it: a person asks once more
                if (turning && s.file_turn != nullptr) s.file_turn->reason = "a step that an editor had left unfinished was taken back first, nothing else was changed: ask again";
                return;
            }
            shared->turn_states();
            if (!s.start_background("files", title, [shared] { shared->write_end(); }, end, why)) end(s);
        }, error)) { files_on_job_ = false; return false; }
    files_title_ = std::move(title);
    files_turning_ = turning;
    files_client_ = client;
    files_small_ = small;
    touch("files");
    return true;
}

// Makes the step of a run whose files are in place, with its scene command.
scene::Result Session::end_files(FileRun& run, FileResult& files, std::string_view scene, const FilesCommand& make, std::size_t weight) {
    scene::Result r;
    const std::shared_ptr<FileTransaction> done = run.end(files);
    if (done == nullptr) { r.reason = files.text(); return r; }
    for (const std::string& left : files.left) log(core::Severity::Info, "files", left + " changed in the meantime and stays");
    r.ok = true;
    const auto step = std::make_shared<FilesStep>(*this, done, weight);
    OpenDocument* d = make ? document(scene) : (!scene.empty() && document(scene) != nullptr ? document(scene) : active());
    const std::optional<scene::Command> command = make && d != nullptr ? make(*d->doc) : std::nullopt;
    if (make && (d == nullptr || command)) {
        if (d == nullptr) { r.ok = false; r.reason = "the scene " + std::string(scene) + " was closed"; } else r = apply_in(scene, *command, step);
        if (!r.ok) if (const FileResult back = done->undo(); !back.ok) r.reason += "; its files could not be taken back: " + back.text();
        return r;
    }
    if (d == nullptr) {
        r = project_stack().apply(scene::cmd_batch({}), false, step);
        touch("files");
        return r;
    }
    const std::size_t steps = d->undo->steps_made();
    r = d->undo->apply(scene::cmd_batch({}), false, step);
    note_world_edit(*d, steps, false, scene::cmd_batch({}), {});
    touch("files");
    return r;
}

std::unique_ptr<FileRun> Session::begin_files(FilePlan plan, FileResult& files, bool with_command, scene::Result& r, bool settle) {
    files = {};
    const auto refuse = [&](std::string reason) { files.problems.push_back({plan.what, reason, false}); r.reason = files.text(); return nullptr; };
    const FileTransactionHost host = file_host();
    if (host.root == nullptr) return refuse("no project is open");
    if (with_command && active() == nullptr) return refuse("no scene is active");
    if (!files_title_.empty()) return refuse(files_refusal());
    if (settle) settle_open_steps(true);  // else the run's job looks for a step left open
    if (auto prefabs = prefab_files_step(*this, plan)) plan.with(std::move(prefabs));
    std::unique_ptr<FileRun> run = FileRun::begin(host, std::move(plan), files);
    if (run == nullptr) r.reason = files.text();
    return run;
}

namespace {
Session::FilesCommand command_of(const scene::Command* command) {
    if (command == nullptr) return nullptr;
    return [c = *command](const scene::Document&) { return std::optional<scene::Command>(c); };
}
}  // namespace

scene::Result Session::apply_files(const FilePlan& plan, FileResult& files, const scene::Command* command) { return apply_files(plan, files, command_of(command)); }

scene::Result Session::apply_files(const FilePlan& plan, FileResult& files, FilesCommand command) {
    flush_world_rehome(false);
    scene::Result r;
    const std::unique_ptr<FileRun> run = begin_files(plan, files, command != nullptr, r, true);
    if (run == nullptr) return r;
    run->files();
    return end_files(*run, files, std::string(active_), command, plan.weight());
}

void Session::run_client_files(FilePlan plan, FilesDone done) {
    const std::size_t weight = (plan.beside ? kFilesBesideFrame : 0) + plan.weight();
    const std::string title = plan.what;
    scene::Result r;
    FileResult files;
    flush_world_rehome(false);
    std::unique_ptr<FileRun> run = begin_files(std::move(plan), files, false, r, false);
    if (run == nullptr) { done(*this, r, files); return; }
    const auto after = std::make_shared<FilesDone>(std::move(done));
    if (!start_file_run(std::move(run), false, title, [after, weight](Session& s, FileRun& ended) { FileResult f; const scene::Result made = s.end_files(ended, f, {}, nullptr, weight); (*after)(s, made, f); }, r.reason, true)) (*after)(*this, r, files);
}

void Session::run_files(FilePlan plan, std::optional<scene::Command> command, FilesDone done) {
    run_files(std::move(plan), std::string(active_), command_of(command ? &*command : nullptr), std::move(done));
}

void Session::run_files(FilePlan plan, std::string scene, FilesCommand command, FilesDone done) {
    const std::string title = plan.what;
    const std::size_t weight = (plan.beside ? kFilesBesideFrame : 0) + plan.weight();
    scene::Result r;
    FileResult files;
    // a step of one small file flushes the disk three times, more than half a frame: in a window none is made on it
    const bool at_once = !frame_loop || (unattended() && beside_ == 0) || (plan.weight() <= kFilesBesideFrame && (!beside_frame() || answers_now()));
    if (at_once) flush_world_rehome(false);
    std::unique_ptr<FileRun> run = begin_files(std::move(plan), files, command != nullptr, r, at_once);
    if (run != nullptr && at_once) {
        run->files();
        r = end_files(*run, files, scene, command, weight);
    }
    if (run == nullptr || at_once) { done(*this, r, files); return; }
    const auto after = std::make_shared<FilesDone>(std::move(done));
    if (!start_file_run(std::move(run), false, title, [after, scene = std::move(scene), command = std::move(command), weight, side = side_](Session& s, FileRun& ended) { FileResult f; const std::string own = std::exchange(s.side_, side); const scene::Result made = s.end_files(ended, f, scene, command, weight); s.side_ = own; (*after)(s, made, f); }, r.reason, false, weight <= kFilesBesideFrame)) (*after)(*this, r, files);
}

std::vector<FileTransaction::Recovered> recover_files(std::string_view folder) {
    FileTransactionHost host;
    host.kept = platform::join(platform::join(folder, "cache"), KeptStore::kFolder);
    if (!platform::is_directory(host.kept) || !platform::read_only_root(folder).empty()) return {};
    host.root = std::make_shared<const platform::ResolvedRoot>(std::string(folder));
    return FileTransaction::recover(host);
}

void tell_recovery(Session& s, const std::vector<FileTransaction::Recovered>& recovered, std::optional<bool> opens) {
    std::string notice;
    for (const FileTransaction::Recovered& r : recovered) {
        const std::string text = FileTransaction::text(r);
        s.log(r.result.ok ? core::Severity::Warning : core::Severity::Error, "files", text);
        if (r.unread && s.ask_give_up && opens.value_or(s.has_project()) && !s.asks_nobody()) {
            if (opens.has_value() || !s.ask_give_up(text)) continue;
            const FileTransaction::GivenUp given = FileTransaction::give_up(s.file_host(), r.id);
            s.log(given.ok ? core::Severity::Warning : core::Severity::Error, "files", FileTransaction::text(given));
            continue;
        }
        notice += (notice.empty() ? "" : "\n\n") + text;
    }
    if (!notice.empty() && s.tell_recovered && !s.asks_nobody()) s.tell_recovered(notice);
}

void Session::clear_leftovers() {
    if (project_ == nullptr || background_running(kLeftoversJob) || !platform::read_only_root(project_->folder()).empty()) return;
    struct Look { FileTransactionHost host; std::atomic<bool> stop{false}; FileTransaction::Cleared cleared; };
    const auto look = std::make_shared<Look>();
    look->host.root = resolved_root();
    std::string error;
    if (!project_->cache_file(KeptStore::kFolder, look->host.kept, error)) return;
    stop_leftovers_ = std::shared_ptr<std::atomic<bool>>(look, &look->stop);
    const auto work = [look] {
        (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);  // it reads the names of the whole project while a person begins
        const auto stopped = [&] { return look->stop.load(std::memory_order_acquire); };
        look->cleared = FileTransaction::clear_leftovers(look->host, FileTransaction::leftovers(look->host, stopped), stopped);
    };
    const auto told = [look](Session& s) {
        const auto [removed, refused] = look->cleared;
        if (removed + refused == 0) return;
        std::string text = "removed " + std::to_string(removed) + (removed == 1 ? " unfinished file" : " unfinished files") + " that a killed save had left beside the project's files (<file>.tmp-<number>)";
        if (refused != 0) text += "; " + std::to_string(refused) + " could not be removed, the next opening tries again";
        s.log(refused == 0 ? core::Severity::Info : core::Severity::Warning, "files", text);
    };
    if (!start_background(kLeftoversJob, {}, work, told, error, JobPanels::Leave)) log(core::Severity::Warning, "files", "unfinished files of a killed save were not looked for: no thread started");
}

// Before documents are read or saved: a step cut short, in this session too, goes back first. Only a document whose content made the step
// goes on as it is; any other one that changed with it is read again when it has no edits, else the save asks.
bool Session::settle_open_steps(bool before_save) {
    finish_open_edit();
    finish_edit_files();
    if (settling_ || project_ == nullptr) return true;
    finish_restoring();
    if (!files_title_.empty()) return true;
    const FileTransactionHost host = file_host();
    if (host.root == nullptr || !FileTransaction::left_open(host)) return true;
    if (!before_save && in_window() && !files_held_elsewhere().empty()) return false;  // it is not left, it runs
    const DocumentFiles before = document_files();
    std::vector<FileTransaction::Recovered> recovered = before_save ? FileTransaction::settle(host) : FileTransaction::recover(host);
    if (!before_save) std::erase_if(recovered, [&](const FileTransaction::Recovered& r) { return !r.result.ok && !told_open_.insert(r.id).second; });
    take_settled(before, recovered);
    return !FileTransaction::left_open(host);
}

Session::DocumentFiles Session::document_files() const {
    DocumentFiles out;
    for (const auto& d : documents_) out.emplace_back(d->name, disk_files(d->name, nullptr));
    return out;
}

void Session::take_settled(const DocumentFiles& before, const std::vector<FileTransaction::Recovered>& recovered) {
    settling_ = true;
    for (const auto& [name, was] : before) {
        OpenDocument* d = document(name);
        scene::FileHashes now = disk_files(name, nullptr);
        if (d == nullptr || now == was) continue;
        const auto hash_in = [](const scene::FileHashes& all, const std::string& file) { const auto it = all.find(file); return it != all.end() ? it->second : 0; };
        const auto own = [&](const std::string& file) { return hash_in(was, file) == hash_in(d->known, file) || d->tried.contains({file, hash_in(was, file)}); };
        const auto names = [&](const auto& kv) { return own(kv.first); };
        if (!std::all_of(was.begin(), was.end(), names) || !std::all_of(d->known.begin(), d->known.end(), names)) continue;  // another program's edit: the save asks
        if (!d->tried.empty()) { d->known = std::move(now); continue; }
        if (std::string error; !d->dirty && !reload_scene(name, error)) log(core::Severity::Error, "editor", error);
    }
    settling_ = false;
    entries_recovered(*this, recovered);
    tell_recovery(*this, recovered);
    open_step_why_.clear();
    for (const FileTransaction::Recovered& r : recovered) if (!r.result.ok) open_step_why_ += (open_step_why_.empty() ? "" : "\n") + r.result.text();
}

bool read_guarded_file(const Session& s, std::string_view relative, std::string& bytes, std::optional<core::ContentHash>& hash, std::string& error) {
    bytes.clear();
    hash.reset();
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr) { error = "no project is open"; return false; }
    std::string full;
    if (!resolve_project_file(*root, relative, full, error, false)) return false;
    if (s.pending_edit_file(relative, bytes, hash)) return true;
    if (!platform::exists(full)) return true;
    std::vector<std::uint8_t> raw;
    if (!platform::read_file(full, raw)) { error = "cannot read " + std::string(relative); return false; }
    bytes.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    hash = core::content_hash(bytes);
    return true;
}

bool write_guarded_files(Session& s, std::string title, std::vector<GuardedWrite> writes, std::string& error, const GuardedOptions& options) {
    if (!s.has_project()) { error = "no project is open"; return false; }
    FilePlan plan(std::move(title));
    plan.passing = !options.undoable && options.passing;
    plan.replaces = options.replaces;
    if (!options.new_folder.empty()) plan.make_new_folder(options.new_folder);
    for (GuardedWrite& w : writes) {
        if (w.remove) plan.remove(std::move(w.path), w.read_as);
        else plan.write(std::move(w.path), std::move(w.bytes), w.read_as);
    }
    if (options.scan_assets) plan.with(scanned_state(s, plan));
    for (const std::shared_ptr<FileParticipant>& p : options.participants) if (p != nullptr) plan.with(p);
    if (options.undoable) {
        FileResult files;
        const scene::Result r = s.apply_files(plan, files, options.command);
        if (!r.ok) { error = files.problems.empty() ? r.reason : files.text(); return false; }
        return true;
    }
    s.finish_edit_files();
    if (const std::string busy = s.files_running(); !busy.empty()) { error = busy + " still changes its files"; return false; }
    (void)s.settle_open_steps(true);
    FileTransactionHost host = s.file_host();
    if (host.root == nullptr) { error = "no project is open"; return false; }
    if (options.allow_play) host.refusal = [&s]() -> std::string { return !s.has_project() ? "no project is open" : s.drive_away(); };
    FileResult files;
    const std::shared_ptr<FileTransaction> done = FileTransaction::apply(host, std::move(plan), files);
    if (done == nullptr) { error = files.text(); return false; }
    if (options.kept_id != nullptr) *options.kept_id = done->kept_id();
    if (options.transaction != nullptr) *options.transaction = done;
    return true;
}

bool write_guarded_file(Session& s, std::string title, std::string path, std::string bytes, std::optional<core::ContentHash> read_as, std::string& error, const GuardedOptions& options) {
    std::vector<GuardedWrite> writes;
    writes.push_back(GuardedWrite{std::move(path), std::move(bytes), read_as, false});
    return write_guarded_files(s, std::move(title), std::move(writes), error, options);
}

bool write_guarded_file(Session& s, std::string title, std::string path, std::span<const std::uint8_t> bytes, std::optional<core::ContentHash> read_as, std::string& error, const GuardedOptions& options) {
    return write_guarded_file(s, std::move(title), std::move(path), std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), read_as, error, options);
}

bool write_guarded_output(Session& s, std::string title, std::string_view value, std::span<const std::uint8_t> bytes, std::string& out_file, std::string& error, bool allow_replace) {
    std::string rel;
    bool inside_project = false;
    if (!platform::is_absolute(value)) {
        if (!project_path(s, {}, value, out_file, error)) return false;
        if (!s.resolved_root()->relative_of(out_file, rel, error)) return false;
        inside_project = true;
    } else {
        const auto root = s.resolved_root();
        std::string ignored;
        if (root != nullptr && !(core::mcp_call() && (platform::has_parent_segment(value) || platform::backslash_in_name(value))) &&
            root->relative_of(value, rel, ignored) && !rel.empty()) {
            if (!resolve_project_file(*root, rel, out_file, error, true)) return false;
            inside_project = true;
        } else {
            if (!caller_path(s, {}, value, Reach::Write, out_file, error)) return false;
        }
    }
    if (!inside_project) return write_project_output(s, value, bytes, out_file, error, true);
    std::string prev;
    std::optional<core::ContentHash> before;
    if (!read_guarded_file(s, rel, prev, before, error)) return false;
    if (before.has_value() && !allow_replace) {
        if (s.ask_overwrite && !s.asks_nobody()) {
            if (!s.ask_overwrite(rel + " already exists on disk. Keep the existing file and write over it?")) {
                error = "cancelled, " + rel + " was not changed";
                return false;
            }
        } else {
            error = rel + " already exists";
            return false;
        }
    }
    GuardedOptions opts;
    opts.passing = false;
    opts.allow_play = true;
    return write_guarded_file(s, std::move(title), rel, bytes, before, error, opts);
}

bool write_guarded_output(Session& s, std::string title, std::string_view value, std::string_view text, std::string& out_file, std::string& error, bool allow_replace) {
    return write_guarded_output(s, std::move(title), value, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), out_file, error, allow_replace);
}

CacheStageFolder::~CacheStageFolder() {
    if (!path_.empty()) (void)platform::remove_directory(path_);
}

bool CacheStageFolder::open(const Session& s, std::string_view prefix, std::string& error) {
    if (!path_.empty()) { (void)platform::remove_directory(path_); path_.clear(); }
    if (s.project() == nullptr) { error = "no project is open"; return false; }
    static std::atomic<std::uint64_t> seq{0};
    const std::string rel = std::string(prefix) + "-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(++seq);
    std::string dir;
    if (!s.project()->cache_file(rel, dir, error)) return false;
    if (!platform::create_directories(dir)) { error = "cannot create staging folder " + dir; return false; }
    path_ = std::move(dir);
    return true;
}

}  // namespace jage::editor
