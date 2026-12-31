// The prefab documents a window's session holds, so no edit and no view reads one on its thread (manual 14, "Prefabs in memory").
#include "held_prefabs.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
// What a job finds in the files of the held prefabs.
struct PrefabLook {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::map<std::string, scene::FileHashes, std::less<>> had;  // as they were read, none for one whose files count in any case
    std::set<std::string, std::less<>> ahead, changed;
    std::set<std::string, std::less<>> open;  // whose documents stand for their files
    bool timed = false;                       // the clock asked: only what another stamp says is read
    scene::PrefabCache read;
    std::shared_ptr<HeldPrefabs> of;

    // The names, sizes and times of a prefab's files; none is opened.
    std::uint64_t stamp(const std::string& path) const {
        std::string full, error;
        if (root == nullptr || !root->inside(path, full, error)) return 0;
        std::uint64_t out = core::fnv1a64(path);
        for (const std::string& folder : {full, platform::join(full, "objects")}) {
            std::vector<platform::FileInfo> files;
            if (!platform::list_directory(folder, files)) { out = core::hash_combine(out, 1); continue; }
            for (const platform::FileInfo& f : files)
                if (!f.directory) out = core::hash_combine(core::hash_combine(core::hash_combine(out, core::fnv1a64(f.name)), f.size), static_cast<std::uint64_t>(f.modified_ns));
        }
        return out;
    }

    void run() {
        const schema::ReadScope scope("editor");
        if (timed || !had.empty()) {
            for (auto& [path, files] : of->cache.files()) {
                if (open.contains(path)) continue;
                const std::uint64_t now = stamp(path);
                const auto [at, first] = of->stamps.try_emplace(path, now);
                const bool same = !first && std::exchange(at->second, now) == now;
                if (timed && !same) had.try_emplace(path, std::move(files));
            }
        }
        for (const auto& [path, files] : had) {
            const scene::Document* now = read.get(root, path);
            if (now != nullptr ? now->files() != files : !files.empty()) changed.insert(path);
        }
        std::set<std::string, std::less<>> whole = changed;
        whole.insert(ahead.begin(), ahead.end());
        for (const std::string& path : whole) if (const scene::Document* now = read.get(root, path)) read.read_named(root, *now);
    }
};

// A step that writes below the folder of a prefab, forwards or back: what the session holds of them is compared with the files.
class PrefabFilesStep final : public FileParticipant {
public:
    explicit PrefabFilesStep(Session& s) : s_(s) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool, OnChange, std::string&) override { s_.check_prefab_files(); return true; }

private:
    Session& s_;
};

}  // namespace

std::shared_ptr<FileParticipant> prefab_files_step(Session& s, const FilePlan& plan) {
    const scene::Project* const project = s.project();
    if (project == nullptr || !s.in_window()) return nullptr;
    const std::vector<std::string> touched = plan.touched("");  // in order
    std::set<std::string, std::less<>> folders;
    for (const scene::DocumentEntry& e : project->documents()) if (e.kind == "prefab") folders.insert(e.path);
    for (const auto& [path, files] : s.held_prefabs().files()) folders.insert(path);  // one that is missing may come
    for (const std::string& folder : folders) {
        const std::string inside = folder + "/";
        const auto first = std::lower_bound(touched.begin(), touched.end(), inside);
        bool hit = first != touched.end() && first->starts_with(inside);
        for (std::size_t end = folder.size(); !hit && end != std::string::npos && end != 0; end = folder.rfind('/', end - 1)) hit = std::binary_search(touched.begin(), touched.end(), folder.substr(0, end));
        if (hit) return std::make_shared<PrefabFilesStep>(s);
    }
    return nullptr;
}

scene::PrefabCache& Session::held_prefabs() {
    if (held_ == nullptr) held_ = std::make_shared<HeldPrefabs>();
    return held_->cache;
}

void Session::hold_prefab(std::string_view path, std::unique_ptr<scene::Document> doc) {
    if (!in_window()) return;
    held_prefabs().put(path, std::move(doc));
    held_->moved = true;
}

void Session::check_prefab_files(bool follow) {
    if (!in_window() || project_ == nullptr) { if (follow) touch_prefabs(); return; }
    (void)held_prefabs();
    held_->asked = true;
    held_->follow |= follow;
}

void Session::read_prefabs_ahead(const std::vector<std::string>& paths) {
    if (!in_window() || project_ == nullptr) return;
    for (const std::string& path : paths) if (!held_prefabs().knows(path)) held_->ahead.insert(path);
}

bool may_wait(const Session& s) { return s.in_window() && !s.answers_now() && (s.answers_later() || s.beside_frame()); }

struct Session::WaitingTurn::Wait {
    std::optional<CommandResult> answer;
    LaterAnswer next;
    std::function<bool(Session&)> ready;
    std::string name, scene;
    std::shared_ptr<core::json::Value> params;
    CallerMarks caller;
    std::uint64_t project = 0;
    bool seated = false;
    std::shared_ptr<WaitingTurn> turn;
    std::shared_ptr<const assets::detail::ImportWait> imports;

