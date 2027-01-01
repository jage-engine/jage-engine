// Unsaved work (manual 14, "Unsaved work"): autosave copies beside the scenes, recovery after a crash, the questions before work would go.
#include "jage/editor/unsaved_work.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "corridor_follow.hpp"
#include "document_files.hpp"
#include "kept_opening.hpp"
#include "names_elsewhere.hpp"
#include "object_brush.hpp"
#include "scene_tool.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
constexpr std::string_view kFolder = "recovery/documents";
constexpr std::size_t kCopiesKept = 3;
constexpr std::string_view kKeepJob = "kept-versions";
constexpr std::string_view kCheckJob = "disk-check";

constexpr float kCopyAtLatest = 30;  // seconds of steady editing without a quiet moment

// The complete copies of one session's folder, oldest first: a copy that was being written has no plain number as its name. `whole` false: there may be more.
std::vector<std::string> copies_in(const std::string& folder, bool* whole = nullptr) {
    std::vector<platform::FileInfo> entries;
    std::vector<std::string> out;
    const bool read = platform::list_directory(folder, entries);
    if (whole != nullptr) *whole = read;
    for (const platform::FileInfo& e : entries)
        if (e.directory && !e.name.empty() && e.name.find_first_not_of("0123456789") == std::string::npos) out.push_back(e.name);
    std::sort(out.begin(), out.end());
    return out;
}

std::string copy_name(std::uint64_t number) {
    char out[32];
    std::snprintf(out, sizeof out, "%08llu", static_cast<unsigned long long>(number));
    return out;
}

// A copy without its state.json is offered to nobody. With `before`, one of that name or a later one keeps it.
void drop_states(const std::string& folder, std::string_view before = {}) {
    for (const std::string& copy : copies_in(folder))
        if (before.empty() || copy < before) (void)platform::remove_file(platform::join(platform::join(folder, copy), "state.json"));
}

// Beside the frames in a window, else at once.
void remove_copies(Session& s, const std::function<void()>& remove) {
    static std::uint64_t removals = 0;
    std::string error;
    if (s.frame_loop && s.watch_in_background && s.start_background("recovery-gone-" + std::to_string(++removals), "Old recovery copies", remove, {}, error, Session::JobPanels::Leave)) return;
    remove();
}

enum class StateRead : std::uint8_t { Ok, Missing, Unread, Corrupt };

StateRead read_state_status(const std::string& copy, core::json::Value& out, std::string& why) {
    const std::string file = platform::join(copy, "state.json");
    if (!platform::exists(file)) return StateRead::Missing;
    std::string text;
    if (!platform::read_text(file, text)) { why = "cannot read state.json"; return StateRead::Unread; }
    core::json::ParseError error;
    if (!core::json::parse(text, out, error)) { why = error.message.empty() ? "invalid JSON in state.json" : error.message; return StateRead::Corrupt; }
    if (out.type() != core::json::Type::Object) { why = "state.json is not an object"; return StateRead::Corrupt; }
    return StateRead::Ok;
}

bool read_state(const std::string& copy, core::json::Value& out) {
    std::string ignored;
    return read_state_status(copy, out, ignored) == StateRead::Ok;
}

struct LeftDocument {
    std::string name, folder;  // the copy's scene folder
    scene::FileHashes base;    // the files the edits were made on
    std::vector<std::string> moved_with;  // scenes it had exchanged objects with since its save
};

struct LeftPendingRehome {
    std::string document;
    std::vector<scene::LocalId> roots;
};

struct Left {
    struct DamagedCopy { std::string folder, why; };
    std::string folder;
    std::int64_t saved_wall_ns = 0;
    std::uint64_t edits = 0;
    std::vector<LeftDocument> documents;                     // of the newest copy
    std::vector<LeftPendingRehome> pending_rehomes;          // of the newest copy
    std::map<std::string, std::vector<LeftDocument>> older;  // by document, newest first
    std::vector<DamagedCopy> damaged_copies;                 // copies whose state.json exists but cannot be read
};

void collect_rehome_roots(const scene::Command& c, std::vector<scene::LocalId>& out) {
    if (c.target.valid() && std::find(out.begin(), out.end(), c.target) == out.end()) out.push_back(c.target);
    for (const scene::Command& x : c.batch) collect_rehome_roots(x, out);
}

std::vector<LeftPendingRehome> pending_rehomes_of(const core::json::Value& state) {
    std::vector<LeftPendingRehome> out;
    const auto* list = state.find("pending_rehomes");
    if (list == nullptr || list->type() != core::json::Type::Array) return out;
    for (const core::json::Value& item : list->as_array()) {
        const auto *doc = item.find("document"), *roots = item.find("roots");
        if (doc == nullptr || doc->type() != core::json::Type::String || roots == nullptr || roots->type() != core::json::Type::Array) continue;
        LeftPendingRehome p;
        p.document = doc->as_string();
        for (const core::json::Value& r : roots->as_array()) {
            if (r.type() != core::json::Type::String) continue;
            const scene::LocalId id = scene::LocalId::parse(r.as_string());
            if (id.valid()) p.roots.push_back(id);
        }
        if (!p.roots.empty()) out.push_back(std::move(p));
    }
    return out;
}

core::json::Value hashes_json(const scene::FileHashes& files) {
    core::json::Object o;
    for (const auto& [name, hash] : files) o.emplace_back(name, core::json::Value(std::to_string(hash)));
    return core::json::Value(std::move(o));
}

scene::FileHashes hashes_of(const core::json::Value* v) {
    scene::FileHashes out;
    if (v != nullptr && v->type() == core::json::Type::Object)
        for (const auto& [name, hash] : v->as_object()) if (hash.type() == core::json::Type::String) out[name] = std::strtoull(hash.as_string().c_str(), nullptr, 10);
    return out;
}

std::vector<std::string> names_of(const core::json::Value* v) {
    std::vector<std::string> out;
    if (v != nullptr && v->type() == core::json::Type::Array) for (const core::json::Value& name : v->as_array()) out.push_back(name.as_string());
    return out;
}
core::json::Value names_json(const std::vector<std::string>& names) {
    core::json::Array out;
    for (const std::string& name : names) out.emplace_back(name);
    return core::json::Value(std::move(out));
}

std::vector<LeftDocument> documents_of(const std::string& copy, const core::json::Value& state) {
    std::vector<LeftDocument> out;
    const auto* docs = state.find("documents");
    if (docs == nullptr || docs->type() != core::json::Type::Array) return out;
    for (const core::json::Value& d : docs->as_array()) {
        const auto *name = d.find("name"), *folder = d.find("folder");
        if (name != nullptr && folder != nullptr) out.push_back({name->as_string(), platform::join(copy, folder->as_string()), hashes_of(d.find("base")), names_of(d.find("moved_with"))});
    }
    return out;
}

// What each session whose process is gone left, the newest first; a folder without a complete copy is removed, one that is not read whole stays for the next look.
std::vector<Left> left_behind(const std::string& root, const std::string& own) {
    std::vector<platform::FileInfo> entries;
    std::vector<Left> out;
    if (!platform::list_if_there(root, entries))
        core::emit(core::Severity::Warning, "editor", root + " cannot be read to its end: a recovery copy that is not offered may lie there, and the next look asks for it again");
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link) continue;
        const std::string folder = platform::join(root, e.name);
        if (folder == own) continue;
        platform::FileLock lock;
        if (!lock.acquire(platform::join(folder, "lock"))) continue;  // its editor runs
        lock.release();
        Left left;
        left.folder = folder;
        bool found = false, whole = true;
        const std::vector<std::string> copies = copies_in(folder, &whole);
        if (!whole) {
            core::emit(core::Severity::Warning, "editor", "the recovery copies in " + folder + " cannot be read to the end of the folder: they stay, and the next look asks for them again");
            continue;
        }
        for (auto it = copies.rbegin(); it != copies.rend(); ++it) {
            const std::string copy = platform::join(folder, *it);
            core::json::Value state;
            std::string why;
            const StateRead status = read_state_status(copy, state, why);
            if (status == StateRead::Missing) continue;
            if (status == StateRead::Unread) { whole = false; continue; }
            if (status == StateRead::Corrupt) {
                if (!found) left.damaged_copies.push_back({copy, std::move(why)});
                continue;
            }
            std::vector<LeftDocument> documents = documents_of(copy, state);
            if (found) { for (LeftDocument& d : documents) left.older[d.name].push_back(std::move(d)); continue; }
            found = true;
            if (const auto* t = state.find("saved_wall_ns"); t != nullptr && t->is_number()) left.saved_wall_ns = t->as_int();
            if (const auto* n = state.find("edits"); n != nullptr && n->is_number()) left.edits = static_cast<std::uint64_t>(std::max<std::int64_t>(0, n->as_int()));
            left.documents = std::move(documents);
            left.pending_rehomes = pending_rehomes_of(state);
        }
        if (found || !left.damaged_copies.empty()) out.push_back(std::move(left));
        else if (whole) (void)platform::remove_directory(folder);
    }
    std::stable_sort(out.begin(), out.end(), [](const Left& a, const Left& b) { return a.saved_wall_ns > b.saved_wall_ns; });
    return out;
}

bool any_unsaved(const std::vector<std::unique_ptr<OpenDocument>>& all) { return std::any_of(all.begin(), all.end(), [](const auto& d) { return d->dirty; }); }
std::uint64_t marks_in(const std::vector<std::unique_ptr<OpenDocument>>& all) { std::uint64_t n = 0; for (const auto& d : all) n += d->marks; return n; }

// The streamed world the document is a part of, empty for any other.
std::string streamed_world_of(const scene::Project& project, std::string_view name) {
    std::string_view key;
    if (const scene::DocumentEntry* const w = project.world_of_chunk(name, key); w != nullptr) return w->name;
    const scene::DocumentEntry* const own = project.document(name);
    return own != nullptr && own->kind == "world" ? own->name : std::string();
}
std::string joined(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n;
    return out;
}
// Three of them at most, and how many more.
std::string first_names(std::vector<std::string> names) {
    const std::size_t more = names.size() > 3 ? names.size() - 3 : 0;
    if (more != 0) names.resize(3);
    return joined(names) + (more != 0 ? " and " + std::to_string(more) + " more" : "");
}
}  // namespace

scene::FileHashes folder_files(const std::string& folder, std::map<std::string, SeenFile>* seen, scene::FileHashes* others, bool* whole) {
    scene::FileHashes out;
    std::vector<std::string> names;
    for (const scene::DocumentFile& f : scene::document_files(folder, others != nullptr ? &names : nullptr, whole)) {
        if (seen != nullptr)
            if (const auto it = seen->find(f.name); it != seen->end() && it->second.size == f.size && it->second.modified_ns == f.modified_ns) { out[f.name] = it->second.hash; continue; }
        std::string text;
        if (!platform::read_text(platform::join(folder, f.name), text)) { out[f.name] = 0; continue; }
        const std::uint64_t hash = scene::file_hash(text);
        out[f.name] = hash;
        if (seen != nullptr) (*seen)[f.name] = SeenFile{f.size, hash, f.modified_ns};
    }
    for (const std::string& name : names) if (std::string text; platform::read_text(platform::join(folder, name), text)) (*others)[name] = scene::file_hash(text);
    return out;
}

std::unique_ptr<scene::Document> load_whole(const std::string& folder, std::string& error) {
    auto doc = std::make_unique<scene::Document>();
    std::vector<scene::Issue> issues;
    if (doc->load(folder, issues) && doc->lost().empty()) return doc;
    error = issues.empty() ? "not readable" : issues.front().text();
    return nullptr;
}

std::string removed_note(const std::string& folder, const scene::Document& open, const scene::FileHashes& known, const scene::FileHashes& now) {
    std::vector<std::string> removed;
    for (const auto& [file, hash] : now) {
        const auto was = known.find(file);
        if (!file.starts_with("objects/") || (was != known.end() && was->second == hash) || std::ranges::find(open.unread(), file) != open.unread().end()) continue;
        const scene::Entity* e = open.find(scene::LocalId::parse(std::string_view(file).substr(8, file.size() - 13)));
        std::string text;
        core::json::Value v;
        core::json::ParseError unreadable;  // one that does not read stays
        if ((e == nullptr || e->parent.valid()) && platform::read_text(platform::join(folder, file), text) && core::json::parse(text, v, unreadable)) removed.push_back(file);
    }
    return removed.empty() ? std::string() : " (keeping your version removes " + first_names(removed) + ")";
}

namespace {
bool kept_entry(const KeptStore& store, std::string_view name, std::string_view what, std::string& folder, std::string& said, std::string& error) {
    if (store.folder().empty()) { error = "the project's cache has no " + std::string(KeptStore::kFolder); return false; }
    std::string id;
    if (!store.make(name, what, id, error)) return false;
    folder = store.path(id);
    said = "kept " + std::string(name) + " (" + std::string(what) + ") as " + id + ": project.recover from=" + id + " opens it";
    return true;
}
}  // namespace

bool keep_version(const KeptStore& store, std::string_view name, std::string_view what, const scene::Document& doc, std::string& said, std::string& error, std::string* entry) {
    std::string folder;
    std::vector<scene::Issue> issues;
    if (kept_entry(store, name, what, folder, said, error)) {
        const std::string to = platform::join(folder, "document");
        if (platform::create_directories(to) && doc.save(to, issues)) { if (entry != nullptr) *entry = folder; return true; }
        error = issues.empty() ? "cannot write " + to : issues.front().text();
    }
    error = std::string(name) + " cannot be kept, so nothing was replaced: " + error;
    return false;
}

bool keep_files_in(const KeptStore& store, std::string_view name, std::string_view what, const std::string& from, std::string& said, std::string& error, std::string* entry) {
    std::string folder;
    bool whole = true;
    const std::vector<scene::DocumentFile> files = scene::document_files(from, nullptr, &whole);
    if (!whole) { error = std::string(name) + " cannot be kept, so nothing was replaced: " + from + " cannot be read to its end"; return false; }
    if (files.empty()) return true;
    if (!kept_entry(store, name, what, folder, said, error)) return false;
    for (const scene::DocumentFile& f : files) {
        std::vector<std::uint8_t> bytes;
        const std::string to = platform::join(platform::join(folder, "document"), f.name);
        if (platform::read_file(platform::join(from, f.name), bytes) && platform::create_directories(platform::parent_path(to)) && platform::write_file(to, bytes)) continue;
        error = std::string(name) + " cannot be kept, so nothing was replaced: cannot copy " + f.name;
        return false;
    }
    if (entry != nullptr) *entry = folder;
    return true;
}

