// The undo step of a command that changes project files, project.json or import settings (manual 14, "What an undo takes back").
#include "edit_step.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"

namespace jage::editor {
using core::json::Value;

namespace {
// `path` below the settings; profile: empty for the project's own; null: the key is absent. `had` and `has`: how many of the objects on the
// way there were before and after, so an undo takes the ones the step made along.
struct SettingChange { std::string profile; std::vector<std::string> path; Value before, after; std::size_t had = 0, has = 0; };
struct ShipFlags {
    bool boot = false, ship = false, ship_development = false;
    bool operator==(const ShipFlags&) const = default;
};
ShipFlags flags_of(const scene::DocumentEntry& d) { return {d.boot, d.ship, d.ship_development}; }
struct ShipChange { std::string name; ShipFlags before, after; };
struct ImportState { Value settings; std::vector<assets::SubAssetAlias> aliases; };
struct ImportChange { assets::AssetId id; ImportState before, after; };

bool same(const Value& a, const Value& b) { return core::json::write(a) == core::json::write(b); }
bool same(const ImportState& a, const ImportState& b) {
    return same(a.settings, b.settings) && std::ranges::equal(a.aliases, b.aliases, [](const auto& x, const auto& y) { return x.name == y.name && x.of == y.of; });
}

std::optional<ImportState> import_now(Session& s, assets::AssetId id) {
    const assets::Database* db = s.assets();
    const auto manifest = db != nullptr ? db->manifest_snapshot() : nullptr;
    const assets::ManifestEntry* e = manifest != nullptr ? manifest->find(id) : nullptr;
    if (e == nullptr) return {};
    return ImportState{e->settings, e->aliases};
}

Value* settings_of(scene::Project& p, const std::string& profile) {
    if (profile.empty()) return &p.settings();
    for (scene::Profile& x : p.profiles()) if (x.name == profile) return &x.settings;
    return nullptr;
}

const Value* child(const Value& of, const std::string& key) { return of.type() == core::json::Type::Object ? of.find(key) : nullptr; }

Value value_at(const Value& settings, std::span<const std::string> path) {
    const Value* at = &settings;
    for (const std::string& key : path) if (at = child(*at, key); at == nullptr) return {};
    return *at;
}

// Null takes the value out, with the objects around it that are left empty beyond the `stay` outermost ones.
void put_value(Value& in, std::span<const std::string> path, const Value& to, std::size_t stay) {
    if (in.type() != core::json::Type::Object) in = Value(core::json::Object{});
    const std::string& key = path.front();
    if (path.size() == 1) { if (to.is_null()) (void)in.erase(key); else in.set(key, to); return; }
    const Value* found = in.find(key);
    if (found == nullptr && to.is_null()) return;
    Value inner = found != nullptr ? *found : Value(core::json::Object{});
    put_value(inner, path.subspan(1), to, stay > 0 ? stay - 1 : 0);
    if (stay == 0 && to.is_null() && inner.as_object().empty()) (void)in.erase(key); else in.set(key, std::move(inner));
}

// The single values that differ, so a later change of another value of the same table stands in no undo's way.
void changed_settings(const std::string& profile, const Value& before, const Value& after, std::vector<std::string>& path, std::size_t had, std::size_t has, std::vector<SettingChange>& out) {
    using core::json::Type;
    if (same(before, after)) return;
    // the next id of a sorting layer only rises: an id is given once, whatever is undone
    if (path.size() == 2 && path[0] == "sprites" && path[1] == "next_sorting_layer_id") return;
    const auto table = [](const Value& v, const Value& other) { return v.type() == Type::Object || (v.is_null() && other.type() == Type::Object && !other.as_object().empty()); };
    if (!table(before, after) || !table(after, before)) { if (!path.empty()) out.push_back({profile, path, before, after, had, has}); return; }
    const std::size_t above = path.empty() ? 0 : path.size() - 1;
    if (before.type() == Type::Object && had == above) had = path.size();
    if (after.type() == Type::Object && has == above) has = path.size();
    const auto into = [&](const std::string& key) {
        const Value *was = child(before, key), *is = child(after, key);
        path.push_back(key);
        changed_settings(profile, was != nullptr ? *was : Value(), is != nullptr ? *is : Value(), path, had, has, out);
        path.pop_back();
    };
    if (before.type() == Type::Object) for (const auto& [key, v] : before.as_object()) into(key);
    if (after.type() == Type::Object) for (const auto& [key, v] : after.as_object()) if (child(before, key) == nullptr) into(key);
}

std::string spoken(const SettingChange& c) {
    std::string out;
    for (const std::string& key : c.path) out += (out.empty() ? "" : ".") + key;
    return out;
}

// An open document's own file goes back through its scene, never under it.
std::string open_scene_of(Session& s, const std::string& path) {
    if (s.project() == nullptr) return {};
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        std::string at, ignored;
        if (d != nullptr && s.project()->scene_relative(d->name, at, ignored) && (path == at || path.starts_with(at + "/"))) return d->name;
    }
    return {};
}

std::string describe_problems(const FileResult& r) {
    if (!r.changed_since()) return r.text();
    std::string out;
    for (const FileProblem& p : r.problems) out += (out.empty() ? "" : "\n") + p.path + " was changed since";
    return out;
}

void push_unique(std::vector<std::string>& into, const std::string& path) {
    if (std::ranges::find(into, path) == into.end()) into.push_back(path);
}
}  // namespace