    bool step(Session& to, bool closing, CommandResult& out) {
        const CallerMarksScope as_caller(caller);
        if (next && (seated || !closing)) {
            if (next(to, out)) return true;
            if (!closing) return false;
        }
        if (closing) out = CommandResult::fail(name + ": the project was closed");
        else {
            if (seated && to.seat() == nullptr) return false;
            if (turn != nullptr) {
                if (turn->ended.empty() && !to.files_running().empty()) return false;
                turn->runs = true;
            } else if (imports != nullptr) {
                if (!imports->ready()) return false;
                if (const auto reported = imports->failure(); !reported.empty()) {
                    out = CommandResult::fail(name + ": " + reported);
                    return true;  // the asset reader already reported it
                }
            } else if (!ready(to)) return false;
            if (turn != nullptr && !turn->ended.empty()) out = CommandResult::fail(name + ": " + turn->ended);
            else if (!scene.empty() && (to.active() == nullptr || to.active()->name != scene)) out = CommandResult::fail(name + ": " + scene + " is no longer the active scene");
            else {
                CommandResult made = to.run(name, *params);  // it tells its own failure
                if (made.later) {
                    next = std::move(made.later);
                    return seated && next(to, out);
                }
                out = std::move(made);
                return true;
            }
        }
        if (!next) to.log(core::Severity::Warning, "editor", out.error);
        return true;
    }

    bool advance(Session& to, bool closing, CommandResult* poll = nullptr) {
        CommandResult out;
        if (!step(to, closing, out)) {
            if (poll != nullptr && out.made) poll->made = true;
            return false;
        }
        answer = std::move(out);
        return true;
    }
};

namespace {
CommandResult pending_answer(const std::shared_ptr<Session::WaitingTurn::Wait>& wait) {
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"running", core::json::Value(true)}}));
    r.later = [wait](Session& to, CommandResult& out) {
        if (!wait->answer && wait->seated) wait->advance(to, to.project() == nullptr || to.project_revision() != wait->project, &out);
        if (!wait->answer) return false;
        out = *wait->answer;
        return true;
    };
    return r;
}

CommandResult run_later(Session& s, std::string_view command, std::shared_ptr<core::json::Value> params, std::function<bool(Session&)> ready, std::shared_ptr<Session::WaitingTurn> turn = nullptr,
                        std::shared_ptr<const assets::detail::ImportWait> imports = nullptr) {
    const EditorCommand* const known = find_editor_command(command);
    const auto wait = std::make_shared<Session::WaitingTurn::Wait>();
    wait->name = command;
    if (known != nullptr && known->needs_scene && s.active() != nullptr) wait->scene = s.active()->name;
    wait->params = std::move(params);
    wait->caller = CallerMarks::current();
    wait->project = s.project_revision();
    wait->ready = std::move(ready);
    wait->seated = s.seat() != nullptr;
    wait->turn = std::move(turn);
    wait->imports = std::move(imports);
    if (wait->turn != nullptr) wait->turn->wait = wait;
    // At a seat only the client's own poll may run the command. A window goes on even if nobody asks.
    if (!wait->seated) s.until([wait](Session& to, bool closing) { return wait->advance(to, closing); });
    return pending_answer(wait);
}
}  // namespace

CommandResult Session::WaitingTurn::answer() const {
    const auto work = wait.lock();
    return work != nullptr ? pending_answer(work) : CommandResult::fail(command + ": the command ended");
}

CommandResult after_import(Session& s, const CommandArgs& a, const assets::detail::ImportWait& imports) {
    return run_later(s, a.command, std::make_shared<core::json::Value>(a.params), {}, nullptr, std::make_shared<const assets::detail::ImportWait>(imports));
}

CommandResult run_when(Session& s, std::string_view command, const CommandArgs& a, std::function<bool(Session&)> ready) {
    return run_later(s, command, std::make_shared<core::json::Value>(a.params), std::move(ready));
}

std::shared_ptr<Session::WaitingTurn> last_waiting(Session& s, std::string_view command, std::size_t* count, const CallerMarks* caller) {
    std::shared_ptr<Session::WaitingTurn> last;
    std::erase_if(s.waiting_turns, [](const auto& of) { const auto t = of.lock(); return t == nullptr || t->runs || !t->ended.empty(); });
    for (const auto& of : s.waiting_turns) {
        const std::shared_ptr<Session::WaitingTurn> t = of.lock();
        if (t->command != command) continue;
        if (caller != nullptr && !t->caller.same_call(*caller)) continue;
        last = t;
        if (count != nullptr) ++*count;
    }
    return last;
}