struct SessionRecovery {
    std::string folder;  // this session's, empty until its first copy
    platform::FileLock lock;
    std::uint64_t next = 1;
};

void SessionRecoveryDelete::operator()(SessionRecovery* r) const noexcept { delete r; }

std::string Session::recovery_folder() const { return recovery_ != nullptr ? recovery_->folder : std::string(); }
std::string Session::recovery_name() {
    if (recovery_ != nullptr && !recovery_->folder.empty()) return std::string(platform::file_name(recovery_->folder));
    if (next_recovery_.empty()) next_recovery_ = std::to_string(platform::wall_ns() / 1000000) + "-" + std::to_string(platform::current_process_id());
    return next_recovery_;
}

scene::FileHashes Session::disk_files(std::string_view name, std::map<std::string, SeenFile>* seen, scene::FileHashes* others) const {
    std::string folder, objects, error;
    // a folder or an objects folder that leads out of the project is not read
    if (project_ == nullptr || !project_->scene_path(name, "", folder, error) || !project_->scene_path(name, "objects", objects, error)) return {};
    return folder_files(folder, seen, others);
}

void Session::mark_unsaved(OpenDocument& d) {
    d.dirty = true;
    ++d.marks;
    if (!copy_due_) since_due_ = 0;
    copy_due_ = true;
    since_edit_ = 0;
}

void Session::autosave_step(float dt) {
    if (!autosave_due()) return;
    since_edit_ += dt;
    since_due_ += dt;
    if (stroke_held_) return;
    if (since_edit_ >= autosave_quiet_seconds || since_due_ >= std::max(kCopyAtLatest, autosave_quiet_seconds)) { if (frame_loop && watch_in_background) { flush_non_pointer_world_rehomes(); write_copy_beside(); } else write_due_copy(); }
}

// A copy that cannot be written stays due: the next quiet period tries again, and one line says so.
void Session::write_due_copy() {
    if (!autosave_due() || project_ == nullptr) return;
    flush_non_pointer_world_rehomes();
    if (!any_unsaved(documents_)) { after_save(); return; }  // the last edit was taken back
    std::string error;
    const bool ok = write_recovery_copy(error);
    tell_copy(ok, error);
}

// What a copy holds, taken on the window's thread; any thread writes it.
struct RecoveryCopy {
    struct Part { std::string name, sub; std::unique_ptr<scene::Document> own; const scene::Document* doc = nullptr; };
    std::vector<Part> parts;
    std::string copy, partial, error;
    scene::ProjectDrives drives;
    core::json::Value state;
    std::uint64_t edits = 0, marks = 0;
    std::atomic<bool> dropped{false};  // everything in it was saved meanwhile: it is not to be found any more
    void write() {
        if (parts.empty()) return;  // nothing is unsaved
        if (!drives.there(error)) { error = "no recovery copy: " + error; return; }
        for (const Part& p : parts) {
            const std::string to = platform::join(partial, p.sub);
            std::vector<scene::Issue> issues;
            std::string away;  // the drive may go between two documents: its folder is not made again on the one below
            if (drives.there(away) && platform::create_directories(to) && p.doc->save(to, issues)) continue;
            error = "no recovery copy of " + p.name + (!away.empty() ? ": " + away : issues.empty() ? std::string() : ": " + issues.front().text());
            (void)platform::remove_directory(partial);
            return;
        }
        const bool written = platform::write_text(platform::join(partial, "state.json"), core::json::write(state));
        if (dropped.load(std::memory_order_acquire)) { (void)platform::remove_directory(partial); return; }
        if (written && platform::rename(partial, copy, &error)) {
            const std::string folder(platform::parent_path(copy));
            const std::vector<std::string> copies = copies_in(folder);
            for (std::size_t i = 0; i + kCopiesKept < copies.size(); ++i) (void)platform::remove_directory(platform::join(folder, copies[i]));
            return;
        }
        if (error.empty()) error = "cannot write the recovery copy in " + partial;
        (void)platform::remove_directory(partial);
    }
};

bool Session::write_recovery_copy(std::string& error) {
    finish_copy();
    RecoveryCopy c;
    if (!take_copy(c, false, error)) return false;
    c.write();
    return end_copy(c, error);
}

// Beside the frame in a window: a copy writes every object of every unsaved document.
void Session::write_copy_beside() {
    if (background_running("recovery-copy")) return;  // it stays due
    if (!any_unsaved(documents_)) { after_save(); return; }
    const auto c = std::make_shared<RecoveryCopy>();
    std::string error;
    const auto end = [c](Session& s) {
        s.copy_written_.reset();
        std::string why;
        const bool ok = s.end_copy(*c, why);
        if (!c->dropped) s.tell_copy(ok, why);
        if (std::exchange(s.copies_late_, false)) s.after_save();
    };
    if (!take_copy(*c, true, error)) { tell_copy(false, error); return; }
    since_edit_ = since_due_ = 0;
    if (start_background("recovery-copy", "Recovery copy", [c] { const jobs::BackgroundScope off_frame; c->write(); }, end, error, JobPanels::Leave)) { copy_written_ = c; return; }
    c->write();
    end(*this);
}

void Session::renew_recovery_copy() {
    if (copy_due_ && recovery_ != nullptr && frame_loop && watch_in_background) write_copy_beside();
}

// Its end may start the copy a save asked for meanwhile.
void Session::finish_copy() { while (background_running("recovery-copy")) finish_background_job("recovery-copy"); }

void Session::tell_copy(bool ok, const std::string& error) {
    if (ok) {
        copy_error_.clear();
        log(core::Severity::Info, "editor", "autosaved a recovery copy; the scene files change when you save");
        return;
    }
    since_edit_ = since_due_ = 0;
    if (std::exchange(copy_error_, error).empty()) log(core::Severity::Warning, "editor", error + "; earlier copies stay, and it is tried again until it works");  // the message holds the copy's number
}

bool Session::take_copy(RecoveryCopy& c, bool own, std::string& error) {
    if (project_ == nullptr) { error = "no project"; return false; }
    if (recovery_ == nullptr) recovery_.reset(new SessionRecovery);
    SessionRecovery& r = *recovery_;
    if (r.folder.empty()) {
        const std::string id = recovery_name();
        next_recovery_.clear();
        std::string lock_file;
        if (!cache_file(std::string(kFolder) + "/" + id + "/lock", lock_file, error)) return false;
        if (!r.lock.acquire(lock_file)) { error = "cannot lock " + lock_file; return false; }
        r.folder = std::string(platform::parent_path(lock_file));
    }
    c.copy = platform::join(r.folder, copy_name(r.next++));
    c.partial = c.copy + ".partial";
    c.drives = project_->drives();
    c.edits = edits_;
    c.marks = marks_in(documents_);
    core::json::Array documents;
    for (const auto& d : documents_) {
        if (!d->dirty) continue;
        const std::string sub = std::to_string(documents.size());
        RecoveryCopy::Part p{d->name, sub, own ? std::make_unique<scene::Document>(d->doc->copy()) : nullptr, d->doc.get()};
        if (own) p.doc = p.own.get();
        c.parts.push_back(std::move(p));
        documents.emplace_back(core::json::Object{{"name", core::json::Value(d->name)}, {"folder", core::json::Value(sub)}, {"base", hashes_json(d->known)}, {"moved_with", names_json({d->moved_with.begin(), d->moved_with.end()})}});
    }
    if (documents.empty()) return true;
    core::json::Object state_obj{{"saved_wall_ns", core::json::Value(platform::wall_ns())},
                                 {"edits", core::json::Value(static_cast<std::int64_t>(edits_ - saved_edits_))},
                                 {"documents", core::json::Value(std::move(documents))}};
    core::json::Array pending;
    const auto push_pending = [&](const std::string& doc_name, const std::vector<scene::LocalId>& ids) {
        if (ids.empty()) return;
        core::json::Array roots;
        for (const scene::LocalId id : ids) if (id.valid()) roots.emplace_back(id.str());
        if (!roots.empty()) pending.emplace_back(core::json::Object{{"document", core::json::Value(doc_name)}, {"roots", core::json::Value(std::move(roots))}});
    };
    for (const auto& [side, dr] : deferred_rehomes_) {
        std::vector<scene::LocalId> ids;
        collect_rehome_roots(dr.command, ids);
        push_pending(dr.document, ids);
    }
    for (const RecoveredRehome& rr : recovered_rehomes_) push_pending(rr.document, rr.roots);
    if (!pending.empty()) state_obj.emplace_back("pending_rehomes", core::json::Value(std::move(pending)));
    c.state = core::json::Value(std::move(state_obj));
    return true;
}

bool Session::end_copy(const RecoveryCopy& c, std::string& error) {
    error = c.error;
    if (!error.empty()) return false;
    copied_edits_ = c.edits;
    if (c.edits != edits_ || c.marks != marks_in(documents_)) return true;  // edits came meanwhile: the next quiet period copies them
    copy_due_ = false;
    since_edit_ = since_due_ = 0;
    return true;
}

void Session::leave_recovery() {
    finish_copy();  // one of work that was saved meanwhile goes with its end
    write_due_copy();
    recovery_.reset();
    copy_due_ = false;
    saved_edits_ = edits_;
}

void Session::after_save() {
    if (background_running("recovery-copy")) {
        if (frame_loop && watch_in_background && !quiet_save_) {
            copies_late_ = true;  // the files go once it is written
            if (any_unsaved(documents_)) return;
            if (copy_written_ != nullptr) copy_written_->dropped.store(true, std::memory_order_release);
            if (recovery_ != nullptr && !recovery_->folder.empty())
                remove_copies(*this, [folder = recovery_->folder, before = copy_name(recovery_->next)] { drop_states(folder, before); });
            return;
        }
        finish_copy();
    }
    if (any_unsaved(documents_)) {
        // the copy so far holds what was saved now: a new one without it
        copy_due_ = true;
        if (recovery_ != nullptr && frame_loop && watch_in_background) { write_copy_beside(); return; }
        if (std::string error; recovery_ != nullptr && !write_recovery_copy(error)) log(core::Severity::Warning, "editor", error);
        return;
    }
    copy_due_ = false;
    saved_edits_ = edits_;
    forget_copies();
}

// Nothing is unsaved: a window removes the files beside its frames. The lock goes after the states, for another editor looks where none is held.
void Session::forget_copies() {
    if (recovery_ == nullptr) return;
    const std::shared_ptr<SessionRecovery> gone(recovery_.release(), SessionRecoveryDelete{});
    if (gone->folder.empty()) { gone->lock.release(); return; }
    // the states, then the lock, then the folder: in this order wherever it runs
    remove_copies(*this, [gone] {
        drop_states(gone->folder);
        gone->lock.release();
        (void)platform::remove_directory(gone->folder);
    });
}

KeptStore Session::kept_store() const {
    std::string folder, error;
    (void)(project_ != nullptr && project_->cache_file(KeptStore::kFolder, folder, error));
    return KeptStore(std::move(folder));
}

bool Session::kept_entry(std::string_view name, std::string_view what, std::string& folder, std::string& error) {
    if (project_ == nullptr) { error = "no project"; return false; }
    if (std::string at; !project_->cache_file(KeptStore::kFolder, at, error)) return false;
    std::string said;
    if (!editor::kept_entry(kept_store(), name, what, folder, said, error)) return false;
    log(core::Severity::Info, "editor", said);
    return true;
}

VersionToKeep Session::version_of(const OpenDocument& d, const HeldDocument& copy_of) const {
    VersionToKeep v;
    std::string why;
    v.name = d.name;
    (void)project_->scene_relative(d.name, v.relative, why);
    v.doc = copy_of(d);
    v.base = d.known;
    v.moved_with = {d.moved_with.begin(), d.moved_with.end()};
    v.world = open_world_of(d.name, [&](const OpenDocument& o) { return o.dirty ? copy_of(o) : nullptr; });
    v.in_world = !v.world.empty();
    v.saved = !d.dirty;
    v.seen = d.seen;
    return v;
}

bool VersionToKeep::keep(const KeptStore& store, const std::shared_ptr<const platform::ResolvedRoot>& root, std::int64_t step, std::string_view what, std::string& said, std::string& error) {
    std::string folder, why, entry;
    if (saved && root->inside(relative, folder, why) && folder_files(folder, &seen) == base) return true;
    if (!keep_version(store, name, what, *doc, said, error, &entry)) return false;
    note_kept_state(entry, step, in_world, in_world ? deleted_in(root, name, relative, *doc, &base, by.get(), world) : Stables{}, moved_with);
    return true;
}

bool Session::keep_files(std::string_view name, std::string_view what, const std::vector<std::string>& files, std::string& error) {
    std::string folder;
    if (files.empty()) return true;
    if (!kept_entry(name, what, folder, error)) return false;
    const std::string root(project_->folder());
    for (const std::string& file : files) {
        std::vector<std::uint8_t> bytes;
        const std::string relative = file.starts_with(root + "/") ? file.substr(root.size() + 1) : std::string(platform::file_name(file));
        const std::string to = platform::join(platform::join(folder, "files"), relative);
        if (platform::read_file(file, bytes) && platform::create_directories(platform::parent_path(to)) && platform::write_file(to, bytes)) continue;
        error = std::string(name) + " cannot be kept, so nothing was replaced: cannot copy " + file;
        return false;
    }
    return true;
}

std::vector<KeptEntry> Session::kept_versions() const {
    const KeptStore store = kept_store();
    return store.folder().empty() ? std::vector<KeptEntry>{} : store.list();
}