struct EditStep::State final : scene::UndoEffect {
    State(Session& session, std::string title, std::string key) : s(session), title_(std::move(title)), join(std::move(key)) {}

    [[nodiscard]] bool leads() const noexcept override { return true; }
    [[nodiscard]] std::string_view title() const noexcept override { return title_; }
    bool undo(std::string& error) override { return turn(false, error); }
    bool redo(std::string& error) override { return turn(true, error); }

    // Layouts and presets are the user's own: such a step touches none of the project's files.
    [[nodiscard]] bool writes_outside() const noexcept override { return has_file_writes || !txs.empty() || !settings.empty() || !ships.empty() || !imports.empty(); }
    [[nodiscard]] std::size_t bytes() const noexcept override { return 0; }

    bool turn(bool forward, std::string& error) {
        s.finish_edit_files();
        if (!txs.empty() && s.files_choice == FilesChoice::Skip) return true;
        bool turned_files = false;
        if (!txs.empty()) {
            const bool any_to_turn = std::ranges::any_of(txs, [&](const std::shared_ptr<FileTransaction>& tx) { return tx->applied() != forward; });
            if (any_to_turn) {
                for (const std::string& path : paths) {
                    if (const std::string scene = open_scene_of(s, path); !scene.empty()) {
                        error = path + " belongs to " + scene + ", which is open: close it first, or files=skip steps past the files";
                        return false;
                    }
                }
                const auto on_change = [](std::optional<FilesChoice> c) {
                    return c == FilesChoice::Leave ? OnChange::Leave : c == FilesChoice::Replace ? OnChange::Replace : OnChange::Refuse;
                };
                const auto run_all = [&](OnChange mode, FileResult& out) -> bool {
                    out = {};
                    std::vector<std::shared_ptr<FileTransaction>> done_list;
                    const std::size_t n = txs.size();
                    for (std::size_t k = 0; k < n; ++k) {
                        const std::shared_ptr<FileTransaction>& tx = txs[forward ? k : n - 1 - k];
                        if (tx->applied() == forward) continue;
                        FileResult r = forward ? tx->redo(mode) : tx->undo(mode);
                        if (!r.ok) {
                            for (auto it = done_list.rbegin(); it != done_list.rend(); ++it) (void)(forward ? (*it)->undo(OnChange::Replace) : (*it)->redo(OnChange::Replace));
                            out = std::move(r);
                            return false;
                        }
                        out.left.insert(out.left.end(), r.left.begin(), r.left.end());
                        done_list.push_back(tx);
                    }
                    out.ok = true;
                    return true;
                };
                std::optional<FilesChoice> choice = s.files_choice;
                FileResult r;
                for (;;) {
                    if (choice == FilesChoice::Skip) return true;
                    if (run_all(on_change(choice), r)) { turned_files = true; break; }
                    if (choice || !r.about_files() || !s.ask_changed_files || s.asks_nobody()) {
                        error = describe_problems(r) + "\nnothing was changed; " +
                                (r.changed_since() ? "files=leave keeps these files as they are, files=replace takes them along, " : "") +
                                "files=skip steps past the files";
                        return false;
                    }
                    choice = s.ask_changed_files(describe_problems(r), r.changed_since());
                    if (!choice) { error = "cancelled, nothing was changed"; return false; }
                }
            }
        }
        if (!turn_project(forward, error)) {
            if (turned_files) {
                const std::size_t n = txs.size();
                for (std::size_t k = 0; k < n; ++k) {
                    const std::shared_ptr<FileTransaction>& tx = txs[forward ? n - 1 - k : k];
                    if (tx->applied() == forward) (void)(forward ? tx->undo(OnChange::Replace) : tx->redo(OnChange::Replace));
                }
            }
            return false;
        }
        turn_imports(forward);
        std::vector<std::string> listed;
        for (const std::string& p : paths) if (p.starts_with("assets/")) listed.push_back(p.substr(7));
        if (const assets::Database* db = s.assets(); db != nullptr) {
            const auto manifest = db->manifest_snapshot();
            for (const ImportChange& c : imports) if (const assets::ManifestEntry* e = manifest->find(c.id)) listed.push_back(e->path);
            if (std::string why; !listed.empty() && !editor::take_in(s, listed, why)) s.log(core::Severity::Warning, "assets", why);
        }
        if (then) then(s, forward);
        s.touch("files");
        return true;
    }