CommandResult in_turn(Session& s, std::string_view command, const CommandArgs& a) {
    const auto merges = [](const core::json::Value& params) { const core::json::Value* const v = params.find("merge"); return v != nullptr && v->type() == core::json::Type::Bool && v->as_bool(); };
    const auto place = [](core::json::Value params) { (void)params.erase("value"); return core::json::write(params); };
    const CallerMarks caller = CallerMarks::current();
    if (const auto t = last_waiting(s, command); t != nullptr && t->caller.same_call(caller) && merges(a.params) && place(*t->params) == place(a.params)) {
        *t->params = a.params;
        return t->answer();
    }
    const auto turn = std::make_shared<Session::WaitingTurn>();
    turn->command = std::string(command);
    turn->params = std::make_shared<core::json::Value>(a.params);
    turn->caller = caller;
    s.waiting_turns.push_back(turn);
    return run_later(s, command, turn->params, {}, turn);
}

std::optional<CommandResult> prefabs_first(Session& s, std::string_view command, const CommandArgs& a, const std::vector<std::string>& paths) {
    if (s.project() == nullptr || s.active() == nullptr || !may_wait(s)) return std::nullopt;
    std::vector<std::string> unread;
    for (const std::string& path : paths) {
        const scene::DocumentEntry* const e = s.project()->document_by_path(path);
        if (e != nullptr && e->kind == "prefab" && s.document(e->name) == nullptr && !s.held_prefabs().knows(path)) unread.push_back(path);
    }
    if (unread.empty()) return std::nullopt;
    s.read_prefabs_ahead(unread);
    return run_when(s, command, a, [unread](Session& to) { return std::ranges::all_of(unread, [&](const std::string& path) { return to.held_prefabs().knows(path); }); });
}

std::optional<CommandResult> documents_first(Session& s, std::string_view command, const CommandArgs& a, std::vector<std::string> names) {
    if (s.project() == nullptr || names.empty() || !may_wait(s)) return std::nullopt;
    std::size_t reading = 0;
    for (const std::string& name : names) reading += s.read_scene_beside(name) ? 0 : 1;
    if (reading == 0) return std::nullopt;
    return run_when(s, command, a, [names = std::move(names)](Session& to) mutable {
        // each is opened as its read ends: one nobody takes is dropped again
        std::erase_if(names, [&](const std::string& name) {
            if (!to.read_scene_beside(name)) return false;
            std::string said_by_the_command;
            (void)to.load_scene(name, false, said_by_the_command);
            return true;
        });
        return names.empty();
    });
}

// Once a frame, between two file steps: what was asked for since the last read goes to one job.
void Session::step_held_prefabs() {
    if (held_ == nullptr || held_->reading || project_ == nullptr || !files_title_.empty()) return;
    // another program's change shows while the window has the focus all the time
    constexpr std::int64_t kBetweenLooks = 2'000'000'000;
    const std::int64_t now = platform::monotonic_ns();
    const bool timed = watch_in_background && now - held_->looked_ns >= kBetweenLooks && !held_->cache.empty();
    if (!held_->asked && held_->ahead.empty() && !timed) return;
    const auto look = std::make_shared<PrefabLook>();
    look->root = project_->resolved_root();
    look->of = held_;
    look->ahead = std::exchange(held_->ahead, {});
    look->timed = timed;
    if (timed) held_->looked_ns = now;
    for (const auto& d : documents_)
        if (const scene::DocumentEntry* const e = d->doc->is_prefab() ? project_->document(d->name) : nullptr; e != nullptr) look->open.insert(e->path);
    if (std::exchange(held_->asked, false)) {
        look->had = held_->cache.files();
        for (const std::string& path : look->open) look->had.erase(path);
        for (const std::string& path : held_->edited) if (const auto it = look->had.find(path); it != look->had.end()) it->second.clear();
    }
    held_->reading = true;
    held_->moved = false;
    const auto take = [look](Session& s) {
        HeldPrefabs* const h = look->of.get();
        if (s.held_.get() != h) return;  // the project went
        h->reading = false;
        if (h->asked || h->moved || !s.files_title_.empty()) {  // the next job reads the files as they are then
            h->asked = h->asked || !look->had.empty();
            h->ahead.insert(look->ahead.begin(), look->ahead.end());
            return;
        }
        std::vector<std::string> differ;
        for (const std::string& path : look->changed) {
            const scene::Document *const was = h->cache.held(path), *const now = look->read.held(path);
            if (was == nullptr ? now != nullptr : now == nullptr || was->content_hash() != now->content_hash()) differ.push_back(path);
            h->cache.take(look->read, path);
            h->edited.erase(path);
        }
        for (const std::string& path : look->ahead) h->cache.take(look->read, path);
        h->cache.take_new(look->read);
        for (const std::string& path : differ) s.touch_prefabs(path);
        if (std::exchange(h->follow, false)) s.touch_prefabs();
    };
    std::string error;
    // a prefab read for the first time can end a wait a panel shows; of the held ones the differing alone are touched
    if (start_background("prefabs.read", {}, [look] { look->run(); }, take, error, look->ahead.empty() ? JobPanels::Leave : JobPanels::Build)) return;
    look->run();
    take(*this);
}

}  // namespace jage::editor