// A kept file step taken back: the files it replaced and removed lie in the project again, what it left is kept in turn.
Session::KeptAnswer Session::restore_files(KeptOpening& o, std::string& error) {
    struct Scene { std::string name, relative; scene::FileHashes known; bool dirty; };
    struct Back { FileResult result; bool ok = false; std::vector<std::string> turned; };
    Back* back = o.disk.done<Back>("files back");
    if (back == nullptr) {
        FileTransactionHost host = file_host();
        if (host.root == nullptr) { error = "no project"; return KeptAnswer::Refused; }
        if (error = host.refusal(); !error.empty()) return KeptAnswer::Refused;
        host.refusal = [drives = project_->drives()] { std::string away; (void)drives.there(away); return away; };
        std::vector<Scene> open;
        for (const auto& d : documents_) if (std::string relative, why; project_->scene_relative(d->name, relative, why)) open.push_back({d->name, std::move(relative), d->known, d->dirty});
        back = o.disk.once<Back>("files back", [host, id = o.files, change = o.overwrite ? OnChange::Replace : OnChange::Refuse, open = std::move(open)](Back& b) {
            const auto files_of = [&](const Scene& s) { std::string folder, why; return host.root->inside(s.relative, folder, why) ? folder_files(folder, nullptr) : scene::FileHashes{}; };
            std::vector<scene::FileHashes> before;
            for (const Scene& s : open) before.push_back(files_of(s));
            const std::shared_ptr<FileTransaction> step = FileTransaction::open(host, id, b.result);
            if (step != nullptr) b.result = step->undo(change);
            b.ok = step != nullptr && b.result.ok;
            for (std::size_t i = 0; b.ok && i < open.size(); ++i) if (!open[i].dirty && before[i] == open[i].known && files_of(open[i]) != before[i]) b.turned.push_back(open[i].name);
        });
        if (back == nullptr) return KeptAnswer::Look;
    }
    if (!back->ok) {
        error = o.files + " holds files and no scene (" + o.files_what + "): " + back->result.text() + (back->result.changed_since() ? "\nnothing was changed; overwrite=true puts the kept files over these" : "") + "\nthey lie in " + platform::join(kept_store().path(o.files), "files");
        return KeptAnswer::Refused;
    }
    for (; o.read_again < back->turned.size(); ++o.read_again) {
        if (o.reload.names.empty()) o.reload.names.push_back(back->turned[o.read_again]);
        std::string why;
        const KeptAnswer answer = reload(o.reload, o.disk, why);
        if (answer == KeptAnswer::Look) return answer;
        if (answer == KeptAnswer::Refused) log(core::Severity::Warning, "editor", why);
        o.reload = {};
    }
    for (const auto& work : unsaved_work_) work->files_turned();
    return KeptAnswer::Opened;
}

namespace {
std::vector<FoundWork> documents_found(const std::shared_ptr<const platform::ResolvedRoot>& root, const std::string& folder, const std::string& own) {
    std::vector<FoundWork> out;
    scene::Project project;
    std::string error;
    const std::vector<Left> all = left_behind(folder, own);
    if (all.empty() || !project.open(root, error)) return out;
    for (const Left& left : all) {
        std::vector<std::string> names;
        for (const LeftDocument& d : left.documents) {
            std::string relative, at;
            bool disk_whole = true, copy_whole = true;
            const scene::FileHashes now = project.scene_relative(d.name, relative, error) && root->inside(relative, at, error) ? folder_files(at, nullptr, nullptr, &disk_whole) : scene::FileHashes{};
            if (now == folder_files(d.folder, nullptr, nullptr, &copy_whole) && disk_whole && copy_whole) continue;  // its content was saved after all
            std::vector<std::string> since;
            for (const auto& [file, hash] : now) if (const auto was = d.base.find(file); was == d.base.end() || was->second != hash) since.push_back(file);
            for (const auto& [file, hash] : d.base) if (!now.contains(file)) since.push_back(file + " (gone)");
            names.push_back(d.name + (since.empty() ? "" : " (" + first_names(since) + " changed after this copy)"));
        }
        if (names.empty() && left.damaged_copies.empty()) { (void)platform::remove_directory(left.folder); continue; }
        if (names.empty()) names.emplace_back("unreadable recovery copy");
        out.push_back({"documents", Recoverable{left.saved_wall_ns, left.edits, joined(names)}});
    }
    return out;
}
}  // namespace

std::function<UnsavedLook()> Session::unsaved_look(bool kept) const {
    std::string folder, error;
    if (project_ == nullptr || !project_->cache_file(kFolder, folder, error)) folder.clear();
    return [folder, kept, store = kept_store(), root = project_ != nullptr ? project_->resolved_root() : nullptr, own = recovery_ != nullptr ? recovery_->folder : std::string()] {
        const schema::ReadScope scope("editor");
        UnsavedLook out;
        if (!folder.empty()) out.found = documents_found(root, folder, own);
        if (kept && !store.folder().empty()) out.kept = store.list();
        return out;
    };
}

void Session::add_other_work(std::vector<FoundWork>& found) {
    for (const auto& work : unsaved_work_)
        for (Recoverable& item : work->recoverable()) found.push_back({std::string(work->kind()), std::move(item)});
}

std::vector<FoundWork> Session::recoverable() {
    std::vector<FoundWork> out = unsaved_look(false)().found;
    add_other_work(out);
    return out;
}

// A window looks on a job and asks in a later frame.
void Session::offer_recovery() {
    const bool quiet = std::exchange(quiet_open_, false) || asks_nobody();
    const auto looked = std::make_shared<UnsavedLook>();
    const auto look = [looked, from = unsaved_look(false)] { *looked = from(); };
    const auto end = [looked, quiet, project = project_revision_](Session& s) {
        if (s.project_ == nullptr || s.project_revision_ != project) return;
        s.add_other_work(looked->found);
        if (looked->found.empty()) return;
        s.build_panels();
        s.ask_for_recovery(looked->found, quiet);
    };
    std::string error;
    if (!beside_frame() || !start_background("recovery-offer", {}, look, end, error, JobPanels::Leave)) { look(); end(*this); }
}