    // A value somebody set since keeps its later state.
    bool turn_project(bool forward, std::string& error) {
        scene::Project* p = s.project();
        if (settings.empty() && ships.empty()) return true;
        if (p == nullptr) { error = "no project is open"; return false; }
        if (!s.take_project_from_disk(error)) return false;
        const Value held = p->settings();
        const std::vector<scene::Profile> profiles = p->profiles();
        const std::vector<scene::DocumentEntry> documents = p->documents();
        const auto keeps = [&](const std::string& what) { s.log(core::Severity::Warning, "project", title_ + ": " + what + " in project.json keeps its later change"); };
        for (const SettingChange& c : settings) {
            Value* in = settings_of(*p, c.profile);
            if (in == nullptr) continue;
            if (same(value_at(*in, c.path), forward ? c.before : c.after)) put_value(*in, c.path, forward ? c.after : c.before, forward ? c.has : c.had);
            else keeps(spoken(c));
        }
        for (const ShipChange& c : ships)
            for (scene::DocumentEntry& d : p->documents()) {
                if (d.name != c.name) continue;
                if (flags_of(d) != (forward ? c.before : c.after)) { keeps(d.name); continue; }
                const ShipFlags& to = forward ? c.after : c.before;
                d.boot = to.boot;
                d.ship = to.ship;
                d.ship_development = to.ship_development;
            }
        if (!s.save_project(error)) { p->settings() = held; p->profiles() = profiles; p->documents() = documents; return false; }
        if (std::ranges::any_of(settings, [](const SettingChange& c) { return c.path.front() == "sprites"; })) s.sprite_settings_changed();
        if (std::ranges::any_of(settings, [](const SettingChange& c) { return c.path.front() == "renderer" || c.path.front() == "quality"; })) s.renderer_features_changed();
        return true;
    }

    // A later step of the same control goes into this one: its values become what a redo makes, and the start stays.
    bool take_in(State& later) {
        if (later.has_file_writes) has_file_writes = true;
        for (std::shared_ptr<FileTransaction>& tx : later.txs) txs.push_back(std::move(tx));
        for (const std::string& p : later.paths) push_unique(paths, p);
        for (SettingChange& c : later.settings) {
            const auto it = std::ranges::find_if(settings, [&](const SettingChange& x) { return x.profile == c.profile && x.path == c.path; });
            if (it != settings.end()) { it->after = std::move(c.after); it->has = c.has; } else settings.push_back(std::move(c));
        }
        for (ShipChange& c : later.ships) {
            const auto it = std::ranges::find(ships, c.name, &ShipChange::name);
            if (it != ships.end()) it->after = c.after; else ships.push_back(std::move(c));
        }
        for (ImportChange& c : later.imports) {
            const auto it = std::ranges::find(imports, c.id, &ImportChange::id);
            if (it != imports.end()) it->after = std::move(c.after); else imports.push_back(std::move(c));
        }
        if (later.then) then = std::move(later.then);
        return true;
    }

    void turn_imports(bool forward) {
        assets::Database* db = s.assets();
        if (db == nullptr) return;
        const auto hold = s.asset_lock();
        for (const ImportChange& c : imports) {
            const std::optional<ImportState> now = import_now(s, c.id);
            if (!now) continue;
            const ImportState& to = forward ? c.after : c.before;
            // the import itself keeps a former name as an alias, so the settings alone tell a later change
            if (same(now->settings, (forward ? c.before : c.after).settings)) (void)db->set_entry_import(c.id, to.settings, to.aliases);
            else s.log(core::Severity::Warning, "assets", title_ + ": the asset keeps the later change of its import settings");
        }
    }

    GuardedWrite* find_planned(std::string_view path) {
        const auto it = std::ranges::find(planned, path, &GuardedWrite::path);
        return it != planned.end() ? &*it : nullptr;
    }

    Session& s;
    std::string title_, join;
    std::mutex tx_mutex;
    std::vector<GuardedWrite> planned;
    std::vector<std::shared_ptr<FileTransaction>> txs;
    std::vector<std::string> paths;
    bool has_file_writes = false;
    std::vector<SettingChange> settings;
    std::vector<ShipChange> ships;
    std::vector<ImportChange> imports;
    std::function<void(Session&, bool)> then;
    std::optional<Value> settings_before;  // project() was asked for
    std::vector<scene::Profile> profiles_before;
    std::vector<scene::DocumentEntry> documents_before;
    std::string refused;  // project() found a project.json it cannot take in
    bool over = false;
};

EditStep::EditStep(Session& session, std::string title, std::string join) : state_(std::make_shared<State>(session, std::move(title), std::move(join))) {}

EditStep::~EditStep() {
    State& st = *state_;
    if (st.over) return;
    for (auto it = st.txs.rbegin(); it != st.txs.rend(); ++it) (void)(*it)->undo(OnChange::Replace);
    if (scene::Project* p = st.s.project(); p != nullptr && st.settings_before) { p->settings() = *st.settings_before; p->profiles() = st.profiles_before; p->documents() = st.documents_before; }
    for (ImportChange& c : st.imports) if (const auto now = import_now(st.s, c.id)) c.after = *now;
    st.turn_imports(false);
}

bool EditStep::ready(std::string& error) const {
    std::string refused = state_->s.outside_step_refusal();
    if (refused.empty()) return true;
    error = std::move(refused);
    return false;
}