void Session::ask_for_recovery(const std::vector<FoundWork>& found, bool quiet) {
    if (found.empty()) return;
    std::string text;
    for (const FoundWork& f : found) {
        const std::int64_t minutes = std::max<std::int64_t>(0, (platform::wall_ns() - f.item.saved_wall_ns) / 60'000'000'000LL);
        text += (text.empty() ? "" : "\n") + f.item.what + ", " + std::to_string(f.item.edits) + (f.item.edits == 1 ? " edit" : " edits") + ", " +
                (minutes < 120 ? std::to_string(minutes) + " minutes ago" : minutes < 2880 ? std::to_string(minutes / 60) + " hours ago" : std::to_string(minutes / 1440) + " days ago");
    }
    const RecoverAnswer answer = ask_recover && !quiet ? ask_recover(text) : RecoverAnswer::Later;
    if (answer == RecoverAnswer::Later) {
        log(core::Severity::Warning, "editor", "unsaved work of an earlier session was found (" + text + "): project.recover choice=keep brings it back, choice=restore drops it");
        return;
    }
    const auto r = std::make_shared<Recovery>();
    r->keep = answer == RecoverAnswer::Keep;
    const auto begin = [r, text](Session& s, bool closing) {
        if (closing) return true;
        if (!s.files_running().empty() || s.saving()) return false;
        with_looks(s, kRecoveryTitle, r, false, [r](Session& in, std::string& error) { return in.recover(*r, error); }, [keep = r->keep, text](Session& in, bool ok, const std::string& error) {
            if (!ok) in.log(core::Severity::Error, "editor", error);
            else in.log(core::Severity::Info, "editor", keep ? "recovered, still unsaved: " + text : "set the recovery copies aside: " + text);
        });
        return true;
    };
    if (!beside_frame()) { finish_files_step(); finish_save(); }
    if (!begin(*this, false)) until(begin);
}

const DiskWork::Read* DiskWork::read(const scene::Project& project, std::string_view name) {
    const std::string key = "document " + std::string(name);
    if (const Read* const there = done<Read>(key); there != nullptr) return there;
    std::string relative, why;
    const bool inside = project.scene_relative(name, relative, why);
    return once<Read>(key, [root = project.resolved_root(), document = std::string(name), relative, why, inside](Read& r) {
        std::string folder;
        r.error = why;
        if (!inside || !root->inside(relative, folder, r.error)) return;
        r.there = !scene::document_files(folder).empty();
        r.ok = r.doc.load(root, relative, r.issues);
        const scene::Issue* const fault = scene::first_fault(r.issues);
        if (!r.ok) r.error = fault == nullptr ? "cannot load " + document : fault->text();
    });
}

const DiskWork::Whole* DiskWork::whole(const std::string& folder) {
    return once<Whole>("whole " + folder, [folder](Whole& w) { w.doc = load_whole(folder, w.error); });
}

std::shared_ptr<const scene::Document> DiskWork::copy_of(const OpenDocument& d) {
    Copy& c = copies_[d.name];
    if (c.doc == nullptr || c.marks != d.marks) c = {d.marks, std::make_shared<const scene::Document>(d.doc->copy())};
    return c.doc;
}

void DiskWork::run() {
    const schema::ReadScope scope("editor");
    for (const std::function<void()>& work : wanted_) work();
    wanted_.clear();
    for (auto& [key, slot] : slots_) slot.done = true;
}

bool Session::keeping_versions() const { return background_running(kKeepJob); }

std::int64_t Session::next_step() { return kept_step_ = std::max(kept_step_ + 1, platform::wall_ns()); }

Session::KeptAnswer Session::keep_replaced(DiskWork& disk, std::int64_t step, std::string_view name, std::string_view what, const scene::Document* by, std::string& error) {
    struct Kept { std::uint64_t marks = 0; int tries = 1; bool ok = false; std::string said, error; };
    const OpenDocument* const d = document(name);
    if (d == nullptr) return KeptAnswer::Opened;
    const std::string key = "keep " + d->name;
    int tries = 1;
    if (Kept* const k = disk.done<Kept>(key); k != nullptr) {
        if (const std::string said = std::exchange(k->said, {}); !said.empty()) log(core::Severity::Info, "editor", said);
        if (!k->ok) { error = k->error; return KeptAnswer::Refused; }
        if (k->marks == d->marks) return KeptAnswer::Opened;
        // an edit came while it was written: that one is kept as well
        if ((tries = k->tries + 1) > 4) { error = d->name + " was edited all the while, so nothing was replaced"; return KeptAnswer::Refused; }
        disk.forget(key);
    }
    VersionToKeep version = version_of(*d, [&](const OpenDocument& o) { return disk.copy_of(o); });
    if (by != nullptr) version.by = std::make_shared<const scene::Document>(by->copy());
    (void)disk.once<Kept>(key, [version = std::move(version), store = kept_store(), root = project_->resolved_root(), step, what = std::string(what), marks = d->marks, tries](Kept& k) mutable {
        k.marks = marks;
        k.tries = tries;
        k.ok = version.keep(store, root, step, what, k.said, k.error);
    });
    return KeptAnswer::Look;
}

void Session::replace_document(std::string_view name, std::unique_ptr<scene::Document> doc, scene::FileHashes known, bool unsaved, const scene::Document* disk) {
    if (saving(name)) finish_save();
    OpenDocument* d = document(name);
    const DeletesTurn turn(*this, false);
    if (d == nullptr) {
        auto opened = std::make_unique<OpenDocument>();
        opened->name = std::string(name);
        documents_.push_back(std::move(opened));
        d = documents_.back().get();
    }
    if (unsaved && disk != nullptr) doc->leave_unread(*disk);  // a recovery copy holds no file its scene could not read
    scene::OlderForms older = unsaved ? scene::OlderForms{} : doc->older_forms();
    const std::unique_ptr<scene::Document> before = std::exchange(d->doc, std::move(doc));  // alive until the views see another address
    load_scene_into(*d);
    if (d->doc->is_prefab()) touch_prefabs();
    if (world_editing_ != nullptr && in_edited_world(name)) {
        // the world's history ends in every document, not in this one alone
        for (const std::unique_ptr<OpenDocument>& x : documents_) {
            if (!in_edited_world(x->name)) continue;
            while (x->undo->undo_count() != 0) x->undo->drop_oldest();
            x->undo->clear_redo();
        }
        if (const std::size_t gone = world_editing_->undo.size() + world_editing_->redo.size(); gone != 0)
            log(core::Severity::Info, "editor", "Undo: the reload of " + std::string(name) + " ended the history of the world " + world_editing_->world + ", its " + std::to_string(gone) + (gone == 1 ? " step is gone" : " steps are gone"));
        world_editing_->dropped += world_editing_->undo.size();
        world_editing_->redo_parts.clear();
        world_editing_->undo.clear();
        world_editing_->redo.clear();
        world_editing_->undo_ids.clear();
        world_editing_->redo_ids.clear();
        redo_rehomes_.clear();
        std::erase_if(deferred_rehomes_, [&](const auto& kv) { return kv.second.document == name; });
    }
    d->known = std::move(known);
    d->tried.clear();
    d->older = std::move(older);
    d->overwrites.reset();
    d->unread = d->doc->unread();
    d->dirty = false;
    if (unsaved) mark_unsaved(*d);
    ++d->revision;
    if (active_.empty()) activate(name);
    else if (active_ == name) select({}, {});
    touch("scene");
}

namespace {
using Stables = std::unordered_set<std::uint64_t>;
Stables stables_of(const scene::Document& doc) {
    Stables out;
    for (const scene::LocalId id : doc.all()) out.insert(doc.find(id)->stable);
    out.erase(0);
    return out;
}
scene::LocalId with_stable(const scene::Document& doc, std::uint64_t stable) {
    for (const scene::LocalId id : doc.all()) if (doc.find(id)->stable == stable) return id;
    return {};
}
// What an entity's references name in its document `doc` of the objects `here`, 0 for one that names nothing there.
std::vector<std::uint64_t> named_by(const scene::Document& doc, scene::LocalId from, const Stables& here) {
    std::vector<std::uint64_t> out;
    each_reference(*doc.find(from), [&](const std::string& text) {
        std::uint64_t stable = 0;
        if (!scene::parse_stable_ref(text, stable)) { const scene::Entity* to = doc.find(scene::LocalId::parse(text)); stable = to != nullptr ? to->stable : 0; }
        out.push_back(here.contains(stable) ? stable : 0);
    });
    return out;
}
std::uint64_t stable_in(const scene::Document& doc, scene::LocalId id) { return doc.find(id)->stable; }

// The other ends an object is bound to, and the first object that is.
struct Ties {
    std::vector<std::string>& to;
    std::string first;
    bool any = false;
    void add(const std::string& other, const std::string& object) {
        if (!other.empty() && std::ranges::find(to, other) == to.end()) to.push_back(other);
        if (!std::exchange(any, true)) first = object;
    }
};

// Takes the objects `there`, which stand in `other`, out of `doc`; `had`: what the open version has. `whole`: a child that does not stand there too binds them.
void leave_there(scene::Document& doc, const Stables& had, const std::string& other, const Stables& there, bool whole, std::vector<std::string>& moves, Ties& ties) {
    if (there.empty()) return;
    const Stables before = stables_of(doc);
    const std::vector<scene::LocalId> all = doc.all();
    std::map<scene::LocalId, std::vector<std::uint64_t>> names;
    for (const scene::LocalId id : all) names[id] = named_by(doc, id, before);
    for (const scene::LocalId id : all) {
        if (doc.find(id) == nullptr || !there.contains(stable_in(doc, id))) continue;  // the first: it went with its parent
        const std::string name = doc.find(id)->name;
        for (const scene::LocalId below : doc.subtree(id)) if (const std::uint64_t is = stable_in(doc, below); had.contains(is) || (whole && !there.contains(is))) ties.add(other, name);
        (void)doc.destroy(id);
        moves.push_back(name + " in " + other);
    }
    const Stables left = stables_of(doc);
    for (const scene::LocalId id : doc.all()) if (named_by(doc, id, left) != names[id]) ties.add(other, doc.find(id)->name);
}

// The file of a document that holds an object: its own, or that of the one it hangs below.
std::string file_of(const scene::Document& doc, scene::LocalId id) {
    for (; id.valid(); id = doc.find(id)->parent) if (std::string f = "objects/" + id.str() + ".json"; doc.files().contains(f)) return f;
    return doc.files().contains("chunk.json") ? "chunk.json" : "scene.json";
}

// An object of a file that another program changed or made since the open version read it: itself and what it hangs below, up to the root.
struct Stands { scene::LocalId id; std::uint64_t stable; std::string name; };
using Outside = std::vector<Stands>;
std::vector<Outside> changed_outside(const scene::Document& doc, const scene::FileHashes& known) {
    std::vector<Outside> out;
    if (doc.files() == known) return out;
    for (const scene::LocalId id : doc.all()) {
        const auto is = doc.files().find(file_of(doc, id));
        if (is == doc.files().end()) continue;
        if (const auto was = known.find(is->first); was != known.end() && was->second == is->second) continue;
        Outside& o = out.emplace_back();
        for (scene::LocalId up = id; up.valid(); up = doc.find(up)->parent) o.push_back({up, stable_in(doc, up), doc.find(up)->name});
    }
    return out;
}

// Those of them that an unsaved move took out of `doc`, each named with the object that moved.
std::vector<std::string> left_with_a_move(const std::vector<Outside>& changed, const scene::Document& doc) {
    std::vector<std::string> out;
    const auto gone = [&](const Stands& x) { return doc.find(x.id) == nullptr || stable_in(doc, x.id) != x.stable; };
    for (const Outside& o : changed) {
        if (!gone(o.front())) continue;
        const Stands* moved = &o.front();
        for (const Stands& x : o) if (gone(x)) moved = &x;
        out.push_back(o.front().name + (moved == &o.front() ? "" : " below " + moved->name));
    }
    return out;
}

// Puts the objects `came` of the open version `was`, each with the document it came from, into `doc`, which has none of them; `files`: what `doc` had. The answer: the new ids of those whose own was taken.
std::map<scene::LocalId, scene::LocalId> take_along(scene::Document& doc, const std::string& name, const scene::Document& was, const Stables& files, const std::map<std::uint64_t, std::string>& came, std::vector<std::string>& moves, Ties& ties) {
    struct Comes { scene::LocalId id, parent; core::json::Value payload; std::string from; };
    std::map<scene::LocalId, scene::LocalId> fresh;
    std::vector<Comes> comes;
    Stables taken;
    for (const scene::LocalId id : was.all()) {
        const auto it = came.find(stable_in(was, id));
        if (it == came.end() || taken.contains(it->first)) continue;
        const scene::Entity& e = *was.find(id);
        const scene::LocalId parent = e.parent.valid() ? with_stable(doc, stable_in(was, e.parent)) : scene::LocalId{};
        if (e.parent.valid() && !parent.valid()) { ties.add(it->second, e.name); continue; }
        for (const scene::LocalId below : was.subtree(id)) {
            if (files.contains(stable_in(was, below))) ties.add(it->second, e.name);
            taken.insert(stable_in(was, below));
        }
        comes.push_back({id, parent, was.entity_json(id), it->second});
    }
    if (ties.any || comes.empty()) return fresh;
    // what comes along keeps its ids where `doc` left them free
    std::vector<scene::LocalId> ids;
    std::set<scene::LocalId> reserved;
    for (const Comes& c : comes) collect_subtree_ids(c.payload, ids);
    const auto vacant = [&](scene::LocalId id) { return doc.find(id) == nullptr && !doc.unread_object(id, std::ranges::any_of(comes, [&](const Comes& c) { return c.id == id && !c.parent.valid(); })); };
    for (const scene::LocalId id : ids) if (vacant(id)) reserved.insert(id);
    scene::LocalId next = doc.next_id();
    for (const scene::LocalId id : ids) {
        if (reserved.contains(id)) continue;
        while (!vacant(next) || reserved.contains(next)) next = doc.free_id(next);
        reserved.insert(next);
        fresh[id] = next;
    }
    for (Comes& c : comes) {
        rewrite_subtree_ids(c.payload, fresh);
        std::vector<scene::Issue> issues;
        if (!doc.entity_from_json(c.payload, c.parent, name, issues, true)) ties.add(c.from, was.find(c.id)->name);
        moves.push_back(was.find(c.id)->name + (c.from.empty() ? "" : " from " + c.from));
    }
    const Stables had = stables_of(was), here = stables_of(doc);
    const auto is_now = [&](scene::LocalId id) { const auto it = fresh.find(id); return it != fresh.end() ? it->second : id; };
    for (const Comes& c : comes)
        for (const scene::LocalId below : was.subtree(c.id))
            if (doc.find(is_now(below)) == nullptr || named_by(was, below, had) != named_by(doc, is_now(below), here)) ties.add(c.from, was.find(c.id)->name);
    return fresh;
}
}  // namespace

// An unsaved move is one edit with two ends. A document read again while the other end stays open keeps its own: what left it leaves the files'
// version too, what came to it comes along. False between two scenes, when another unsaved change hangs on the move (`tied` names the other ends) and while `disk` waits.
bool Session::keep_moves(std::vector<Reread>& set, DiskWork& disk, std::vector<std::string>& tied, std::string& error) const {
    for (Reread& r : set) {
        const OpenDocument& open = *document(r.name);
        if (!open.dirty) continue;
        const scene::Document& was = *open.doc;
        const Stables had = stables_of(was), files = stables_of(*r.doc);
        Ties ties{tied, {}};
        std::map<std::uint64_t, std::string> came;  // objects that left the files of another document, and which
        for (const auto& o : documents_) {
            if (!o->dirty || std::ranges::any_of(set, [&](const Reread& x) { return x.name == o->name; })) continue;
            if (!in_edited_world(r.name) || !in_edited_world(o->name)) {
                if (open.moved_with.contains(o->name)) ties.add(o->name, "an object");  // new identities there: nothing tells what came from what moved
                continue;
            }
            const Stables now = stables_of(*o->doc);
            Stables there;
            for (const std::uint64_t x : stables_of(*r.doc)) if (!had.contains(x) && now.contains(x)) there.insert(x);
            leave_there(*r.doc, had, o->name, there, false, r.moves, ties);
            const auto extra = std::ranges::find_if(had, [&](std::uint64_t x) { return !files.contains(x) && !now.contains(x); });
            if (extra == had.end()) continue;
            const DiskWork::Read* const read = disk.read(*project_, o->name);
            if (read == nullptr) continue;
            // of one that cannot be read, any object new here may be its own
            if (!read->ok || !read->doc.lost().empty()) { ties.add(o->name, was.find(with_stable(was, *extra))->name); continue; }
            for (const std::uint64_t x : stables_of(read->doc)) if (had.contains(x) && !files.contains(x) && !now.contains(x)) came.emplace(x, o->name);
        }
        if (disk.waits()) { tied.clear(); continue; }
        r.fresh = take_along(*r.doc, r.name, was, files, came, r.moves, ties);
        if (tied.empty()) continue;
        error = r.name + " was not reloaded and stays as it is open: " + ties.first + " moved between it and " + joined(tied) + ", and read again alone it would be lost or there twice. Save them, or reload them together: scene.reload with also";
        return false;
    }
    return true;
}

bool Session::reload_scene(std::string_view name, std::string& error) {
    std::vector<std::string> tied;
    return reload_scenes({std::string(name)}, tied, error);
}

bool Session::steps_settled(DiskWork& disk) {
    bool* const open = disk.once<bool>("open step", [store = kept_store()](bool& is) { is = store.left_open(); });
    if (open != nullptr && std::exchange(*open, false)) settle_open_steps();
    return open != nullptr;
}

bool Session::reload_scenes(const std::vector<std::string>& names, std::vector<std::string>& tied, std::string& error) {
    finish_files_step();
    tied.clear();
    if (project_ != nullptr && !files_free(error)) return false;
    for (const std::string& name : names) {
        if (document(name) == nullptr) { error = "no such open scene"; return false; }
        if (saving(name)) finish_save();  // never from files of which half are written
    }
    Reload r;
    r.names = names;
    DiskWork disk;
    KeptAnswer answer = reload(r, disk, error);
    while (answer == KeptAnswer::Look) { disk.run(); answer = reload(r, disk, error); }
    tied = std::move(r.tied);
    return answer == KeptAnswer::Opened;
}

// Nothing changes before everything it needs is read and kept; an edit made during a look is in what the next one keeps.
Session::KeptAnswer Session::reload(Reload& r, DiskWork& disk, std::string& error) {
    constexpr std::string_view kWhat = "open when the scene was reloaded";
    if (project_ == nullptr) { error = "no project"; return KeptAnswer::Refused; }
    if (error = drive_away(); !error.empty()) return KeptAnswer::Refused;
    if (!r.fits && !files_free(error)) return KeptAnswer::Refused;
    if (!steps_settled(disk)) return KeptAnswer::Look;
    for (const std::string& name : r.names) {
        const OpenDocument* const d = document(name);
        if (d == nullptr) { error = "no such open scene"; return KeptAnswer::Refused; }
        if (d->dirty && r.clean.contains(name)) { error = name + " was edited while its files were read again, so its open version stays: its save asks which one to keep"; return KeptAnswer::Refused; }
    }
    if (world_editing_ != nullptr && std::ranges::any_of(r.names, [&](const std::string& n) { return in_edited_world(n); })) flush_all_world_rehomes(false);  // while their steps are there
    if (!r.fits || r.marks != marks_in(documents_)) {
        r.fits = false;
        r.tied.clear();
        r.set.clear();
        r.set.resize(r.names.size());
        const std::string folder(project_->folder());
        const std::string* const before = disk.once<std::string>("documents: the step before them", [folder](std::string& is) { is = scene::file_step_now(folder).last_elsewhere; });
        for (const std::string& name : r.names) (void)disk.read(*project_, name);
        if (disk.waits()) return KeptAnswer::Look;
        for (std::size_t i = 0; i < r.names.size(); ++i) if (!read_again(r.names[i], disk, r.set[i], error)) return KeptAnswer::Refused;
        if (!keep_moves(r.set, disk, r.tied, error)) return KeptAnswer::Refused;
        if (disk.waits()) return KeptAnswer::Look;
        if (scene::file_step_now(folder).last_elsewhere != *before) { disk.forget_documents(); return reload(r, disk, error); }  // half of them may be of before it
        r.fits = true;
        r.marks = marks_in(documents_);
    }
    if (r.step == 0) r.step = next_step();
    for (const Reread& x : r.set) if (keep_replaced(disk, r.step, x.name, kWhat, nullptr, error) == KeptAnswer::Refused) return KeptAnswer::Refused;
    // the next save takes the moved object out of these files and asks nothing, for the reload read them
    struct FilesKept { std::string entry, said, error; bool ok = false; };
    const auto files_of = [](const std::string& name) { return "documents: files of " + name; };
    for (Reread& x : r.set) {
        if (x.moves.empty()) continue;
        x.lost = left_with_a_move(changed_outside(disk.read(*project_, x.name)->doc, document(x.name)->known), *x.doc);
        if (x.lost.empty()) continue;
        if (const FilesKept* const kept = disk.done<FilesKept>(files_of(x.name)); kept != nullptr) {
            if (!kept->ok) { error = kept->error; return KeptAnswer::Refused; }
            continue;
        }
        const VersionToKeep v = version_of(*document(x.name), [&](const OpenDocument& o) { return disk.copy_of(o); });
        // a step of its own: with the open version of another document its objects would be there twice
        (void)disk.once<FilesKept>(files_of(x.name), [v, store = kept_store(), root = project_->resolved_root(), step = next_step()](FilesKept& k) {
            std::string from;
            k.ok = root->inside(v.relative, from, k.error) && keep_files_in(store, v.name, "the files on disk when a reload kept an unsaved move", from, k.said, k.error, &k.entry);
            if (!k.ok || k.entry.empty() || !v.in_world) return;
            if (std::string why; const auto files = load_whole(platform::join(k.entry, "document"), why)) note_kept_state(k.entry, step, true, deleted_in(root, v.name, v.relative, *files, nullptr, v.doc.get(), v.world), {});
        });
    }
    if (disk.waits()) return KeptAnswer::Look;
    for (Reread& x : r.set) {
        if (FilesKept* const kept = x.lost.empty() ? nullptr : disk.done<FilesKept>(files_of(x.name)); kept != nullptr && !kept->entry.empty()) {
            const std::string id(platform::file_name(kept->entry));
            log(core::Severity::Info, "editor", kept->said);
            log(core::Severity::Warning, "editor", "another program changed or added " + first_names(x.lost) + " in " + x.name + ", which moved out of it here and is not saved: the move stays as it is open, and the files with that change are kept as " + id +
                ", project.recover from=" + id + " opens them");
        }
        std::vector<scene::Issue> said = disk.read(*project_, x.name)->issues;
        for (const scene::Issue& i : scene::take_unknown_fields(said)) log(core::Severity::Warning, "scene", i.text());
        for (const scene::Issue& i : said) log(core::Severity::Warning, "scene", i.text());
        if (world_editing_ != nullptr) for (auto& [id, landed] : world_editing_->landed) if (landed.document == x.name) if (const auto it = x.fresh.find(landed.id); it != x.fresh.end()) landed.id = it->second;
        replace_document(x.name, std::move(x.doc), std::move(x.known), false, nullptr);
        OpenDocument& d = *document(x.name);
        d.moved_with.clear();
        if (!x.moves.empty()) mark_unsaved(d);
        log(core::Severity::Info, "editor", "reloaded " + x.name + " from disk" + (x.moves.empty() ? "" : " and kept the unsaved move of " + first_names(x.moves)));
    }
    after_save();
    return KeptAnswer::Opened;
}

void Session::reload_beside(std::vector<std::string> names, Reloaded done, bool client) {
    if (answers_now() || !(client ? saves_beside() : beside_frame())) {
        std::vector<std::string> tied;
        std::string error;
        if (reload_scenes(names, tied, error)) error.clear();
        done(*this, tied, error);
        return;
    }
    const auto r = std::make_shared<Reloading>();
    for (const std::string& name : names) if (const OpenDocument* const d = document(name); d != nullptr && !d->dirty) r->reload.clean.insert(name);
    r->reload.names = std::move(names);
    const auto begin = [r, done = std::move(done), client](Session& s, bool closing) {
        if (closing) { done(s, {}, "the project was closed"); return true; }
        if (!s.files_title_.empty() || s.saving_ != nullptr) return false;
        with_looks(s, kReloadTitle, r, client, [r](Session& in, std::string& error) { return in.reload(r->reload, r->disk, error); },
                   [r, done](Session& in, bool ok, const std::string& error) { done(in, r->reload.tied, ok ? std::string() : error); });
        return true;
    };
    if (!begin(*this, false)) until(begin);
}

void Session::reload_later(const std::string& name) {
    until([name](Session& s, bool closing) {
        if (closing) return true;
        if (!s.files_title_.empty() || s.saving_ != nullptr) return false;
        const OpenDocument* const d = s.document(name);
        if (d != nullptr && d->dirty) s.log(core::Severity::Warning, "editor", name + " was edited while its files changed, so its open version stays: its save asks which one to keep");
        else if (d != nullptr) s.reload_beside({name}, [](Session& in, const std::vector<std::string>&, const std::string& error) { if (!error.empty()) in.log(core::Severity::Error, "editor", error); });
        return true;
    });
}

std::vector<OpenNeighbour> Session::open_world_of(std::string_view name, const HeldDocument& held) const {
    std::vector<OpenNeighbour> out;
    const std::string world = streamed_world_of(*project_, name);
    if (world.empty()) return out;
    for (const auto& o : documents_)
        if (std::string relative, why; streamed_world_of(*project_, o->name) == world && project_->scene_relative(o->name, relative, why)) out.push_back({o->name, std::move(relative), held(*o), !o->dirty});
    return out;
}

Stables deleted_in(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view name, const std::string& relative, const scene::Document& version, const scene::FileHashes* base, const scene::Document* by, const std::vector<OpenNeighbour>& world) {
    Stables gone;
    std::vector<scene::Issue> issues;
    if (scene::Document disk; base != nullptr && disk.load(root, relative, issues)) {
        for (const scene::LocalId id : disk.all()) {
            const std::string file = file_of(disk, id);
            const auto was = base->find(file), is = disk.files().find(file);
            // another program may have moved it here since: only a file as this version knew it says that the version deleted it
            if (was != base->end() && is != disk.files().end() && was->second == is->second) gone.insert(stable_in(disk, id));
        }
    }
    if (by != nullptr) for (const std::uint64_t x : stables_of(*by)) gone.insert(x);
    for (const std::uint64_t x : stables_of(version)) gone.erase(x);
    for (const OpenNeighbour& n : world) if (n.name != name && n.doc != nullptr) for (const std::uint64_t x : stables_of(*n.doc)) gone.erase(x);  // moved there
    for (const OpenNeighbour& n : world) {
        if (gone.empty()) break;
        if (n.name == name || (n.saved && n.doc != nullptr)) continue;
        if (scene::Document from; from.load(root, n.relative, issues)) for (const std::uint64_t x : stables_of(from)) gone.erase(x);  // moved here
        else gone.clear();
    }
    gone.erase(0);
    return gone;
}

void note_kept_state(const std::string& entry, std::int64_t step, bool in_world, const Stables& deleted, const std::vector<std::string>& moved_with) {
    core::json::Value state;
    if (!read_state(entry, state)) return;
    state.set("step", core::json::Value(step));
    if (in_world) {
        core::json::Array gone;
        for (const std::uint64_t x : std::set<std::uint64_t>(deleted.begin(), deleted.end())) gone.emplace_back(scene::stable_ref_text(x));
        state.set("gone", core::json::Value(std::move(gone)));
    } else if (!moved_with.empty()) state.set("moved_with", names_json(moved_with));
    (void)platform::write_text(platform::join(entry, "state.json"), core::json::write(state));
}

void WorldLook::look(core::Work& work) {
    disk.run();
    for (World& w : worlds) {
        if (std::exchange(w.looked, true)) continue;
        w.found.clear();
        w.error.clear();
        std::vector<std::pair<std::string, std::string>> parts{{w.name, w.folder}};
        std::vector<platform::FileInfo> chunks;
        const std::string below = platform::join(w.folder, "chunks");
        if (platform::exists(below) && !platform::list_directory(below, chunks)) { w.error = "cannot list " + below; continue; }
        for (const platform::FileInfo& f : chunks) if (f.directory) parts.emplace_back(w.name + "/" + f.name, platform::join(below, f.name));
        std::uint64_t done = 0;
        for (const auto& [name, at] : parts) {
            if (work.cancelled()) return;
            work.step("looking for moved objects in " + w.name, done++, parts.size());
            if (w.open.contains(name)) continue;
            bool named = false;
            bool whole = true;
            const std::vector<scene::DocumentFile> files = scene::document_files(at, nullptr, &whole);
            if (!whole) w.error = "cannot list the objects of " + name;
            for (const scene::DocumentFile& f : files) {
                std::string text;
                if (!platform::read_text(platform::join(at, f.name), text)) { w.error = "cannot read " + f.name + " of " + name; break; }
                constexpr std::string_view kKey = "\"stable\"";
                for (std::size_t p = text.find(kKey); p != std::string::npos && !named; p = text.find(kKey, p + kKey.size()))
                    if (const std::size_t from = text.find('"', p + kKey.size()); from != std::string::npos) named = w.sought.contains(std::strtoull(text.substr(from + 1, 16).c_str(), nullptr, 16));
                if (named) break;
            }
            if (!w.error.empty()) break;
            if (!named) continue;
            std::string why;
            const std::unique_ptr<scene::Document> doc = load_whole(at, why);
            if (doc == nullptr) { w.error = name + " cannot be read: " + why; break; }
            for (const std::uint64_t x : stables_of(*doc)) if (w.sought.contains(x)) w.found.emplace(x, name);
        }
    }
}

void with_looks(Session& s, const char* title, const std::shared_ptr<WorldLook>& look, bool client, const LookAttempt& attempt, const LookDone& done) {
    std::string error;
    const Session::KeptAnswer answer = attempt(s, error);
    if (answer != Session::KeptAnswer::Look) return done(s, answer == Session::KeptAnswer::Opened, error);
    const auto then = [title, look, client, attempt, done](Session& in, bool cancelled) { if (cancelled) done(in, false, "cancelled, nothing more was opened"); else with_looks(in, title, look, client, attempt, done); };
    if (!s.look_beside_frame(title, [look](core::Work& work) { look->look(work); }, then, error, client)) done(s, false, error);
}

// A version that is to replace an open document or one's files.
struct Session::Version {
    std::string name;
    std::unique_ptr<scene::Document> doc;
    scene::FileHashes known;              // the files it is saved over
    std::string what;                     // why the version it replaces is kept
    std::vector<std::string> moved_with;  // scenes it had exchanged objects with
    Stables gone;                         // what it had deleted
    // made by fit_versions
    std::string world;
    const scene::Document* was = nullptr;  // the version it replaces, open or from the files
    Stables has, had;
    std::map<std::string, Stables> there;
    std::vector<std::string> away, own;  // objects it leaves where they stand now, and those that came since and stay
    [[nodiscard]] std::string note() const {
        return (away.empty() ? "" : "; it leaves out " + first_names(away) + ", where they stand now") + (own.empty() ? "" : "; " + first_names(own) + " came into " + name + " since and stays");
    }
};

Session::KeptAnswer Session::fit_versions(Versions& set, WorldLook& l, Unfit& unfit, std::string& error) {
    const auto has_all = [](const auto& big, const auto& part) { return std::ranges::all_of(part, [&](const auto& x) { return big.contains(x); }); };
    const auto in_set = [&](const std::string& name) { return std::ranges::any_of(set, [&](const auto& x) { return x->name == name; }); };
    std::map<std::string, std::pair<std::string, Stables>> others;  // the open documents of streamed worlds that none of these versions is of: their world and objects
    for (const auto& d : documents_) if (const std::string world = streamed_world_of(*project_, d->name); !world.empty() && !in_set(d->name)) others.try_emplace(d->name, world, stables_of(*d->doc));
    for (std::size_t i = 0; i < set.size(); ++i) {
        Version& x = *set[i];
        x.world = streamed_world_of(*project_, x.name);
        if (x.world.empty()) continue;
        const OpenDocument* const open = document(x.name);
        x.was = open != nullptr ? open->doc.get() : nullptr;
        if (open == nullptr) {
            const DiskWork::Read* const closed = l.disk.read(*project_, x.name);
            if (closed == nullptr) continue;
            if (closed->there && !closed->ok) { unfit = {i, {}, {}}; error = "nobody can say what it lacks, for the files of today cannot be read: " + closed->error; return KeptAnswer::Refused; }
            if (closed->there) x.was = &closed->doc;
        }
        x.has = stables_of(*x.doc);
        if (x.was != nullptr) x.had = stables_of(*x.was);
    }
    if (l.disk.waits()) return KeptAnswer::Look;
    // where an object of a version stands now that its document does not have it: in another one that opens with it, an open one, or a closed one's files
    const auto stands = [&](std::size_t i, std::uint64_t is) -> std::string {
        for (std::size_t k = 0; k < set.size(); ++k) if (k != i && set[k]->world == set[i]->world && set[k]->has.contains(is) && (k < i || set[k]->had.contains(is))) return set[k]->name;
        for (const auto& [name, d] : others) if (d.first == set[i]->world && d.second.contains(is)) return name;
        for (const WorldLook::World& w : l.worlds) if (const auto it = w.found.find(is); w.name == set[i]->world && it != w.found.end() && !others.contains(it->second) && !in_set(it->second)) return it->second;
        return {};
    };
    std::vector<WorldLook::World> look;
    for (std::size_t i = 0; i < set.size(); ++i) {
        const Version& x = *set[i];
        if (x.world.empty()) continue;
        Stables sought;
        // one that a version opened with it gives up is nowhere else
        const auto given = [&](std::uint64_t is) { return std::ranges::any_of(set, [&](const auto& y) { return y->world == x.world && y->had.contains(is); }); };
        for (const std::uint64_t is : x.has) if (!given(is) && stands(i, is).empty()) sought.insert(is);
        if (sought.empty()) continue;
        auto w = std::ranges::find(look, x.world, &WorldLook::World::name);
        if (w == look.end()) {
            look.push_back({x.world, {}, {}, {}, {}, {}});
            w = look.end() - 1;
            if (!project_->scene_path(x.world, "", w->folder, error)) { unfit = {i, {}, {}}; return KeptAnswer::Refused; }
            for (const auto& [name, d] : others) if (d.first == x.world) w->open.insert(name);
            for (const auto& y : set) if (y->world == x.world) w->open.insert(y->name);
        }
        w->sought.insert(sought.begin(), sought.end());
    }
    for (const WorldLook::World& w : look) {
        const auto seen = std::ranges::find(l.worlds, w.name, &WorldLook::World::name);
        if (seen != l.worlds.end() && !seen->error.empty()) {
            unfit = {static_cast<std::size_t>(std::ranges::find(set, w.name, [](const auto& x) { return x->world; }) - set.begin()), {}, {}};
            error = "nobody can say whether an object stands in another part of " + w.name + ": " + seen->error;
            return KeptAnswer::Refused;
        }
        if (seen != l.worlds.end() && has_all(seen->sought, w.sought) && has_all(w.open, seen->open)) continue;
        l.worlds = std::move(look);
        return KeptAnswer::Look;
    }
    for (std::size_t i = 0; i < set.size(); ++i) {
        Version& x = *set[i];
        if (x.world.empty()) continue;
        std::vector<std::string> tied;
        Ties ties{tied, {}};
        for (const std::uint64_t is : x.has) if (!x.had.contains(is)) if (const std::string at = stands(i, is); !at.empty()) x.there[at].insert(is);
        for (const auto& [at, which] : x.there) leave_there(*x.doc, x.had, at, which, true, x.away, ties);
        const auto taken = [&](std::uint64_t is) -> std::string {
            for (const auto& y : set) if (y.get() != &x && y->world == x.world && y->has.contains(is)) return y->name;
            for (const auto& [name, d] : others) if (d.first == x.world && d.second.contains(is)) return name;
            return {};
        };
        std::map<std::uint64_t, std::string> came;  // what this version does not know and did not delete would be nowhere: it stays
        for (const std::uint64_t is : x.had) if (!x.has.contains(is) && !x.gone.contains(is) && taken(is).empty()) came.emplace(is, "");
        if (x.was != nullptr) {
            for (const scene::LocalId id : x.was->all())
                if (came.contains(stable_in(*x.was, id)))
                    for (const scene::LocalId below : x.was->subtree(id)) if (const std::string at = taken(stable_in(*x.was, below)); !at.empty()) ties.add(at, x.was->find(id)->name);
            (void)take_along(*x.doc, x.name, *x.was, x.has, came, x.own, ties);
        }
        if (!ties.any) continue;
        unfit = {i, ties.first, tied};
        return KeptAnswer::Refused;
    }
    return KeptAnswer::Opened;
}

Session::KeptAnswer Session::open_versions(Versions& set, WorldLook& l, std::string& error) {
    for (const auto& x : set) if (keep_replaced(l.disk, l.step, x->name, x->what, x->doc.get(), error) == KeptAnswer::Refused) return KeptAnswer::Refused;
    for (const auto& x : set) (void)l.disk.read(*project_, x->name);
    if (l.disk.waits()) return KeptAnswer::Look;
    for (const auto& x : set) {
        const DiskWork::Read* const now = l.disk.read(*project_, x->name);
        replace_document(x->name, std::move(x->doc), std::move(x->known), true, now->ok ? &now->doc : nullptr);
        document(x->name)->moved_with = {x->moved_with.begin(), x->moved_with.end()};
    }
    return KeptAnswer::Opened;
}

Session::KeptAnswer Session::open_kept(KeptOpening& o, std::string& error) {
    if (!beside_frame() && !client_beside()) finish_background_job(kKeepJob);  // an entry is whole before it opens, and its close may take the project along: a window waited beside its frames
    if (project_ == nullptr) { error = "no project"; return KeptAnswer::Refused; }
    if (error = drive_away(); !error.empty()) return KeptAnswer::Refused;
    if (!o.files.empty()) return restore_files(o, error);
    if (!steps_settled(o.disk)) return KeptAnswer::Look;
    const KeptStore store = kept_store();
    struct Kept { std::vector<KeptEntry> entries; std::map<std::string, core::json::Value> states; std::set<std::string> scenes; };
    const Kept* const kept = o.disk.once<Kept>("kept", [store](Kept& k) {
        k.entries = store.list();
        for (const KeptEntry& e : k.entries) {
            (void)read_state(store.path(e.id), k.states[e.id]);
            if (platform::exists(platform::join(store.path(e.id), "document"))) k.scenes.insert(e.id);
        }
    });
    if (kept == nullptr) return KeptAnswer::Look;
    const std::vector<KeptEntry>& all = kept->entries;
    Versions set;
    std::vector<const core::json::Value*> states;  // of the entries, one for each of the set
    bool edited = false;
    for (const std::string& id : o.ids) {
        const auto it = std::ranges::find(all, id, &KeptEntry::id);
        if (it == all.end()) { error = "no kept version " + id; return KeptAnswer::Refused; }
        const std::string scene = platform::join(store.path(id), "document");
        if (!kept->scenes.contains(id)) {
            if (o.ids.size() == 1) { o.files = id; o.files_what = it->what; return restore_files(o, error); }
            error = id + " holds files and no scene: open it alone";
            return KeptAnswer::Refused;
        }
        if (std::ranges::any_of(set, [&](const auto& x) { return x->name == it->document; })) { error = id + " is a second version of " + it->document + ": open one of the two"; return KeptAnswer::Refused; }
        auto x = std::make_unique<Version>();
        const DiskWork::Whole* const read = o.disk.whole(scene);
        if (read != nullptr && read->doc == nullptr) { error = id + " does not open as a scene: " + read->error; return KeptAnswer::Refused; }
        if (read != nullptr) x->doc = std::make_unique<scene::Document>(read->doc->copy());
        x->name = it->document;
        x->what = "open when " + id + " was opened";
        const core::json::Value& state = *states.emplace_back(&kept->states.at(id));
        x->moved_with = names_of(state.find("moved_with"));
        for (const std::string& ref : names_of(state.find("gone"))) if (std::uint64_t is = 0; scene::parse_stable_ref(ref, is)) x->gone.insert(is);
        edited = edited || in_edited_world(it->document);
        set.push_back(std::move(x));
    }
    if (o.disk.waits()) return KeptAnswer::Look;
    finish_files_step();
    if (saving()) finish_save();  // never from files of which half are written
    if (edited) flush_all_world_rehomes(false);
    // the version of `other` that was kept in the same step, unless it opens here
    const auto together = [&](std::size_t i, const std::string& other) -> std::string {
        const core::json::Value* const step = states[i]->find("step");
        if (step == nullptr || std::ranges::any_of(set, [&](const auto& x) { return x->name == other; })) return {};
        for (const KeptEntry& k : all)
            if (k.document == other)
                if (const core::json::Value* const its = kept->states.at(k.id).find("step"); its != nullptr && its->as_int() == step->as_int()) return "project.recover from=" + o.ids[i] + " also=[\"" + k.id + "\"] opens both as they were then";
        return {};
    };
    for (std::size_t i = 0; i < set.size(); ++i) {
        Version& x = *set[i];
        const OpenDocument* const open = document(x.name);
        x.known = open != nullptr ? open->known : x.doc->files();
        // between two scenes an object gets a new id: nothing tells which one it was
        for (const std::string& other : x.moved_with)
            if (const std::string both = together(i, other); !both.empty()) {
                error = "the kept version of " + x.name + " was not opened and nothing changed: objects moved between it and " + other + ", and alone they would be lost or there twice. " + both;
                return KeptAnswer::Refused;
            }
    }
    Unfit unfit;
    const KeptAnswer answer = fit_versions(set, o, unfit, error);
    if (answer == KeptAnswer::Look) return answer;
    if (answer == KeptAnswer::Refused) {
        const std::string& name = set[unfit.which]->name;
        if (unfit.object.empty()) { error = "the kept version of " + name + " was not opened: " + error; return answer; }
        error = "the kept version of " + name + " was not opened and nothing changed: " + unfit.object;
        if (unfit.with.empty()) error += " came into " + name + " since and hangs together with what this version has elsewhere or had deleted. Take it out of there first";
        else {
            error += " hangs together with what stands in " + joined(unfit.with) + " now. Move that back first";
            for (const std::string& other : unfit.with) if (const std::string both = together(unfit.which, other); !both.empty()) { error += ", or " + both; break; }
        }
        return answer;
    }
    std::vector<std::string> elsewhere, stay, notes;
    for (std::size_t i = 0; i < set.size(); ++i) {
        const Version& x = *set[i];
        std::string note = x.note();
        for (const auto& [at, which] : x.there) if (const std::string both = together(i, at); !both.empty()) { note += " (" + both + ")"; break; }
        if (!note.empty()) notes.push_back("the kept version " + o.ids[i] + " of " + x.name + " is open" + note);
        elsewhere.insert(elsewhere.end(), x.away.begin(), x.away.end());
        stay.insert(stay.end(), x.own.begin(), x.own.end());
    }
    if (o.holds == nullptr) {
        // a hold is a lock file in the entry: the look makes it
        using Held = std::unique_ptr<KeptOpening::Holds>;
        Held* held = o.disk.once<Held>("holds", [store, ids = o.ids](Held& h) {
            for (const std::string& id : ids) store.hold(id);
            h.reset(new KeptOpening::Holds{store, ids});
        });
        if (held == nullptr) return KeptAnswer::Look;
        o.holds = std::move(*held);
        o.disk.forget("holds");
        o.step = next_step();
    }
    if (const KeptAnswer opened = open_versions(set, o, error); opened != KeptAnswer::Opened) return opened;
    o.holds.reset();
    ++edits_;
    for (const auto& x : set) o.opened.push_back(x->name);
    for (const std::string& n : notes) log(core::Severity::Info, "editor", n);
    o.stand_elsewhere = std::move(elsewhere);
    o.stay = std::move(stay);
    return KeptAnswer::Opened;
}

bool Session::recover(bool keep, std::string_view kind, bool overwrite_outside, std::string& error) {
    Recovery r;
    r.keep = keep;
    r.kind = std::string(kind);
    r.overwrite = overwrite_outside;
    for (;;) {
        const KeptAnswer answer = recover(r, error);
        if (answer != KeptAnswer::Look) return answer == KeptAnswer::Opened;
        core::Work work(kRecoveryTitle);
        r.look(work);
    }
}

// A copy of another session as a version of its own, with what the open documents of its world hold now.
VersionToKeep Session::copy_to_keep(DiskWork& disk, const std::string& name, const std::shared_ptr<const scene::Document>& doc, const scene::FileHashes& base, const std::vector<std::string>& moved_with) const {
    VersionToKeep v;
    std::string why;
    v.name = name;
    (void)project_->scene_relative(name, v.relative, why);
    v.doc = doc;
    v.base = base;
    v.moved_with = moved_with;
    v.in_world = !streamed_world_of(*project_, name).empty();
    if (v.in_world && doc != nullptr) v.world = open_world_of(name, [&](const OpenDocument& o) { return o.dirty ? disk.copy_of(o) : nullptr; });
    return v;
}

// A copy that is not opened is kept as a version of its own, never deleted; then the folder of its session goes.
Session::KeptAnswer Session::end_recovery(Recovery& r, std::string& error) {
    Recovery::Tail& t = *r.tail;
    struct Told { std::vector<std::string> said; };
    const Told* const told = r.disk.once<Told>("aside " + t.folder, [&t, store = kept_store(), root = project_->resolved_root(), step = r.step](Told& out) {
        for (Recovery::Aside& a : t.aside) {
            std::string entry, said, why;
            a.kept = editor::kept_entry(store, a.version.name, a.what, entry, said, why);
            if (!said.empty()) out.said.push_back(std::move(said));
            a.kept = a.kept && platform::rename(a.folder, platform::join(entry, "document"), &why);
            if (!a.kept) { a.refused = why; continue; }
            a.id = std::string(platform::file_name(entry));
            if (a.version.doc == nullptr) continue;
            Stables gone = a.version.in_world && !a.unknown ? deleted_in(root, a.version.name, a.version.relative, *a.version.doc, &a.version.base, nullptr, a.version.world) : Stables{};
            for (const std::uint64_t x : a.beside) gone.erase(x);
            note_kept_state(entry, step, a.version.in_world, gone, a.version.moved_with);
        }
    });
    if (told == nullptr) return KeptAnswer::Look;
    for (const std::string& line : told->said) log(core::Severity::Info, "editor", line);
    bool done = true;
    for (const Recovery::Aside& a : t.aside) {
        if (!a.kept) { r.trouble.push_back(a.version.name + ": " + a.refused); done = false; }
        else if (!a.damaged.empty()) log(core::Severity::Warning, "editor", "a recovery copy of " + a.version.name + " does not load: " + a.damaged + "; it is kept as " + a.id + (a.older_open ? ", and an older one is open" : ""));
    }
    for (const Recovery::Aside& a : t.aside) {
        if (!a.failed) continue;
        std::string text = "the recovery copy of " + a.version.name + (a.object.empty() ? " does not open: " + a.why : " was not opened: ");
        if (a.object.empty()) {}
        else if (a.with.empty()) text += a.object + " came into " + a.version.name + " since and hangs together with what this copy has elsewhere or had deleted";
        else text += a.object + " hangs together with what stands in " + joined(a.with) + " now";
        if (!a.id.empty()) {
            text += "; it is kept, project.recover from=" + a.id;
            for (const std::string& other : a.with)
                if (const auto o = std::ranges::find_if(t.aside, [&](const Recovery::Aside& x) { return x.version.name == other && x.damaged.empty(); }); o != t.aside.end() && !o->id.empty()) { text += " also=[\"" + o->id + "\"] opens both as they were then"; break; }
        }
        r.trouble.push_back(std::move(text));
    }
    const bool own = r.keep && !t.opens.empty();
    r.over.insert(t.folder);
    r.step = 0;
    const std::unique_ptr<Recovery::Tail> ended = std::move(r.tail);
    // this session's own copy stands before the found one goes
    if (frame_loop && watch_in_background) { if (done) drop_copies(ended->folder, own); return KeptAnswer::Opened; }
    if (own && !write_recovery_copy(error)) return KeptAnswer::Refused;
    if (done) (void)platform::remove_directory(ended->folder);
    return KeptAnswer::Opened;
}

void Session::drop_copies(const std::string& folder, bool after_own) {
    const auto drop = [folder](Session& s) {
        static std::uint64_t removals = 0;
        const auto remove = [folder] { (void)platform::remove_directory(folder); };
        if (std::string error; !s.start_background("recovery-found-" + std::to_string(++removals), "Old recovery copies", remove, {}, error, JobPanels::Leave)) remove();
    };
    if (!after_own) { drop(*this); return; }
    copy_due_ = true;
    write_copy_beside();
    until([drop, wanted = edits_](Session& s, bool closing) {
        const bool stands = s.copied_edits_ >= wanted || !any_unsaved(s.documents_);
        if (stands) drop(s);
        return stands || closing;
    });
}

Session::KeptAnswer Session::recover(Recovery& r, std::string& error) {
    if (project_ == nullptr) { error = "no project"; return KeptAnswer::Refused; }
    if (error = drive_away(); !error.empty()) return KeptAnswer::Refused;
    if (r.kind.empty() || r.kind == "documents") {
        std::string root;
        if (!project_->cache_file(kFolder, root, error)) return KeptAnswer::Refused;
        if (!steps_settled(r.disk)) return KeptAnswer::Look;
        const std::vector<Left>* const left_there = r.disk.once<std::vector<Left>>("left", [root, own = recovery_ != nullptr ? recovery_->folder : std::string()](std::vector<Left>& out) { out = left_behind(root, own); });
        if (left_there == nullptr) return KeptAnswer::Look;
        const std::vector<Left>& found = *left_there;
        if (r.keep) {
            for (const Left& left : found)
                for (const LeftDocument& d : left.documents)
                    if (const OpenDocument* open = document(d.name); open != nullptr && open->dirty && !r.opened.contains(d.name)) {
                        r.trouble.push_back(d.name + " is open with unsaved changes: save or close it first");
                        error = joined(r.trouble);
                        return KeptAnswer::Refused;
                    }
            if (saving()) finish_save();  // never from files of which half are written
            if (world_editing_ != nullptr) flush_all_world_rehomes(false);
        }
        for (const Left& left : found) {
            if (r.over.contains(left.folder)) continue;
            if (r.tail != nullptr && r.tail->folder == left.folder) {
                if (const KeptAnswer answer = end_recovery(r, error); answer != KeptAnswer::Opened) return answer;
                continue;
            }
            struct Copy {
                const LeftDocument* of = nullptr;
                std::string world, why, aside;  // `aside`: what it is kept as when it does not open
                std::shared_ptr<const scene::Document> doc;
                Stables has, gone;
                Unfit unfit;
                bool saved = false, failed = false;
                std::vector<std::pair<const LeftDocument*, std::string>> damaged;  // newer than the one read, and why each does not load
            };
            std::vector<Copy> copies;
            for (const LeftDocument& newest : left.documents) {
                Copy& c = copies.emplace_back();
                c.of = &newest;
                c.world = streamed_world_of(*project_, newest.name);
                std::vector<const LeftDocument*> tries{&newest};
                if (const auto it = left.older.find(newest.name); it != left.older.end()) for (const LeftDocument& t : it->second) tries.push_back(&t);
                for (const LeftDocument* const t : tries) {
                    const DiskWork::Whole* const read = r.disk.whole(t->folder);
                    if (read == nullptr) break;
                    if (read->doc == nullptr) { c.why = read->error; c.damaged.emplace_back(t, c.why); continue; }
                    c.of = t;
                    c.doc = read->doc;
                    if (!c.world.empty()) c.has = stables_of(*c.doc);
                    break;
                }
                if (!r.keep) c.aside = "discarded in the recovery question";
                else if (r.opened.contains(newest.name)) c.aside = "an older recovery copy of a scene recovered from a newer one";
                else {
                    std::string relative, why;
                    (void)project_->scene_relative(newest.name, relative, why);
                    const bool* const saved = r.disk.once<bool>("saved " + newest.folder, [root = project_->resolved_root(), relative, folder = newest.folder](bool& same) {
                        std::string at, away;
                        bool disk_whole = true, copy_whole = true;
                        same = root->inside(relative, at, away) && folder_files(at, nullptr, nullptr, &disk_whole) == folder_files(folder, nullptr, nullptr, &copy_whole) && disk_whole && copy_whole;
                    });
                    if (saved != nullptr && *saved) c.saved = true;
                    else if (saved != nullptr && c.doc == nullptr) { c.aside = "a recovery copy that does not open"; c.failed = true; }
                }
            }
            if (r.disk.waits()) return KeptAnswer::Look;
            // one editor's copies belong together: what one lacks and another has was moved, not deleted, and nobody knows what a damaged one had
            for (Copy& c : copies) {
                if (c.saved || !c.aside.empty() || c.world.empty()) continue;
                if (!left.damaged_copies.empty() || std::ranges::any_of(copies, [&](const Copy& o) { return o.world == c.world && !o.damaged.empty(); })) continue;
                const std::string key = "gone " + c.of->folder;
                const Stables* gone = r.disk.done<Stables>(key);
                if (gone == nullptr) {
                    const VersionToKeep v = copy_to_keep(r.disk, c.of->name, c.doc, c.of->base, c.of->moved_with);
                    gone = r.disk.once<Stables>(key, [v, root = project_->resolved_root()](Stables& out) { out = deleted_in(root, v.name, v.relative, *v.doc, &v.base, nullptr, v.world); });
                }
                if (gone == nullptr) continue;
                c.gone = *gone;
                for (const Copy& o : copies) if (&o != &c && o.world == c.world) for (const std::uint64_t x : o.has) c.gone.erase(x);
            }
            if (r.disk.waits()) return KeptAnswer::Look;
            Versions set;
            for (bool fits = !r.keep; !fits;) {
                set.clear();
                std::vector<Copy*> from;
                Copy* tied = nullptr;
                for (Copy& c : copies) {
                    if (c.saved || !c.aside.empty()) continue;
                    // between two scenes an object gets a new id: nothing tells which one it was
                    for (const std::string& other : c.of->moved_with)
                        if (std::ranges::any_of(copies, [&](const Copy& o) { return o.of->name == other && !o.aside.empty(); })) { c.unfit = {0, "an object", {other}}; tied = &c; }
                    if (tied != nullptr) break;
                    auto x = std::make_unique<Version>();
                    x->name = c.of->name;
                    x->doc = std::make_unique<scene::Document>(c.doc->copy());
                    x->known = c.of->base;
                    x->what = "open when a recovery copy replaced it";
                    x->moved_with = c.of->moved_with;
                    x->gone = c.gone;
                    set.push_back(std::move(x));
                    from.push_back(&c);
                }
                if (tied == nullptr) {
                    Unfit unfit;
                    std::string why;
                    const KeptAnswer answer = fit_versions(set, r, unfit, why);
                    if (answer == KeptAnswer::Look) return answer;
                    if (answer == KeptAnswer::Opened) { fits = true; continue; }
                    tied = from[unfit.which];
                    tied->unfit = std::move(unfit);
                    tied->why = std::move(why);
                }
                tied->aside = "a recovery copy that does not open beside the others";
                tied->failed = true;
            }
            if (r.step == 0) r.step = next_step();
            std::vector<std::string> notes, opens;
            for (const auto& x : set) {
                opens.push_back(x->name);
                if (const std::string note = x->note(); !note.empty()) notes.push_back("the recovery copy of " + x->name + " is open" + note);
            }
            std::string why;
            const KeptAnswer opened = open_versions(set, r, why);
            if (opened == KeptAnswer::Look) return opened;
            if (opened == KeptAnswer::Refused)
                for (Copy& c : copies) if (std::erase(opens, c.of->name) != 0) { c.aside = "a recovery copy that does not open"; c.why = why; c.failed = true; }
            r.opened.insert(opens.begin(), opens.end());
            for (const std::string& n : notes) if (opened == KeptAnswer::Opened) log(core::Severity::Info, "editor", n);
            if (r.keep) {
                for (const LeftPendingRehome& p : left.pending_rehomes)
                    if (std::ranges::find(opens, p.document) != opens.end()) recovered_rehomes_.push_back({p.document, p.roots});
                flush_recovered_world_rehomes();
                edits_ += std::max<std::uint64_t>(1, left.edits);
            }
            r.tail = std::make_unique<Recovery::Tail>();
            r.tail->folder = left.folder;
            r.tail->opens = std::move(opens);
            for (const Copy& c : copies) {
                if (c.aside.empty()) continue;
                Recovery::Aside& a = r.tail->aside.emplace_back(copy_to_keep(r.disk, c.of->name, c.doc, c.of->base, c.of->moved_with));
                a.what = c.aside;
                a.folder = c.of->folder;
                a.why = c.why;
                a.failed = c.failed;
                a.object = c.unfit.object;
                a.with = c.unfit.with;
                for (const Copy& o : copies) if (&o != &c && !c.world.empty() && o.world == c.world) a.beside.insert(o.has.begin(), o.has.end());
                a.unknown = !left.damaged_copies.empty() || std::ranges::any_of(copies, [&](const Copy& o) { return !c.world.empty() && o.world == c.world && !o.damaged.empty(); });
            }
            for (const Left::DamagedCopy& dc : left.damaged_copies) {
                VersionToKeep v;
                v.name = "documents";
                Recovery::Aside& a = r.tail->aside.emplace_back(std::move(v));
                a.what = "a recovery copy whose state.json does not read";
                a.folder = dc.folder;
                a.damaged = "unreadable state.json (" + dc.why + ")";
                a.older_open = r.keep && !r.tail->opens.empty();
                a.failed = r.keep && copies.empty();
                a.why = "unreadable state.json (" + dc.why + ")";
            }
            for (const Copy& c : copies)
                for (const auto& [of, broken] : c.damaged) {
                    if (of == c.of || c.saved) continue;
                    Recovery::Aside& a = r.tail->aside.emplace_back(copy_to_keep(r.disk, of->name, nullptr, of->base, of->moved_with));
                    a.what = "a recovery copy that does not load";
                    a.folder = of->folder;
                    a.damaged = broken;
                    a.older_open = c.doc != nullptr && c.aside.empty();
                }
            if (const KeptAnswer answer = end_recovery(r, error); answer != KeptAnswer::Opened) return answer;
        }
    }
    for (const auto& work : unsaved_work_) {
        if (!(r.kind.empty() || r.kind == work->kind()) || work->recoverable().empty()) continue;
        std::string why;
        if (work->recover(r.keep, r.overwrite, why)) continue;
        const std::vector<std::string> outside = work->left_changed_outside();
        if (!r.overwrite && !outside.empty() && ask_overwrite && !asks_nobody() && ask_overwrite("Another program changed " + joined(outside) + " since. Replace them?") && work->recover(r.keep, true, why)) continue;
        r.trouble.push_back(std::string(work->kind()) + ": " + why);
    }
    error = joined(r.trouble);
    return r.trouble.empty() ? KeptAnswer::Opened : KeptAnswer::Refused;
}

bool Session::read_again(std::string_view name, DiskWork& disk, Reread& out, std::string& error) const {
    out.name = std::string(name);
    const DiskWork::Read& read = *disk.read(*project_, name);
    const std::vector<scene::Issue>& issues = read.issues;
    const std::string stays = std::string(name) + " was not reloaded and stays as it is open: ";
    if (!read.ok) { error = stays + read.error; return false; }
    out.doc = std::make_unique<scene::Document>(read.doc.copy());
    const std::unique_ptr<scene::Document>& doc = out.doc;
    // what the open version has must be in the new one: a file that was left out before, or came since, is none of it
    std::vector<std::string> lost = doc->lost();
    std::erase_if(lost, [&](const std::string& f) { const OpenDocument& open = *document(name); return open.doc->find(scene::LocalId::parse(std::string_view(f).substr(8, f.size() - 13))) == nullptr && (!open.known.contains(f) || std::find(open.unread.begin(), open.unread.end(), f) != open.unread.end()); });
    if (!lost.empty()) { error = stays + joined(lost) + " cannot be read" + (issues.empty() ? std::string() : " (" + issues.front().text() + ")"); return false; }
    out.known = doc->files();
    return true;
}

void Session::note_own_write(std::string_view document_name, std::string_view file, std::uint64_t before, std::uint64_t after) {
    OpenDocument* d = document(document_name);
    if (d == nullptr) return;
    const std::string key(file);
    const bool owned = key == "scene.json" || key == "chunk.json" || (key.starts_with("objects/") && key.ends_with(".json") && key.find('/', 8) == std::string::npos);
    if (!owned) return;
    note_write_during_save(d->name, key, before, after);
    const auto it = d->known.find(key);
    if ((it != d->known.end() ? it->second : 0) != before) return;  // another program wrote in between: the next save asks
    if (after == 0) d->known.erase(key);
    else d->known[key] = after;
}

void Session::note_own_write_at(std::string_view path, std::uint64_t before, std::uint64_t after) {
    const std::string file = platform::normalize(path);
    for (const auto& d : documents_)
        if (std::string folder, error; project_ != nullptr && project_->scene_path(d->name, "", folder, error) && file.starts_with(folder + "/")) note_own_write(d->name, std::string_view(file).substr(folder.size() + 1), before, after);
}

// The answer about a document whose files another program changed since it was opened, for `now` as a save found them.
bool Session::may_replace(OpenDocument& d, const scene::FileHashes& now, const std::string& note, bool overwrite, std::string& error) {
    take_asset_events();
    if (now == d.known || overwrite || (d.overwrites.has_value() && *d.overwrites == now)) return true;
    if (!ask_reload || asks_nobody() || quiet_save_) {
        error = d.name + " changed on disk since it was opened: scene.reload takes the files, overwrite=true keeps the open version";
        return false;
    }
    const ReloadAnswer answer = ask_reload(d.name + note, d.dirty);
    if (answer == ReloadAnswer::Later) { error = d.name + " was not saved: another program changed its files"; return false; }
    if (answer == ReloadAnswer::Reload) {
        const bool beside = beside_frame() && !answers_now();
        error = d.name + (beside ? " is read again from disk and not saved" : " was reloaded from disk and not saved");
        if (std::string why; beside) reload_beside({d.name}, [](Session& s, const std::vector<std::string>&, const std::string& refused) { if (!refused.empty()) s.log(core::Severity::Error, "editor", refused); });
        else if (!reload_scene(d.name, why)) error = why;
        return false;
    }
    d.overwrites = now;
    return true;
}

// What other programs wrote into the open documents, found on any thread.
struct DiskCheck {
    struct Of {
        std::string name, relative;
        std::map<std::string, SeenFile> seen;  // the document's, back with the first look's end
        scene::FileHashes now, known;
        std::shared_ptr<const scene::Document> doc;  // the open version, of one whose files changed
        bool dirty = false, same = false;            // same: the content is the open one in other bytes, as another line end
        std::string note;
    };
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::optional<KeptStore> store;  // to look for a step an earlier editor left open
    bool open_step = false, again = true;
    std::uint64_t project = 0;
    std::vector<Of> of;

    void look() {
        const schema::ReadScope scope("editor");
        if (store) open_step = std::exchange(store, std::nullopt)->left_open();
        for (Of& o : of) {
            std::string folder, why;
            if (!root->inside(o.relative, folder, why)) { o.now.clear(); continue; }
            o.now = folder_files(folder, &o.seen);
            if (o.doc == nullptr || o.now == o.known) continue;
            scene::Document disk;
            std::vector<scene::Issue> issues;
            o.same = !o.dirty && disk.load(root, o.relative, issues) && disk.lost().empty() && disk.files() == o.now && disk.content_hash() == o.doc->content_hash();
            if (!o.same) o.note = removed_note(folder, *o.doc, o.known, o.now);
        }
    }
};

void Session::check_disk(bool again) {
    look_at_chunks(*this);
    if (!ask_reload || unattended() || project_ == nullptr || !files_title_.empty() || saving_ != nullptr) return;  // what a running step or save writes is no other program's
    if (!drive_away().empty() || background_running(kCheckJob)) return;  // no other program changed them
    const auto c = std::make_shared<DiskCheck>();
    c->again = again;
    c->root = project_->resolved_root();
    c->store = kept_store();
    c->project = project_revision_;
    for (const auto& d : documents_) {
        DiskCheck::Of o;
        o.name = d->name;
        if (std::string why; !project_->scene_relative(d->name, o.relative, why)) continue;
        o.seen = std::exchange(d->seen, {});
        c->of.push_back(std::move(o));
    }
    std::string error;
    const auto end = [c](Session& s) { s.take_disk_check(c); };
    if (!beside_frame() || !start_background(kCheckJob, {}, [c] { c->look(); }, end, error)) { c->look(); end(*this); }
}

void Session::check_disk_again(bool again) {
    until([again](Session& s, bool closing) {
        if (!closing && (!s.files_title_.empty() || s.saving_ != nullptr || s.background_running(kCheckJob))) return false;
        if (!closing) s.check_disk(again);
        return true;
    });
}

// The first look lists the files of every document, the second reads those of the changed ones.
void Session::take_disk_check(const std::shared_ptr<DiskCheck>& c) {
    if (project_ == nullptr || c->project != project_revision_) return;
    if (std::exchange(c->open_step, false) && settle_open_steps()) { check_disk_again(c->again); return; }
    std::vector<DiskCheck::Of> changed;
    take_asset_events();
    for (DiskCheck::Of& o : c->of) {
        OpenDocument* const d = document(o.name);
        if (d == nullptr) continue;
        if (d->seen.empty()) d->seen = o.seen;
        if (o.now == d->known || (d->overwrites.has_value() && *d->overwrites == o.now) || (!c->again && d->later == o.now)) continue;
        o.known = d->known;
        o.dirty = d->dirty;
        o.doc = std::make_shared<const scene::Document>(d->doc->copy());
        changed.push_back(std::move(o));
    }
    c->of = std::move(changed);
    if (c->of.empty()) return;
    if (!files_title_.empty() || saving_ != nullptr) { check_disk_again(c->again); return; }
    std::string error;
    const auto end = [c](Session& s) { s.end_disk_check(*c); };
    if (!beside_frame() || !start_background(kCheckJob, {}, [c] { c->look(); }, end, error)) { c->look(); end(*this); }
}

void Session::end_disk_check(DiskCheck& c) {
    if (project_ == nullptr || c.project != project_revision_ || !ask_reload) return;
    // a step, a save or a write of the editor's own came between: they are looked at anew
    const bool stands = files_title_.empty() && saving_ == nullptr && std::ranges::all_of(c.of, [&](const DiskCheck::Of& o) { const OpenDocument* const d = document(o.name); return d == nullptr || d->known == o.known; });
    if (!stands) { check_disk_again(c.again); return; }
    std::vector<std::string> names, all;
    bool unsaved = false;
    for (DiskCheck::Of& o : c.of) {
        OpenDocument* const d = document(o.name);
        if (d == nullptr || o.now == d->known) continue;
        if (o.same) { d->known = std::move(o.now); continue; }  // nothing to ask
        names.push_back(d->name + (d->dirty ? " (unsaved changes)" : "") + o.note);
        unsaved = unsaved || d->dirty;
        all.push_back(d->name);
    }
    if (all.empty()) return;
    const ReloadAnswer answer = ask_reload(joined(names), unsaved);
    if (answer == ReloadAnswer::Later) {
        for (DiskCheck::Of& o : c.of) if (OpenDocument* const d = document(o.name); d != nullptr && std::ranges::find(all, o.name) != all.end()) d->later = std::move(o.now);
        return;
    }
    if (answer == ReloadAnswer::Reload) { reload_asked(std::move(all)); return; }
    for (DiskCheck::Of& o : c.of) {
        OpenDocument* const d = document(o.name);
        if (d == nullptr || std::ranges::find(all, o.name) == all.end()) continue;
        d->overwrites = std::move(o.now);
        mark_unsaved(*d);
        touch("edit");
    }
}

// All together, and with them the other ends of unsaved moves when the person says so.
void Session::reload_asked(std::vector<std::string> all) {
    reload_beside(all, [all](Session& s, const std::vector<std::string>& tied, const std::string& error) {
        if (error.empty()) return;
        if (!tied.empty() && s.ask_reload && s.ask_reload(joined(tied) + " (unsaved changes) too: objects moved between them and " + joined(all), true) == ReloadAnswer::Reload) {
            std::vector<std::string> more = all;
            more.insert(more.end(), tied.begin(), tied.end());
            s.reload_asked(std::move(more));
            return;
        }
        if (!tied.empty() || all.size() == 1) { s.log(core::Severity::Error, "editor", error); return; }
        // one that cannot be read keeps no other from it
        for (const std::string& name : all) s.reload_beside({name}, [](Session& in, const std::vector<std::string>&, const std::string& why) { if (!why.empty()) in.log(core::Severity::Error, "editor", why); });
    });
}

// Values marked to be kept are unsaved work: Play ends first, and the question names the scene they are in.
void Session::end_marked_play(UnsavedScope scope, std::string_view scene) {
    if (const OpenDocument* played = play_scene(); played != nullptr && playing() && play_kept() != 0 &&
        (scope == UnsavedScope::Project || (scope == UnsavedScope::World ? in_edited_world(played->name) : played->name == scene))) stop();
}

bool Session::settle_unsaved(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error) {
    if (!ask_closing(scope, scene, closing, error)) return false;
    return closing.answer != UnsavedAnswer::Discard || discard_unsaved(scope, scene, closing, error);
}

namespace {
bool concerned(const Session& s, UnsavedScope scope, std::string_view scene, const OpenDocument& d) {
    return d.dirty && (scope == UnsavedScope::Project || (scope == UnsavedScope::World ? s.in_edited_world(d.name) : d.name == scene));
}
}  // namespace

// What the other kinds of unsaved work go by: nothing for a scene that is no world of its own.
std::optional<std::string> Session::work_scope(UnsavedScope scope, std::string_view scene) {
    if (scope == UnsavedScope::Project) return std::string();
    if (scope == UnsavedScope::World) return world_editing_ != nullptr ? std::optional<std::string>(world_editing_->world) : std::nullopt;
    const OpenDocument* d = document(scene);
    return d != nullptr && d->doc->kind() == scene::DocumentKind::World ? std::optional<std::string>(d->name) : std::nullopt;
}

std::vector<std::string> Session::unsaved_in(UnsavedScope scope, std::string_view scene) {
    std::vector<std::string> what;
    for (const auto& d : documents_) {
        if (!concerned(*this, scope, scene, *d)) continue;
        // one of the two saved and the other not leaves what moved in both files or in none
        const std::string moved = joined({d->moved_with.begin(), d->moved_with.end()});
        what.push_back(moved.empty() ? d->name : d->name + " (objects moved between it and " + moved + ": save both or neither)");
    }
    if (const std::optional<std::string> in = work_scope(scope, scene)) for (const auto& work : unsaved_work_) if (work->count(*in) != 0) what.push_back(work->describe(*in));
    if (scope == UnsavedScope::Project) {
        if (std::string holder; has_unsaved_project(holder))
            what.push_back(holder.empty() ? std::string("project.json") : "project.json (held by " + holder + ")");
    }
    for (std::string& stroke : open_strokes(scope, scene)) what.push_back(std::move(stroke));
    return what;
}

// The strokes a tool of the Scene view still holds there, after `wait_seconds` for those that end by themselves.
std::vector<std::string> Session::open_strokes(UnsavedScope scope, std::string_view scene, double wait_seconds) {
    const auto there = [&](const std::string& d) { return scope == UnsavedScope::Project || (scope == UnsavedScope::World ? in_edited_world(d) : d == scene); };
    ObjectBrush* const brush = find_object_brush(*this);
    SceneTools* const tools = find_scene_tools(*this);
    if (brush != nullptr && wait_seconds > 0) brush->settle(there, wait_seconds);
    if (tools != nullptr && wait_seconds > 0) tools->settle(there, wait_seconds);
    std::vector<std::string> left;
    if (tools != nullptr) left = tools->unfinished(there);
    if (brush != nullptr) for (std::string& stroke : brush->unfinished(there)) left.push_back(std::move(stroke));
    return left;
}

Session::Asked Session::ask_unsaved_in(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error) {
    closing.answer = UnsavedAnswer::Save;
    if (!closing.discard) (void)open_strokes(scope, scene, 2);
    const std::vector<std::string> what = unsaved_in(scope, scene);
    if (what.empty()) return Asked::Nothing;
    closing.answer = UnsavedAnswer::Discard;
    if (closing.discard) return Asked::Answered;
    if (!ask_unsaved || asks_nobody()) { error = "unsaved changes in " + joined(what) + ": save them first, or discard=true"; return Asked::Refused; }
    closing.answer = ask_unsaved(joined(what));
    if (closing.answer != UnsavedAnswer::Cancel) return Asked::Answered;
    error = kUnsavedCancelled;
    return Asked::Refused;
}

// What a Save writes there: the documents by their own request, or for a world without open changes its other work alone.
std::optional<SaveRequest> Session::closing_save(UnsavedScope scope, std::string_view scene, bool overwrite) {
    if (scope == UnsavedScope::Project) return SaveRequest{.all = true, .overwrite = overwrite};
    if (scope == UnsavedScope::World) return SaveRequest{.world = true, .overwrite = overwrite};
    const OpenDocument* const d = document(scene);
    if (d == nullptr || !d->dirty) return std::nullopt;
    if (in_edited_world(d->name)) return SaveRequest{.world = true, .overwrite = overwrite};
    return SaveRequest{.scenes = {d->name}, .overwrite = overwrite};
}

// The strokes a save cannot end stay open, and with them what they belong to.
bool Session::strokes_ended(UnsavedScope scope, std::string_view scene, std::string& error) {
    const std::vector<std::string> left = open_strokes(scope, scene);
    if (!left.empty()) error = "everything else is saved, not " + joined(left) + ": Escape in the Scene view gives it up, as closing without saving does";
    return left.empty();
}

bool Session::ask_closing(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error) {
    finish_files_step();  // it changes the scene, so the question comes after it
    finish_save();
    corridor_follow_finish(*this);
    end_marked_play(scope, scene);
    if (const Asked asked = ask_unsaved_in(scope, scene, closing, error); asked != Asked::Answered) return asked == Asked::Nothing;
    if (closing.answer == UnsavedAnswer::Discard) return true;
    (void)open_strokes(scope, scene, 10);
    if (std::optional<SaveRequest> request = closing_save(scope, scene, closing.overwrite)) {
        SaveResult r = save_now(std::move(*request));
        error = std::move(r.error);
        if (!r.ok || (scope == UnsavedScope::Project && !wait_project_save(error))) return false;
    } else if (const std::optional<std::string> in = work_scope(scope, scene); in && !save_work(*in, error, closing.overwrite)) return false;
    return strokes_ended(scope, scene, error);
}

bool Session::asks_to_close(UnsavedScope scope, std::string_view scene, const Closing& closing) {
    if (closing.answer != UnsavedAnswer::Discard) return !unsaved_in(scope, scene).empty();
    return std::ranges::any_of(documents_, [&](const auto& d) {
        const auto kept = closing.given_up.find(d->name);
        return concerned(*this, scope, scene, *d) && (kept == closing.given_up.end() || kept->second != d->marks);
    });
}

void Session::settle_beside(UnsavedScope scope, const std::string& scene, Closing closing, Settled then) {
    // what runs already ends first, a save or another command's round
    if (save_ahead()) { save_beside({}, [scope, scene, closing, then](Session& s, const SaveResult&) { s.settle_beside(scope, scene, closing, then); }); return; }
    if (files_turning_ || background_running(kKeepJob)) {
        until([scope, scene, closing, then](Session& s, bool ends) {
            if (ends) { then(s, closing, "the project was closed"); return true; }
            if (s.files_turning_ || s.background_running(kKeepJob)) return false;
            s.settle_beside(scope, scene, closing, then);
            return true;
        });
        return;
    }
    corridor_follow_finish(*this);
    end_marked_play(scope, scene);
    std::string error;
    if (ask_unsaved_in(scope, scene, closing, error) != Asked::Answered) { then(*this, closing, error); return; }
    if (closing.answer == UnsavedAnswer::Discard) { keep_beside(scope, scene, std::move(closing), std::move(then)); return; }
    (void)open_strokes(scope, scene, 10);
    const auto ended = [scope, scene, closing, then = std::move(then)](Session& s, std::string why) {
        if (why.empty()) (void)s.strokes_ended(scope, scene, why);
        then(s, closing, why);
    };
    if (std::optional<SaveRequest> request = closing_save(scope, scene, closing.overwrite)) { save_files(std::move(*request), false, ended); return; }
    if (const std::optional<std::string> in = work_scope(scope, scene)) (void)save_work(*in, error, closing.overwrite);
    ended(*this, error);
}

// The open versions of what is given up, kept beside the frames before anything goes.
void Session::keep_beside(UnsavedScope scope, const std::string& scene, Closing closing, Settled then) {
    struct Kept {
        KeptStore store;
        std::shared_ptr<const platform::ResolvedRoot> root;
        std::int64_t step = 0;
        std::vector<VersionToKeep> documents;
        std::vector<std::string> said, failed;
        void write() {
            for (VersionToKeep& v : documents) {
                std::string line, error;
                if (!v.keep(store, root, step, "not saved when it was closed", line, error)) failed.push_back(error);
                if (!line.empty()) said.push_back(std::move(line));
            }
        }
    };
    const auto kept = std::make_shared<Kept>(Kept{kept_store(), project_->resolved_root(), next_step(), {}, {}, {}});
    closing.given_up.clear();
    DiskWork copies;
    for (const auto& d : documents_) {
        if (!concerned(*this, scope, scene, *d)) continue;
        closing.given_up.emplace(d->name, d->marks);
        kept->documents.push_back(version_of(*d, [&](const OpenDocument& o) { return copies.copy_of(o); }));
    }
    const auto end = [kept, closing = std::move(closing), then = std::move(then)](Session& s) {
        for (const std::string& line : kept->said) s.log(core::Severity::Info, "editor", line);
        for (const std::string& line : kept->failed) s.log(core::Severity::Warning, "editor", line);
        then(s, closing, {});
    };
    std::string error;
    if (!start_background(kKeepJob, "Keeping what is not saved", [kept] { const jobs::BackgroundScope off_frame; kept->write(); }, end, error)) { kept->write(); end(*this); }
}

bool Session::discard_unsaved(UnsavedScope scope, std::string_view scene, const Closing& closing, std::string& error) {
    bool overwrite = closing.overwrite;
    if (const std::optional<std::string> in = work_scope(scope, scene)) {
        // every kind is asked before the first one gives anything up
        std::vector<std::string> outside;
        for (const auto& work : unsaved_work_) if (work->count(*in) != 0) for (std::string& f : work->changed_outside(*in)) outside.push_back(std::move(f));
        if (!outside.empty() && !overwrite) {
            if (!ask_overwrite || asks_nobody()) { error = "another program changed " + joined(outside) + " since: overwrite=true puts the saved state back over it"; return false; }
            if (!ask_overwrite("Another program changed " + joined(outside) + " since. Put the saved state back over it?")) { error = kUnsavedCancelled; return false; }
            overwrite = true;
        }
        for (const auto& work : unsaved_work_)
            if (std::string why; work->count(*in) != 0 && !work->check_discard(*in, overwrite, why)) { error = std::string(work->kind()) + ": " + why; return false; }
        for (const auto& work : unsaved_work_)
            if (std::string why; work->count(*in) != 0 && !work->discard(*in, overwrite, why)) { error = std::string(work->kind()) + ": " + why; return false; }
    }
    const auto leaves = [&](const std::string& d) { return scope == UnsavedScope::Project || (scope == UnsavedScope::World ? in_edited_world(d) : d == scene); };
    if (SceneTools* tools = find_scene_tools(*this)) tools->give_up(leaves);
    if (ObjectBrush* brush = find_object_brush(*this)) brush->give_up(leaves);
    const std::int64_t step = next_step();
    for (const auto& d : documents_) {
        if (!concerned(*this, scope, scene, *d)) continue;
        if (const auto kept = closing.given_up.find(d->name); kept == closing.given_up.end() || kept->second != d->marks) {
            VersionToKeep v = version_of(*d, [](const OpenDocument& o) { return std::shared_ptr<const scene::Document>(std::shared_ptr<void>(), o.doc.get()); });
            std::string said, why;
            const bool ok = v.keep(kept_store(), project_->resolved_root(), step, "not saved when it was closed", said, why);
            if (!said.empty()) log(core::Severity::Info, "editor", said);
            if (!ok) log(core::Severity::Warning, "editor", why);
        }
        d->given_up = d->dirty;
        d->dirty = false;
    }
    if (scope == UnsavedScope::Project) discard_project_save();
    after_save();
    return true;
}

}  // namespace jage::editor