bool EditStep::write(std::string_view path, std::string_view bytes, std::optional<core::ContentHash> read_as, std::string& error) {
    if (!ready(error)) return false;
    if (GuardedWrite* known = state_->find_planned(path); known != nullptr) {
        known->bytes.assign(bytes.data(), bytes.size());
        known->remove = false;
        return true;
    }
    state_->planned.push_back(GuardedWrite{std::string(path), std::string(bytes), read_as, false});
    return true;
}

bool EditStep::write_new(std::string_view path, std::string_view bytes, std::string& error) { return write(path, bytes, std::nullopt, error); }

bool EditStep::remove(std::string_view path, std::optional<core::ContentHash> read_as, std::string& error) {
    if (!ready(error)) return false;
    if (GuardedWrite* known = state_->find_planned(path); known != nullptr) {
        known->bytes.clear();
        known->remove = true;
        return true;
    }
    state_->planned.push_back(GuardedWrite{std::string(path), {}, read_as, true});
    return true;
}

struct Session::PendingEditFiles {
    struct Item {
        std::shared_ptr<EditStep::State> owner;
        std::string title;
        std::vector<GuardedWrite> writes;
        CallerMarks caller;
    };
    std::mutex mutex;
    FileTransactionHost host;
    std::vector<Item> queue;
    std::map<std::string, std::string, std::less<>> latest_bytes;
    std::vector<std::string> errors;
    bool running = false;
};

bool EditStep::start_edit_files_job(Session& s, const std::string& title, std::string& error) {
    const std::shared_ptr<Session::PendingEditFiles>& pending = s.edit_files_;
    const auto work = [pending] {
        for (;;) {
            Session::PendingEditFiles::Item item;
            FileTransactionHost host;
            {
                const std::lock_guard lock(pending->mutex);
                if (pending->queue.empty()) {
                    pending->running = false;
                    return;
                }
                item = std::move(pending->queue.front());
                pending->queue.erase(pending->queue.begin());
                host = pending->host;
            }
            const CallerMarksScope as_caller(item.caller);
            std::shared_ptr<FileTransaction> existing_tx;
            {
                const std::lock_guard lock(item.owner->tx_mutex);
                if (item.owner->txs.size() == 1) existing_tx = item.owner->txs[0];
            }
            bool updated = false;
            if (existing_tx != nullptr && std::ranges::all_of(item.writes, [&](const GuardedWrite& w) { return !w.remove && existing_tx->has_write(w.path); })) {
                std::vector<FileTransaction::WriteUpdate> updates;
                updates.reserve(item.writes.size());
                for (GuardedWrite& w : item.writes) updates.push_back({std::move(w.path), std::move(w.bytes), w.read_as});
                const FileResult ur = existing_tx->update_writes(std::move(updates));
                if (!ur.ok) {
                    const std::lock_guard lock(pending->mutex);
                    pending->errors.push_back(item.title + ": " + ur.text());
                }
                updated = true;
            }
            if (!updated) {
                FilePlan plan(item.title);
                plan.passing = false;
                for (GuardedWrite& w : item.writes) {
                    if (w.remove) plan.remove(std::move(w.path), w.read_as);
                    else plan.write(std::move(w.path), std::move(w.bytes), w.read_as);
                }
                FileResult fr;
                const std::shared_ptr<FileTransaction> done = FileTransaction::apply(host, std::move(plan), fr);
                if (done != nullptr) {
                    const std::lock_guard lock(item.owner->tx_mutex);
                    item.owner->txs.push_back(done);
                } else {
                    const std::lock_guard lock(pending->mutex);
                    pending->errors.push_back(item.title + ": " + fr.text());
                }
            }
        }
    };
    const auto finish = [pending](Session& at) {
        std::vector<std::string> errors;
        bool restart = false;
        std::string next_title;
        {
            const std::lock_guard lock(pending->mutex);
            errors = std::move(pending->errors);
            pending->errors.clear();
            if (!pending->running && !pending->queue.empty()) {
                pending->running = true;
                next_title = pending->queue.front().title;
                restart = true;
            } else if (!pending->running) {
                pending->latest_bytes.clear();
            }
        }
        at.edit_files_title_.clear();
        for (const std::string& e : errors) at.log(core::Severity::Error, "files", e);
        if (restart) {
            std::string why;
            if (!EditStep::start_edit_files_job(at, next_title, why)) at.log(core::Severity::Error, "files", why);
        }
        at.touch("files");
    };
    if (!s.start_background("edit-files", title, work, finish, error)) return false;
    s.edit_files_title_ = title;
    return true;
}

namespace {
std::vector<GuardedWrite> filter_planned(std::vector<GuardedWrite>& planned, std::vector<std::string>& touched) {
    std::vector<GuardedWrite> writes;
    writes.reserve(planned.size());
    for (GuardedWrite& w : planned) {
        if (!w.remove && w.read_as.has_value() && *w.read_as == core::content_hash(w.bytes)) continue;
        touched.push_back(w.path);
        writes.push_back(std::move(w));
    }
    planned.clear();
    return writes;
}
}  // namespace

bool EditStep::queue_edit_files_beside(Session& s, const std::shared_ptr<State>& owner, std::string title, std::vector<std::string>& touched, State& from, std::string& error) {
    std::vector<GuardedWrite> writes = filter_planned(from.planned, touched);
    if (writes.empty()) return true;
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr || s.project() == nullptr) { error = "no project is open"; return false; }
    for (const GuardedWrite& w : writes) {
        std::string full;
        if (!resolve_project_file(*root, w.path, full, error, true)) return false;
    }
    if (s.edit_files_ == nullptr) s.edit_files_ = std::make_shared<Session::PendingEditFiles>();
    const std::shared_ptr<Session::PendingEditFiles>& pending = s.edit_files_;
    bool need_start = false;
    bool appended = false;
    std::vector<GuardedWrite> saved_back;
    std::map<std::string, std::optional<std::string>, std::less<>> prev_latest;
    auto rollback_queued = [&] {
        if (appended && !pending->queue.empty()) pending->queue.pop_back();
        else if (!appended && !pending->queue.empty()) pending->queue.back().writes = std::move(saved_back);
        for (auto& [path, prev] : prev_latest) {
            if (prev.has_value()) pending->latest_bytes[path] = std::move(*prev);
            else pending->latest_bytes.erase(path);
        }
    };
    {
        const std::lock_guard lock(pending->mutex);
        for (const GuardedWrite& w : writes) {
            const auto it = pending->latest_bytes.find(w.path);
            prev_latest.emplace(w.path, it != pending->latest_bytes.end() ? std::optional<std::string>(it->second) : std::nullopt);
            if (w.remove) pending->latest_bytes.erase(w.path);
            else pending->latest_bytes[w.path] = w.bytes;
        }
        const CallerMarks caller = CallerMarks::current();
        if (!pending->queue.empty() && pending->queue.back().owner == owner && pending->queue.back().caller.same_call(caller)) {
            saved_back = pending->queue.back().writes;
            auto& back = pending->queue.back().writes;
            for (GuardedWrite& w : writes) {
                const auto it = std::ranges::find(back, w.path, &GuardedWrite::path);
                if (it != back.end()) {
                    it->bytes = std::move(w.bytes);
                    it->remove = w.remove;
                } else {
                    back.push_back(std::move(w));
                }
            }
        } else {
            pending->queue.push_back({owner, title, std::move(writes), caller});
            appended = true;
        }
        if (!pending->running) {
            FileTransactionHost host = s.file_host();
            if (host.root == nullptr) {
                rollback_queued();
                error = "no project is open";
                return false;
            }
            host.refusal = [drives = s.project()->drives()]() -> std::string { std::string away; (void)drives.there(away); return away; };
            pending->host = std::move(host);
            pending->running = true;
            need_start = true;
        }
    }
    if (need_start) {
        if (s.background_running("edit-files")) s.finish_background_job("edit-files");
        if (!start_edit_files_job(s, title, error)) {
            const std::lock_guard lock(pending->mutex);
            rollback_queued();
            pending->running = false;
            return false;
        }
    }
    owner->has_file_writes = true;
    return true;
}

void Session::finish_edit_files() {
    while (background_running("edit-files")) finish_background_job("edit-files");
}

bool Session::pending_edit_file(std::string_view relative, std::string& bytes, std::optional<core::ContentHash>& hash) const {
    if (edit_files_ == nullptr) return false;
    const std::lock_guard lock(edit_files_->mutex);
    const auto it = edit_files_->latest_bytes.find(relative);
    if (it == edit_files_->latest_bytes.end()) return false;
    bytes = it->second;
    hash = core::content_hash(bytes);
    return true;
}

bool EditStep::flush_files(std::string& error) {
    State& st = *state_;
    if (st.planned.empty()) return true;
    if (!ready(error)) return false;
    st.s.finish_edit_files();
    std::vector<std::string> touched;
    std::vector<GuardedWrite> writes = filter_planned(st.planned, touched);
    if (writes.empty()) return true;
    std::shared_ptr<FileTransaction> tx;
    GuardedOptions opts;
    opts.passing = false;
    opts.allow_play = true;
    opts.transaction = &tx;
    if (!write_guarded_files(st.s, st.title_, std::move(writes), error, opts)) return false;
    if (tx != nullptr) {
        st.txs.push_back(std::move(tx));
        st.has_file_writes = true;
    }
    for (const std::string& p : touched) push_unique(st.paths, p);
    return true;
}

void EditStep::adopt(std::shared_ptr<FileTransaction> tx, std::vector<std::string> paths) {
    if (tx != nullptr) {
        state_->txs.push_back(std::move(tx));
        state_->has_file_writes = true;
    }
    for (const std::string& p : paths) push_unique(state_->paths, p);
}

Value& EditStep::project() {
    scene::Project& p = *state_->s.project();
    if (std::string why; !state_->settings_before && ready(why) && !state_->s.take_project_from_disk(why)) state_->refused = why;
    if (p.settings().type() != core::json::Type::Object) p.settings() = Value(core::json::Object{});
    if (!state_->settings_before) { state_->settings_before = p.settings(); state_->profiles_before = p.profiles(); state_->documents_before = p.documents(); }
    return p.settings();
}

bool EditStep::import_settings(assets::AssetId id, std::string& error) {
    if (!ready(error)) return false;
    if (const auto now = import_now(state_->s, id)) state_->imports.push_back({id, *now, {}});
    return true;
}

void step_by(Session& session, std::string title, std::function<void(Session&, bool)> turn) {
    const auto state = std::make_shared<EditStep::State>(session, std::move(title), std::string());
    state->then = std::move(turn);
    if (const std::string refused = session.add_outside_step(state); !refused.empty()) session.log(core::Severity::Info, "editor", state->title_ + " makes no undo step: " + refused);
}

bool EditStep::keep(std::string& error) {
    if (!flush_files(error)) return false;
    state_->over = true;
    return true;
}

void EditStep::follow(std::function<void(Session&, bool)> then) { state_->then = std::move(then); }

bool EditStep::done(std::string& error) {
    State& st = *state_;
    Session& s = st.s;
    if (!ready(error)) return false;
    if (!st.refused.empty()) { error = st.refused; return false; }

    static struct { const void* document = nullptr; std::weak_ptr<State> step; std::uint64_t gesture = 0; } last;
    const OpenDocument* const d = s.active();
    const void* const at = d != nullptr ? static_cast<const void*>(d->doc.get()) : &s;
    std::shared_ptr<State> first = last.step.lock();
    const bool joining = first != nullptr && !st.join.empty() && first->join == st.join && s.frame_loop && !core::mcp_call() && s.gesture != 0 && last.gesture == s.gesture &&
                         last.document == at && s.newest_outside_step() == first.get();
    const bool can_write_beside = !st.join.empty() && s.gesture != 0 &&
                                  std::ranges::all_of(st.planned, [](const GuardedWrite& w) { return !w.remove && w.read_as.has_value(); });
    const bool beside = s.beside_frame() && !s.answers_now() && can_write_beside;

    bool has_beside_writes = false;
    if (!st.planned.empty()) {
        if (beside) {
            has_beside_writes = std::ranges::any_of(st.planned, [](const GuardedWrite& w) {
                return w.remove || !w.read_as.has_value() || *w.read_as != core::content_hash(w.bytes);
            });
            if (has_beside_writes) st.has_file_writes = true;
            else st.planned.clear();
        } else if (joining) {
            s.finish_edit_files();
            std::vector<std::string> touched;
            std::vector<GuardedWrite> writes = filter_planned(st.planned, touched);
            if (!writes.empty()) {
                std::shared_ptr<FileTransaction> existing_tx = first->txs.size() == 1 ? first->txs[0] : nullptr;
                if (existing_tx != nullptr && std::ranges::all_of(writes, [&](const GuardedWrite& w) { return !w.remove && existing_tx->has_write(w.path); })) {
                    std::vector<FileTransaction::WriteUpdate> updates;
                    updates.reserve(writes.size());
                    for (GuardedWrite& w : writes) updates.push_back({std::move(w.path), std::move(w.bytes), w.read_as});
                    const FileResult ur = existing_tx->update_writes(std::move(updates));
                    if (!ur.ok) { error = ur.text(); return false; }
                    st.has_file_writes = true;
                    for (const std::string& p : touched) push_unique(st.paths, p);
                } else {
                    st.planned = std::move(writes);
                    if (!flush_files(error)) return false;
                }
            }
        } else {
            if (!flush_files(error)) return false;
        }
    }

    if (st.settings_before) {
        scene::Project& p = *s.project();
        std::vector<std::string> path;
        changed_settings({}, *st.settings_before, p.settings(), path, 0, 0, st.settings);
        for (const scene::Profile& was : st.profiles_before)
            if (const Value* is = settings_of(p, was.name); is != nullptr && !was.name.empty()) changed_settings(was.name, was.settings, *is, path, 0, 0, st.settings);
        for (const scene::DocumentEntry& was : st.documents_before)
            for (const scene::DocumentEntry& is : p.documents())
                if (is.name == was.name && flags_of(is) != flags_of(was)) st.ships.push_back({is.name, flags_of(was), flags_of(is)});
        if (!s.save_project(error)) return false;
    }
    for (ImportChange& c : st.imports) if (const auto now = import_now(s, c.id)) c.after = *now;
    std::erase_if(st.imports, [](const ImportChange& c) { return same(c.before, c.after); });
    if (!st.has_file_writes && st.txs.empty() && st.settings.empty() && st.ships.empty() && st.imports.empty()) { st.over = true; return true; }

    if (joining) {
        if (has_beside_writes) {
            std::vector<std::string> touched;
            if (!queue_edit_files_beside(s, first, st.title_, touched, st, error)) return false;
            for (const std::string& p : touched) push_unique(st.paths, p);
        }
        (void)first->take_in(st);
        st.over = true;
        s.touch("edit");
        return true;
    }
    if (has_beside_writes) {
        std::vector<std::string> touched;
        if (!queue_edit_files_beside(s, state_, st.title_, touched, st, error)) return false;
        for (const std::string& p : touched) push_unique(st.paths, p);
    }
    error = s.add_outside_step(state_);
    if (!error.empty()) return false;
    st.over = true;
    last = {at, state_, s.gesture};
    return true;
}

namespace {
void merge_project_changes(const scene::Project& was, const scene::Project& now, scene::Project& target,
                           const std::vector<std::string>& open_docs, std::vector<std::string>& conflicts, std::size_t& merged) {
    const auto is_open = [&](std::string_view name) { return std::ranges::find(open_docs, name) != open_docs.end(); };
    if (was.name() != now.name()) {
        if (target.name() == was.name()) { target.set_name(now.name()); ++merged; }
        else if (target.name() != now.name()) conflicts.emplace_back("name");
    }
    const auto merge_vals = [&](const std::string& prefix, Value& mine, const Value& before, const Value& after) {
        std::vector<SettingChange> changes;
        std::vector<std::string> path;
        changed_settings({}, before, after, path, 0, 0, changes);
        for (const SettingChange& c : changes) {
            if (same(value_at(mine, c.path), c.before)) { put_value(mine, c.path, c.after, c.has); ++merged; }
            else if (!same(value_at(mine, c.path), c.after)) conflicts.push_back(prefix + spoken(c));
        }
    };
    merge_vals("settings.", target.settings(), was.settings(), now.settings());
    const std::vector<std::string> mark{"sprites", "next_sorting_layer_id"};
    if (const Value theirs = value_at(now.settings(), mark), mine = value_at(target.settings(), mark); theirs.is_number() && (!mine.is_number() || theirs.as_double() > mine.as_double())) {
        put_value(target.settings(), mark, theirs, 1);
    }
    const auto profile = [](const scene::Project& p, const std::string& name) {
        const auto it = std::ranges::find(p.profiles(), name, &scene::Profile::name);
        return it != p.profiles().end() ? &*it : nullptr;
    };
    for (const scene::Profile& p : now.profiles()) {
        const auto mine = std::ranges::find(target.profiles(), p.name, &scene::Profile::name);
        const scene::Profile* before = profile(was, p.name);
        if (mine != target.profiles().end()) merge_vals("profiles." + p.name + ".", mine->settings, before != nullptr ? before->settings : Value(), p.settings);
        else if (before == nullptr) { target.profiles().push_back(p); ++merged; }
        else if (!same(before->settings, p.settings)) conflicts.push_back("profiles." + p.name);
    }
    std::erase_if(target.profiles(), [&](const scene::Profile& p) {
        const scene::Profile* before = profile(was, p.name);
        if (before == nullptr || profile(now, p.name) != nullptr) return false;
        if (same(before->settings, p.settings)) { ++merged; return true; }
        conflicts.push_back("profiles." + p.name);
        return false;
    });
    const auto alike = [](const scene::DocumentEntry& a, const scene::DocumentEntry& b) { return a.kind == b.kind && a.path == b.path && flags_of(a) == flags_of(b) && a.persistent == b.persistent; };
    for (const scene::DocumentEntry& e : now.documents()) {
        const auto mine = std::ranges::find(target.documents(), e.name, &scene::DocumentEntry::name);
        const scene::DocumentEntry* before = was.document(e.name);
        if (mine == target.documents().end()) {
            if (before == nullptr) { target.documents().push_back(e); ++merged; }
            else if (!alike(*before, e)) conflicts.push_back("documents." + e.name);
        } else if (before != nullptr && alike(*before, *mine)) {
            if (!alike(*mine, e)) { *mine = e; ++merged; }
        } else if (!alike(*mine, e)) {
            conflicts.push_back("documents." + e.name);
        }
    }
    std::erase_if(target.documents(), [&](const scene::DocumentEntry& e) {
        const scene::DocumentEntry* before = was.document(e.name);
        if (before == nullptr || now.document(e.name) != nullptr) return false;
        if (alike(*before, e) && !is_open(e.name)) { ++merged; return true; }
        if (!alike(*before, e)) conflicts.push_back("documents." + e.name);
        return false;
    });
}

std::string list_conflicts(const std::vector<std::string>& conflicts) {
    std::string out;
    for (std::size_t i = 0; i < conflicts.size() && i < 6; ++i) out += (i == 0 ? "" : ", ") + conflicts[i];
    if (conflicts.size() > 6) out += ", ... (" + std::to_string(conflicts.size()) + " values)";
    return out;
}
}  // namespace

// project.json as the session read or wrote it last, with the text of the file.
struct Session::ProjectOnDisk { scene::Project project; std::string text; };

std::string Session::outside_step_refusal() const { return files_title_.empty() ? std::string() : files_refusal(": go on when it is done"); }

std::string Session::files_refusal(std::string_view what) const {
    files_refused_ = true;
    return files_running() + " still changes its files" + std::string(what);
}

std::shared_ptr<Session::ProjectOnDisk> Session::make_project_on_disk(const scene::Project& project, std::string text) {
    auto at = std::make_shared<ProjectOnDisk>();
    at->project = project;
    at->text = std::move(text);
    return at;
}

void Session::note_project_on_disk(const scene::Project& project, std::string text) {
    if (on_disk_ == nullptr || on_disk_->text != text) scene::detail::project_file_changed(project.folder());
    on_disk_ = make_project_on_disk(project, std::move(text));
}

void Session::merge_into_project(const std::shared_ptr<ProjectOnDisk>& base, const std::shared_ptr<ProjectOnDisk>& disk, scene::Project& target, const std::vector<std::string>& open_docs) {
    if (base == nullptr || disk == nullptr) return;
    std::vector<std::string> ignored_conflicts;
    std::size_t merged = 0;
    merge_project_changes(base->project, disk->project, target, open_docs, ignored_conflicts, merged);
}

void Session::apply_merged_project(const std::shared_ptr<ProjectOnDisk>& base, const std::shared_ptr<ProjectOnDisk>& disk) {
    if (project_ == nullptr || base == nullptr || disk == nullptr) return;
    std::vector<std::string> open_docs;
    for (const std::unique_ptr<OpenDocument>& d : documents_) open_docs.push_back(d->name);
    merge_into_project(base, disk, *project_, open_docs);
}

bool Session::take_project_from_disk(std::string& error) {
    if (project_ == nullptr || on_disk_ == nullptr || pending_save_ != nullptr) return true;
    std::string file, text;
    if (!project_->resolved_root()->inside("project.json", file, error)) return false;
    std::vector<std::uint8_t> raw;
    if (!platform::read_file(file, raw)) {
        if (!platform::exists(file)) return true;
        error = "project.json cannot be read and is not written over";
        return false;
    }
    text.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    if (text == on_disk_->text) return true;
    scene::Project now;
    if (!now.open(project_->resolved_root(), error) || now.names_other_engine(error)) { error = "project.json was changed on disk and is not written over: " + error; return false; }
    scene::Project candidate = *project_;
    std::vector<std::string> open_docs, conflicts;
    for (const std::unique_ptr<OpenDocument>& d : documents_) open_docs.push_back(d->name);
    std::size_t merged = 0;
    merge_project_changes(on_disk_->project, now, candidate, open_docs, conflicts, merged);
    if (!conflicts.empty()) {
        const std::string named = list_conflicts(conflicts);
        if (!ask_overwrite || asks_nobody()) {
            error = "project.json was changed outside the editor (" + named + ") and is not written over";
            return false;
        }
        if (!ask_overwrite("Another program changed project.json (" + named + "). Keep its file and write your changes over it?")) {
            error = "cancelled, project.json was not changed";
            return false;
        }
        project_keep_disk_ = true;
    }
    *project_ = std::move(candidate);
    note_project_on_disk(now, std::move(text));
    log(core::Severity::Info, "project", "project.json was changed outside the editor: its changes are taken in" + (!conflicts.empty() ? ", " + std::to_string(conflicts.size()) + " values changed on both sides keep the editor's" : std::string()));
    if (!playing()) load_project_settings();
    sprite_settings_changed();
    renderer_features_changed();
    touch("project");
    return true;
}

bool Session::save_project_under_lock(const std::shared_ptr<ProjectOnDisk>& base, scene::Project& target, const FileTransactionHost& host,
                                      const std::vector<std::string>& open_docs, std::string& written_text, std::string& holder, std::string& error,
                                      bool keep_disk_copy, std::shared_ptr<ProjectOnDisk>* disk_out) {
    holder.clear();
    if (disk_out != nullptr) disk_out->reset();
    const std::shared_ptr<const platform::ResolvedRoot> root = target.resolved_root();
    if (root == nullptr) { error = "no project folder"; return false; }
    scene::ProjectLock lock;
    if (!lock.acquire(target.folder(), "a save of project.json", error)) {
        if (lock.busy()) {
            holder = lock.holder();
            error = "another writer of the project runs on " + std::string(target.folder()) + ": " + holder + "; project.json is not saved, save again when it ends";
        }
        return false;
    }
    if (std::string why; target.names_other_engine(why)) {
        error = "project.json is not written, since it names another engine by now: " + why;
        return false;
    }
    std::string file;
    if (!root->inside("project.json", file, error)) return false;
    std::optional<core::ContentHash> read_as;
    std::string disk_text;
    if (platform::exists(file)) {
        std::vector<std::uint8_t> raw;
        if (!platform::read_file(file, raw)) { error = "project.json cannot be read and is not written over"; return false; }
        disk_text.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
        read_as = core::content_hash(disk_text);
        if (base != nullptr && disk_text != base->text) {
            scene::Project now;
            std::string why;
            if (!now.open(root, why) || now.names_other_engine(why)) {
                error = "project.json was changed on disk and is not written over: " + why;
                return false;
            }
            std::vector<std::string> conflicts;
            std::size_t merged = 0;
            merge_project_changes(base->project, now, target, open_docs, conflicts, merged);
            if (!conflicts.empty()) {
                error = "project.json was changed outside the editor (" + list_conflicts(conflicts) + ") and is not written over";
                return false;
            }
            if (disk_out != nullptr && merged != 0) *disk_out = make_project_on_disk(now, disk_text);
        }
    }
    written_text = target.text();
    FilePlan plan("Save project.json");
    plan.passing = !keep_disk_copy;
    plan.write("project.json", written_text, read_as);
    FileResult result;
    if (FileTransaction::apply(host, std::move(plan), result) == nullptr) {
        error = "cannot write project.json: " + result.text();
        return false;
    }
    return true;
}

}  // namespace jage::editor
