// A save of the open documents: what is taken from the window's thread, the file steps any thread writes, and what the documents are told (manual 14, "Saving documents").
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/paths.hpp"
#include "collider_check.hpp"
#include "corridor_follow.hpp"
#include "document_files.hpp"
#include "held_prefabs.hpp"
#include "names_elsewhere.hpp"
#include "object_brush.hpp"

namespace jage::editor {

namespace {
std::string listed(const std::vector<std::string>& names, std::string_view between) {
    std::string out;
    for (const std::string& n : names) { if (!out.empty()) out += between; out += n; }
    return out;
}
// Documents read beside an open step may hold its half state, also when no file would change.
std::string open_step_refusal(const std::string& name, const std::string& why) {
    return "cannot save " + name + ": an earlier file step that was cut short is not taken back yet" + (why.empty() ? std::string() : ": " + why) + ". Save again when it can be";
}
void add_line(std::string& to, const std::string& line) { if (!line.empty()) to += (to.empty() ? "" : "\n") + line; }
}  // namespace

struct DocumentSave {
    struct Part {
        std::string name, folder, relative;
        std::unique_ptr<scene::Document> own;  // a save beside the frame writes this copy, one that is waited for the document itself
        const scene::Document* doc = nullptr;
        scene::OlderForms older;
        scene::FileHashes known, disk, others;       // as the document has them, as they are, and what is there as well and in no list of its files
        std::optional<scene::FileHashes> overwrites;  // what another program wrote and a person said to replace
        std::map<std::string, SeenFile> seen;         // the document's, back with the end of the save
        std::string note;                             // for the question about a changed one
        bool changed = false;                         // another program changed its files, and nobody said to replace them
        bool left = false, gone = false;              // stays unsaved; an empty chunk that has no folder either
        std::vector<scene::FileChange> files;
        std::vector<std::uint64_t> wrote;  // the hash of each file's new text, 0 for a removed one
        std::vector<std::size_t> ours;     // of a step that failed, the files that hold the new text all the same
        std::vector<std::string> kept;     // the object files the save left as they are
        std::string foreign;               // the file another program changed meanwhile
        std::uint64_t marks = 0, content = 0;
        struct OwnWrite { std::string file; std::uint64_t before, after; };
        std::vector<OwnWrite> own_writes;  // the window's thread: what the editor wrote past this save while it ran
    };
    struct Group {  // one file step: a scene, or the edited world with all its documents
        std::string name;
        bool world = false, ok = false;
        bool asks = false;  // a part is `changed`: nothing is written before the answer
        std::vector<Part> parts;
        std::string error;
        std::vector<std::string> unwritable;
        std::vector<std::string> said;  // console lines: what was kept, and which saved object names one only an unsaved document has
        std::vector<std::string> missing;
        std::vector<OpenNeighbour> open;  // of the streamed world the parts are in
    };
    std::vector<Group> groups;
    std::vector<std::string> without;
    std::string failed;  // what was refused before anything was written
    std::map<std::string, std::set<std::string>> moved;  // scenes that exchanged objects with a saved one since its last save
    std::string hash_of;
    std::uint64_t written = 0;  // its content as the files hold it
    FileTransactionHost host;
    KeptStore store{std::string()};
    std::int64_t kept_step = 0;
    bool overwrite = false, settled = false;
    std::atomic<bool> open_checked{false}, open_step{false};  // open_step: an earlier one that was cut short comes first
    std::string lock_path;                      // the world's
    platform::FileLock lock;
    std::vector<std::string> stale;  // the world's index files, wrong once its documents are written

    // Reads the files it wrote once more beside the frame, so that the next save and the next look at the disk read none of them on the window's thread.
    static void look_again(Part& p) {
        if (p.own == nullptr) return;
        platform::FileInfo is;
        std::string text;
        for (const scene::FileChange& f : p.files)
            if (const std::string at = platform::join(p.folder, f.name); !f.removed && platform::stat(at, is) && platform::read_text(at, text)) p.seen[f.name] = SeenFile{is.size, scene::file_hash(text), is.modified_ns};
    }

    // Any thread: what is on the disk now, then the files that differ.
    void run(Group& g) {
        if (!look(g)) return;
        write(g);
        if (!g.ok) return;
        if (g.world && !g.parts.empty()) for (const std::string& file : stale) (void)platform::remove_file(file);
        tell_missing_targets(g);
    }

    // A drive that dropped out leaves no files, and no question about them.
    bool stays_away(Group& g) const {
        if (const std::string why = host.refusal ? host.refusal() : std::string(); !why.empty()) g.error = "cannot save " + g.name + ": " + why;
        return !g.error.empty();
    }

    // False when nothing may be written: an error, or a question first.
    bool look(Group& g) {
        JAGE_PROFILE_ZONE("editor.save.look", "editor");
        if (stays_away(g)) return false;
        bool busy = false;
        if (g.world && (!platform::create_directories(std::string(platform::parent_path(lock_path))) || !lock.acquire(lock_path, &busy))) {
            g.error = busy ? "a conversion or another editor's save of world " + g.name + " runs" : "cannot lock world " + g.name;
            return false;
        }
        for (Part& p : g.parts) {
            std::string why, objects;
            if (!host.root->inside(p.relative, p.folder, why) || !host.root->inside(p.relative + "/objects", objects, why)) { g.error = "cannot save " + p.name + ": " + why; return false; }
            p.gone = g.world && p.name != g.name && p.doc->entity_count() == 0 && !platform::exists(p.folder);
        }
        if (g.world && !without.empty()) leave_exchanged(g);
        const auto writes = [](const Part& p) { return !p.left && !p.gone; };
        for (Part& p : g.parts) {
            if (!writes(p)) continue;
            bool whole = true;
            p.disk = folder_files(p.folder, &p.seen, &p.others, &whole);
            // files nobody saw are no other program's: nothing is asked about them
            if (!whole) { g.error = "cannot save " + p.name + ": " + platform::join(p.folder, "objects") + " cannot be read to its end"; return false; }
            if (p.disk == p.known || overwrite || (p.overwrites && *p.overwrites == p.disk)) continue;
            p.changed = g.asks = true;
            p.note = removed_note(p.folder, *p.doc, p.known, p.disk);
        }
        if (g.asks) return false;
        for (Part& p : g.parts) {
            if (!writes(p) || p.disk == p.known) continue;
            std::string line, entry;
            const bool kept = keep_files_in(store, p.name, "the files on disk before a save replaced them", p.folder, line, g.error, &entry);
            if (!line.empty()) g.said.push_back(std::move(line));
            if (!kept) return false;
            if (entry.empty() || g.open.empty()) continue;
            if (std::string why; const auto disk = load_whole(platform::join(entry, "document"), why)) note_kept_state(entry, kept_step, true, deleted_in(host.root, p.name, p.relative, *disk, nullptr, p.doc, g.open), {});
        }
        return true;
    }

    // Documents an object moved between are saved together or not at all: one alone would lose it on disk, or hold it a second time.
    void leave_exchanged(Group& g) {
        struct Objects { Part* p; std::unordered_set<std::uint64_t> now, disk; bool unread = false; };
        std::vector<Objects> all;
        const auto collect = [](const scene::Document& doc, std::unordered_set<std::uint64_t>& out) { for (const scene::LocalId id : doc.all()) if (const scene::Entity* e = doc.find(id); e != nullptr && e->stable != 0) out.insert(e->stable); };
        for (Part& p : g.parts) {
            Objects o{&p, {}, {}};
            collect(*p.doc, o.now);
            scene::Document disk;
            std::vector<scene::Issue> issues;
            if (disk.load(host.root, p.relative, issues)) collect(disk, o.disk); else o.unread = true;
            all.push_back(std::move(o));
        }
        // of one that cannot be read, any object new in the other may be its own
        const auto gave = [](const Objects& from, const Objects& to) { return std::any_of(to.now.begin(), to.now.end(), [&](std::uint64_t s) { return !to.disk.contains(s) && !from.now.contains(s) && (from.unread || from.disk.contains(s)); }); };
        for (bool more = true; more;) {
            more = false;
            for (Objects& a : all)
                if (!a.p->left && std::any_of(all.begin(), all.end(), [&](const Objects& b) { return b.p->left && (gave(a, b) || gave(b, a)); })) { a.p->left = more = true; without.push_back(a.p->name); }
        }
    }

    // One step that a kill takes back.
    void write(Group& g) {
        JAGE_PROFILE_ZONE("editor.save", "editor");
        if (stays_away(g)) return;
        FilePlan plan("Save " + g.name);
        plan.passing = plan.replaces = true;
        std::size_t files = 0;
        std::string refused;
        for (Part& p : g.parts) {
            if (p.left || p.gone) continue;
            if (p.name == hash_of) p.content = p.doc->content_hash();
            std::vector<scene::Issue> issues;
            if (!p.doc->changed_files(p.folder, p.disk, p.older, p.files, issues)) {
                refused += "\n" + p.name + ": " + issues.back().text();
                g.unwritable.push_back(p.name);
                continue;
            }
            // a link that leads out of the project is none of the scene's files
            std::erase_if(p.files, [&](const scene::FileChange& f) { std::string full, leaves; return f.removed && !host.root->inside(p.relative + "/" + f.name, full, leaves); });
            for (scene::FileChange& f : p.files) {
                const std::string path = p.relative + "/" + f.name, at = platform::join(p.folder, f.name);
                p.wrote.push_back(f.removed ? 0 : scene::file_hash(f.text));
                std::optional<core::ContentHash> read_as;
                if (std::string is; platform::exists(at)) {
                    // only what stood there when the files were listed is replaced or removed: 0 for a file that came since
                    const auto other = p.others.find(f.name);
                    const std::uint64_t was = f.before == 0 && other != p.others.end() ? other->second : f.before;
                    if (!platform::read_text(at, is) || scene::file_hash(is) != was) {
                        p.foreign = f.name;
                        g.error = p.name + " was not saved: another program " + (was == 0 ? "added " : "changed ") + f.name + " just now";
                        return;
                    }
                    read_as = core::content_hash(is);
                } else if (f.removed) continue;
                else if (f.before != 0) {
                    p.foreign = f.name;
                    g.error = p.name + " was not saved: another program removed " + f.name + " just now";
                    return;
                }
                ++files;
                if (f.removed) plan.remove(path, read_as); else plan.write(path, std::move(f.text), read_as);
            }
        }
        if (!refused.empty()) { g.error = "cannot save " + g.name + ":" + refused; return; }
        FileResult result;
        g.ok = files == 0 || FileTransaction::apply(host, std::move(plan), result) != nullptr;
        for (Part& p : g.parts) {
            if (p.left || p.gone) continue;
            if (g.ok) { p.kept = p.doc->kept_files(p.folder); look_again(p); continue; }
            for (std::size_t i = 0; i < p.wrote.size(); ++i)
                if (std::string is; !p.files[i].removed && platform::read_text(platform::join(p.folder, p.files[i].name), is) && scene::file_hash(is) == p.wrote[i]) p.ours.push_back(i);
        }
        if (g.ok) return;
        g.error = "cannot save " + g.name + ": " + result.text();
        for (const Part& p : g.parts) {
            const auto its = [&](const FileProblem& f) { return f.path == p.relative || f.path.starts_with(p.relative + "/objects/") || f.path == p.relative + "/" + p.doc->file_name(); };
            if (std::any_of(result.problems.begin(), result.problems.end(), its)) g.unwritable.push_back(p.name);
        }
    }

    // Saved documents that refer to an object only an unsaved one has.
    void tell_missing_targets(Group& g) {
        for (const Part& left : g.parts) {
            if (!left.left) continue;
            scene::Document disk;
            std::vector<scene::Issue> issues;
            std::unordered_set<std::uint64_t> there;
            if (disk.load(host.root, left.relative, issues)) for (const scene::LocalId id : disk.all()) there.insert(disk.find(id)->stable);
            std::vector<std::pair<std::string, std::string>> added;  // the reference and the object's name
            for (const scene::LocalId id : left.doc->all()) if (const scene::Entity* e = left.doc->find(id); !there.contains(e->stable)) added.emplace_back(scene::stable_ref_text(e->stable), e->name);
            if (added.empty()) continue;
            for (const Part& saved : g.parts) {
                if (saved.left || saved.gone) continue;
                std::string text;
                for (const scene::LocalId root : saved.doc->roots()) text += core::json::write_line(saved.doc->entity_json(root));
                for (const auto& [ref, object] : added)
                    if (text.find("\"" + ref + "\"") != std::string::npos) g.missing.push_back(saved.name + " is saved and refers to " + object + ", which only the unsaved " + left.name + " has: save that one too");
            }
        }
    }
};

namespace {
// What the editor wrote past the save, on top of the save's own text or of the file before it, is no other program's change.
void take_own_writes(const DocumentSave::Part& p, scene::FileHashes& known) {
    std::map<std::string, std::set<std::uint64_t>> own;
    for (const DocumentSave::Part::OwnWrite& w : p.own_writes) {
        const auto [at, fresh] = own.try_emplace(w.file);
        if (fresh) {
            const auto it = known.find(w.file);
            at->second.insert(it != known.end() ? it->second : 0);
            for (std::size_t i = 0; i < p.wrote.size(); ++i) if (p.files[i].name == w.file) at->second.insert(p.wrote[i]);
        }
        if (at->second.contains(w.before)) at->second.insert(w.after);
    }
    for (const auto& [file, texts] : own) {
        std::string is;
        const std::string at = platform::join(p.folder, file);
        const std::uint64_t now = platform::read_text(at, is) ? scene::file_hash(is) : 0;
        if (!texts.contains(now) || (now == 0 && platform::exists(at))) continue;
        if (now == 0) known.erase(file); else known[file] = now;
    }
}
// Whether a save failed over a file the editor itself wrote meanwhile: taken anew it holds that write.
bool failed_over_own_write(const DocumentSave& save) {
    return std::ranges::any_of(save.groups, [](const DocumentSave::Group& g) {
        return !g.ok && std::ranges::any_of(g.parts, [](const DocumentSave::Part& p) {
            if (p.changed && !p.own_writes.empty()) return true;  // the save saw it as another program's
            return std::ranges::any_of(p.own_writes, [&](const auto& w) { return w.file == p.foreign || std::ranges::any_of(p.files, [&](const scene::FileChange& f) { return f.name == w.file; }); });
        });
    });
}
}  // namespace

bool Session::saving() const noexcept { return saving_ != nullptr; }
bool Session::saving(std::string_view name) const {
    if (saving_ == nullptr) return false;
    for (const DocumentSave::Group& g : saving_->groups) for (const DocumentSave::Part& p : g.parts) if (p.name == name) return true;
    return false;
}

bool Session::finish_save(std::string* error) {
    std::string failed;
    std::string* const outer = std::exchange(failed_saves_, &failed);
    const bool quiet = std::exchange(quiet_save_, true);
    while (saving_ != nullptr) finish_background_job("files");
    quiet_save_ = quiet;
    failed_saves_ = outer;
    if (outer != nullptr) add_line(*outer, failed);
    const bool ok = failed.empty();
    if (error != nullptr) *error = std::move(failed);
    return ok;
}

void Session::note_failed_save(const std::string& error) {
    ++saves_failed_;
    last_failed_save_ = error;
    if (failed_saves_ != nullptr) add_line(*failed_saves_, error);
}

bool Session::settle_project_files(std::string& error) {
    if (!finish_save(&error)) return false;
    if (!files_title_.empty()) { error = files_title_ + " still changes its files"; return false; }
    if (settle_open_steps(true)) return true;
    error = "an earlier file step that was cut short is not taken back yet" + (open_step_why_.empty() ? std::string() : ": " + open_step_why_);
    return false;
}

bool Session::restoring() const noexcept {
    if (saving_ == nullptr) return false;
    if (saving_->groups.empty()) return true;
    return !saving_->settled && (!saving_->open_checked.load(std::memory_order_acquire) || saving_->open_step.load(std::memory_order_acquire));
}

void Session::finish_restoring() {
    const bool quiet = std::exchange(quiet_save_, true);
    while (saving_ != nullptr) {
        if (saving_->groups.empty()) { finish_background_job("files"); continue; }
        if (saving_->settled) break;
        while (!saving_->open_checked.load(std::memory_order_acquire)) platform::sleep_ns(100'000);
        if (!saving_->open_step.load(std::memory_order_acquire)) break;
        finish_background_job("files");
    }
    quiet_save_ = quiet;
}

void Session::note_write_during_save(std::string_view document, const std::string& file, std::uint64_t before, std::uint64_t after) {
    if (saving_ == nullptr) return;
    for (DocumentSave::Group& g : saving_->groups) for (DocumentSave::Part& p : g.parts) if (p.name == document) p.own_writes.push_back({file, before, after});
}

// The paths and, for a save beside the frame, a copy of every document of the group; what is on the disk is for DocumentSave::look.
bool Session::take_group(DocumentSave& save, const std::string& name, const std::vector<OpenDocument*>& docs, bool copy, std::string& error) {
    DocumentSave::Group g;
    g.name = name;
    for (OpenDocument* d : docs) {
        DocumentSave::Part p;
        p.name = d->name;
        if (std::string why; !project_->scene_relative(d->name, p.relative, why)) { error = "cannot save " + d->name + ": " + why; return false; }
        p.known = d->known;
        p.overwrites = d->overwrites;
        p.older = d->older;
        p.marks = d->marks;
        p.left = std::find(save.without.begin(), save.without.end(), d->name) != save.without.end();
        if (copy) p.own = std::make_unique<scene::Document>(d->doc->copy());
        p.doc = copy ? p.own.get() : d->doc.get();
        g.parts.push_back(std::move(p));
    }
    if (!docs.empty()) g.open = open_world_of(docs.front()->name, [&](const OpenDocument& o) -> std::shared_ptr<const scene::Document> {
        const auto part = std::ranges::find(g.parts, o.name, &DocumentSave::Part::name);
        if (part == g.parts.end() && !o.dirty) return nullptr;
        if (part == g.parts.end() && copy) return std::make_shared<const scene::Document>(o.doc->copy());
        return {std::shared_ptr<void>(), part != g.parts.end() ? part->doc : o.doc.get()};
    });
    for (std::size_t i = 0; i < docs.size(); ++i) {
        g.parts[i].seen = std::move(docs[i]->seen);
        docs[i]->seen.clear();
        if (copy && docs[i]->undo != nullptr) docs[i]->undo->begin_save();
    }
    save.groups.push_back(std::move(g));
    return true;
}

namespace {
constexpr std::int64_t kStrokeNs = 30'000'000'000;  // a save beside the frames lets a stroke go into its scenes first, so long at most
bool written_by(const Session& s, const SaveRequest& request, const std::string& document) {
    return request.all || (request.world && s.in_edited_world(document)) || std::find(request.scenes.begin(), request.scenes.end(), document) != request.scenes.end();
}
bool stroke_goes_in(Session& s, const SaveRequest& request) {
    const ObjectBrush* const brush = find_object_brush(s);
    return brush != nullptr && !s.playing() && brush->lands_soon([&](const std::string& d) { return written_by(s, request, d); });
}
}  // namespace

// What the request writes; a document that is refused is named in `failed` and does not hold the others.
void Session::take_save(const SaveRequest& request, DocumentSave& save, bool copy) {
    JAGE_PROFILE_ZONE("editor.save.take", "editor");
    corridor_follow_finish(*this);
    if (ObjectBrush* const brush = find_object_brush(*this); brush != nullptr && !playing()) {
        // a stroke that was let go belongs into the files: a save beside the frames took its turn behind it, any other waits here
        const auto of = [&](const std::string& d) { return written_by(*this, request, d); };
        if (!copy) brush->settle(of, 2, false);
        for (const std::string& stroke : brush->unfinished(of)) log(core::Severity::Warning, "editor", "Saved without " + stroke);
    }
    if (const std::string away = drive_away(); !away.empty()) { save.failed = "cannot save: " + away; return; }
    save.host = file_host();
    // a save beside the frame looks for one on its job
    if (!copy && !settle_open_steps(true)) {
        save.failed = open_step_refusal(refused_name(request), open_step_why_);
        return;
    }
    flush_all_world_rehomes(false);
    save.without = request.without;
    save.overwrite = request.overwrite;
    save.hash_of = request.hash_of;
    if (const OpenDocument* d = document(request.hash_of); d != nullptr && !d->dirty) save.written = d->doc->content_hash();
    save.host.refusal = [drives = project_->drives()] { std::string away; (void)drives.there(away); return away; };  // play mode runs on copies: a save beside it is allowed
    if (save.host.root == nullptr) { save.failed = "cannot save: the project's cache folder cannot be used"; return; }
    save.store = kept_store();
    save.kept_step = kept_step_ = platform::wall_ns();
    take_asset_events();  // what an import rewrote there is this editor's own write
    std::vector<std::string> scenes = request.scenes;
    if (request.all) for (const auto& d : documents_) if (d->dirty && !in_edited_world(d->name)) scenes.push_back(d->name);
    for (const std::string& name : scenes)
        if (OpenDocument* d = document(name); d != nullptr)
            if (std::string why; !take_group(save, name, {d}, copy, why)) add_line(save.failed, why);
    const bool dirty_world = std::any_of(documents_.begin(), documents_.end(), [&](const auto& d) { return d->dirty && in_edited_world(d->name); });
    if (!(request.world || (request.all && dirty_world))) return;
    std::string why;
    if (!take_world(save, copy, why)) add_line(save.failed, why);
}

bool Session::take_world(DocumentSave& save, bool copy, std::string& error) {
    if (world_editing_ == nullptr) { error = "no streamed world is open"; return false; }
    const std::string world = world_editing_->world;
    if (error = read_only_reason(world); !error.empty()) return false;
    for (const std::string& name : save.without) if (!in_edited_world(name) || document(name) == nullptr) { error = name + " is no open document of world " + world; return false; }
    std::vector<OpenDocument*> docs;
    for (auto& d : documents_) if (d->dirty && in_edited_world(d->name)) docs.push_back(d.get());
    if (!streaming::world_lock_path(*project_, world, save.lock_path, error) || !take_group(save, world, docs, copy, error)) return false;
    save.groups.back().world = true;
    // tools that miss the index ask for jage streaming index; world.open and jage build pack from the documents
    std::string index, why;
    if (streaming::default_index_path(*project_, world, index, why)) save.stale.push_back(std::move(index));
    else log(core::Severity::Warning, "editor", "the stale index of world " + world + " stays: " + why);
    if (std::string client = streaming::packed_index_path(*project_, world, streaming::PackageTarget::Client); !client.empty()) save.stale.push_back(std::move(client));
    return true;
}

std::string Session::refused_name(const SaveRequest& request) const {
    return request.scenes.size() == 1 && !request.world && !request.all ? request.scenes.front() : world_editing_ != nullptr ? world_editing_->world : std::string("the open documents");
}

void Session::put_back(DocumentSave& save) {
    for (DocumentSave::Group& g : save.groups)
        for (DocumentSave::Part& p : g.parts) {
            OpenDocument* d = document(p.name);
            if (d == nullptr) continue;
            if (d->seen.empty()) d->seen = std::move(p.seen);
            if (p.own != nullptr && d->undo != nullptr) d->undo->end_save(false);
        }
}

// A document edited since its copy was taken stays unsaved, on top of the files that are there now.
void Session::end_group(DocumentSave& save, std::size_t group, std::vector<std::string>& saved) {
    DocumentSave::Group& g = save.groups[group];
    for (DocumentSave::Part& p : g.parts) {
        OpenDocument* d = document(p.name);
        if (d == nullptr) continue;
        if (d->seen.empty()) d->seen = std::move(p.seen);
        if (p.own != nullptr && d->undo != nullptr) d->undo->end_save(g.ok && !p.left && !p.gone);
        if (!p.foreign.empty()) d->seen.erase(p.foreign);  // the next save reads it again and asks
        if (p.gone && d->marks == p.marks && g.error.empty() && !g.asks) d->dirty = false;
        if (p.left || p.gone) continue;
        if (!g.ok) {
            // what could not be put back is this editor's own write, no surprise for the next save
            for (std::size_t i = 0; i < p.wrote.size(); ++i) d->tried.emplace(p.files[i].name, p.wrote[i]);
            for (const std::size_t i : p.ours) d->known[p.files[i].name] = p.wrote[i];
            take_own_writes(p, d->known);
            continue;
        }
        for (std::size_t i = 0; i < p.files.size(); ++i) { if (p.files[i].removed) p.disk.erase(p.files[i].name); else p.disk[p.files[i].name] = p.wrote[i]; }
        d->known = std::move(p.disk);
        take_own_writes(p, d->known);
        d->tried.clear();
        d->doc->own_root_files(*p.doc);
        d->unread = std::move(p.kept);
        const std::string left = listed(d->unread, ", ");
        if (!left.empty()) log(core::Severity::Warning, "editor", d->name + " is saved, but not " + left + ": what cannot be read, or was not loaded, stays on disk as it is. Repair it and reload the scene, or move it away");
        d->overwrites.reset();
        saved.push_back(p.name);
        if (p.name == save.hash_of) save.written = p.content;
        ++d->saves;
        if (d->marks != p.marks) continue;
        note_saved(*this, *d);
        d->terrain_changes->saved();
        if (p.own == nullptr && d->undo != nullptr) d->undo->restart_journal();
        d->dirty = false;
        if (!d->moved_with.empty()) save.moved[d->name] = std::exchange(d->moved_with, {});
        if (!in_edited_chunk(d->name)) log_collider_issues(*this, *d->doc, d->name);  // a chunk's re-bake says it
    }
    for (const std::string& line : g.said) log(core::Severity::Info, "editor", line);
    for (const std::string& line : g.missing) log(core::Severity::Warning, "editor", line);
}

// The end of a save. `rest`: what the person's answer has written now, the files another program changed, or the world without what cannot be written.
SaveResult Session::end_save(const SaveRequest& request, DocumentSave& save, std::optional<SaveRequest>& rest) {
    JAGE_PROFILE_ZONE("editor.save.end", "editor");
    SaveResult r;
    r.error = request.refused;
    add_line(r.error, save.failed);
    std::vector<std::string> unwritable;
    SaveRequest again{.overwrite = request.overwrite, .without = request.without, .reason = request.reason, .hash_of = request.hash_of};
    for (std::size_t i = 0; i < save.groups.size(); ++i) {
        DocumentSave::Group& g = save.groups[i];
        end_group(save, i, r.saved);
        if (g.ok) continue;
        if (g.asks) {
            save.lock.release();
            const bool replaced = std::all_of(g.parts.begin(), g.parts.end(), [&](const DocumentSave::Part& p) {
                OpenDocument* const d = p.changed ? document(p.name) : nullptr;
                return d == nullptr || may_replace(*d, p.disk, p.note, request.overwrite, g.error);
            });
            if (replaced) { if (g.world) again.world = true; else again.scenes.push_back(g.name); }
        }
        add_line(r.error, g.error);
        if (g.world) unwritable = g.unwritable;
    }
    for (const auto& [name, others] : save.moved)
        for (const std::string& other : others) {
            const OpenDocument* d = document(other);
            if (d == nullptr || !d->dirty || std::find(r.saved.begin(), r.saved.end(), other) != r.saved.end() || std::find(again.scenes.begin(), again.scenes.end(), other) != again.scenes.end()) continue;
            log(core::Severity::Warning, "editor", name + " is saved and " + other + " is not: objects moved between them, and until " + other + " is saved too they are in both files or in neither");
            note_in_view("Save " + other + " too: objects moved between it and " + name);
        }
    r.hash = save.written;
    if (const OpenDocument* d = document(request.hash_of); r.hash == 0 && d != nullptr && !d->dirty) r.hash = d->doc->content_hash();
    save.lock.release();
    if (again.world || !again.scenes.empty()) {
        again.refused = r.error;
        rest = r.error.empty() ? request : std::move(again);
        r.error.clear();
        return r;
    }
    after_save();
    if (!r.saved.empty()) touch("save");
    if (!r.error.empty()) {
        const bool window = frame_loop && watch_in_background && !quiet_save_;
        if (std::string why; window) write_copy_beside(); else if (!write_recovery_copy(why)) add_line(r.error, why);
        if (!unwritable.empty()) add_line(r.error, "Nothing of world " + world_editing_->world + " was saved; the unsaved work goes into a recovery copy.");
        if (!unwritable.empty()) {
            const std::string names = listed(unwritable, ",");
            if (ask_save_rest && !asks_nobody() && !quiet_save_ && request.without.empty()) {
                if (ask_save_rest(r.error + "\n\nSave the rest without " + names + "? It stays open with its unsaved changes.")) {
                    rest = request;
                    rest->all = false;
                    rest->scenes.clear();
                    rest->world = true;
                    rest->without = unwritable;
                    rest->refused.clear();
                    rest->reason = r.error.substr(0, r.error.find("\nNothing of world "));
                }
            } else r.error += " world.save without=" + names + " saves the rest.";
        }
        return r;
    }
    std::string error;
    for (const std::string& scope : request.all ? std::vector<std::string>{{}} : request.world ? std::vector<std::string>{world_editing_ != nullptr ? world_editing_->world : std::string()} : request.scenes)
        if (!save_work(scope, error, request.overwrite)) { r.error = error; return r; }
    for (const std::string& n : save.without) if (const OpenDocument* d = document(n); d != nullptr && d->dirty) r.unsaved.push_back(n);
    if (!request.reason.empty()) { r.error = "The rest is saved; " + listed(r.unsaved, ", ") + " stays unsaved.\n" + request.reason; return r; }  // a close or a play that asked for the save must not go on
    r.ok = true;
    return r;
}

SaveResult Session::save_now(SaveRequest request) {
    finish_save();
    SaveResult r;
    if (!files_title_.empty()) { r.error = files_title_ + " still changes its files: save when it is done"; return r; }
    for (;;) {
        DocumentSave save;
        take_save(request, save, false);
        for (DocumentSave::Group& g : save.groups) save.run(g);
        std::optional<SaveRequest> rest;
        std::vector<std::string> before = std::move(r.saved);
        r = end_save(request, save, rest);
        r.saved.insert(r.saved.begin(), before.begin(), before.end());
        if (!rest) return r;
        request = std::move(*rest);
    }
}

// In a window the files are looked at and written beside the frame, and a save asked for meanwhile follows it; without one it is over when this returns.
void Session::save_beside(SaveRequest request, SaveDone done) {
    if (!frame_loop || !watch_in_background) { done(*this, save_now(std::move(request))); return; }
    // behind what runs, behind the saves that wait, and behind a stroke of Paint Objects on its way into what it writes: no frame waits for any
    if (saving_ != nullptr || !files_title_.empty() || !next_saves_.empty() || stroke_goes_in(*this, request)) {
        next_saves_.push_back({std::move(request), std::move(done), CallerMarks::current()});
        start_next_save();
        return;
    }
    write_beside(std::move(request), std::move(done));
}

// What an earlier step left open goes back first, beside the frame too: it may wait for a file another program holds.
void Session::take_back_beside(SaveRequest request, SaveDone done, SaveAgain again) {
    again.settled = true;
    const std::string title = "Taking back an unfinished step";
    const auto work = std::make_shared<core::Work>(title);
    const auto recovered = std::make_shared<std::vector<FileTransaction::Recovered>>();
    std::string error;
    saving_ = std::make_shared<DocumentSave>();
    if (!start_background("files", title, [host = file_host(), recovered, work] { *recovered = FileTransaction::settle(host); }, [before = document_files(), recovered, request, done, again](Session& s) {
            s.files_title_.clear();
            s.saving_.reset();
            s.take_settled(before, *recovered);
            s.write_beside(request, done, again);
        }, error)) {
        saving_.reset();
        write_beside(std::move(request), std::move(done), std::move(again));
        return;
    }
    files_title_ = title;
    touch("files");
}

void Session::start_next_save() {
    if (saving_ != nullptr || !files_title_.empty() || next_saves_.empty()) return;
    NextSave& first = next_saves_.front();
    const std::int64_t now = platform::monotonic_ns();
    if (first.since == 0) first.since = now;
    if (stroke_goes_in(*this, first.request) && now - first.since < kStrokeNs) {
        if (std::exchange(first.watched, true)) return;
        // each frame looks again until that save began
        until([](Session& s, bool closing) {
            if (!closing) s.start_next_save();
            return closing || s.next_saves_.empty() || !s.next_saves_.front().watched;
        });
        return;
    }
    NextSave next = std::move(first);
    next_saves_.erase(next_saves_.begin());
    const CallerMarksScope as_asker(next.caller);
    write_beside(std::move(next.request), std::move(next.done));
}

void Session::write_beside(SaveRequest request, SaveDone done, SaveAgain again) {
    static constexpr std::size_t kTries = 4;
    const std::shared_ptr<DocumentSave> save(new DocumentSave);
    take_save(request, *save, true);
    save->settled = again.settled;
    const std::string title = "Save " + (save->groups.size() == 1 ? save->groups.front().name : std::string("all"));
    const auto work = std::make_shared<core::Work>(title);
    save->host.progress = [work](std::string_view stage, std::size_t at, std::size_t of) { work->step(stage, at, of); };
    const auto finish = [save, request, done = std::move(done), again = std::move(again)](Session& s) {
        s.files_title_.clear();
        s.saving_.reset();
        if (save->open_step.load(std::memory_order_acquire)) {
            s.put_back(*save);
            if (!again.settled) { s.take_back_beside(request, done, again); return; }
            SaveResult refused;
            refused.error = open_step_refusal(s.refused_name(request), s.open_step_why_);
            refused.saved = again.saved;
            s.note_failed_save(refused.error);
            done(s, refused);
            s.start_next_save();
            return;
        }
        if (again.tries + 1 < kTries && failed_over_own_write(*save)) {
            SaveAgain next{again.tries + 1, again.saved, again.settled};
            for (std::size_t i = 0; i < save->groups.size(); ++i) s.end_group(*save, i, next.saved);
            save->lock.release();
            s.write_beside(request, done, std::move(next));
            return;
        }
        std::optional<SaveRequest> rest;
        SaveResult r = s.end_save(request, *save, rest);
        r.saved.insert(r.saved.begin(), again.saved.begin(), again.saved.end());
        if (!rest && !r.ok) s.note_failed_save(r.error);
        // at once: what was asked for meanwhile waits for all of this save
        if (rest) s.write_beside(std::move(*rest), [done, before = r.saved](Session& to, const SaveResult& last) {
            SaveResult all = last;
            all.saved.insert(all.saved.begin(), before.begin(), before.end());
            done(to, all);
        });
        else done(s, r);
        s.start_next_save();
    };
    const auto write = [save, work] {
        const jobs::BackgroundScope off_frame;
        const bool open = FileTransaction::left_open(save->host);
        save->open_step.store(open, std::memory_order_release);
        save->open_checked.store(true, std::memory_order_release);
        if (!open) for (DocumentSave::Group& g : save->groups) save->run(g);
    };
    if (save->groups.empty()) { finish(*this); return; }
    saving_ = save;
    std::string error;
    if (!start_background("files", title, write, finish, error)) { write(); finish(*this); return; }
    files_title_ = title;
    touch("files");
}

bool Session::save_scene(OpenDocument& d, std::string& error, bool overwrite) {
    if (in_edited_world(d.name)) return save_world(nullptr, error, overwrite);
    SaveResult r = save_now({.scenes = {d.name}, .overwrite = overwrite});
    error = std::move(r.error);
    return r.ok;
}

bool Session::save_all(std::string& error, bool overwrite) {
    SaveResult r = save_now({.all = true, .overwrite = overwrite});
    error = std::move(r.error);
    return r.ok && wait_project_save(error);
}

bool Session::save_world(std::vector<std::string>* saved, std::string& error, bool overwrite) {
    SaveResult r = save_now({.world = true, .overwrite = overwrite});
    if (saved != nullptr) *saved = std::move(r.saved);
    error = std::move(r.error);
    return r.ok;
}

namespace { bool names_documents(const SaveRequest& r) { return r.all || r.world || !r.scenes.empty(); } }

bool Session::save_ahead() const { return saving_ != nullptr || std::ranges::any_of(next_saves_, [](const NextSave& n) { return names_documents(n.request); }); }

void Session::save_files(SaveRequest request, bool assets, std::function<void(Session&, const std::string&)> then) {
    if (!names_documents(request) && save_ahead()) {  // whoever reads the files waits for the saves asked for, and fails with them
        save_beside({}, [before = saves_failed_, request = std::move(request), assets, then = std::move(then)](Session& s, const SaveResult&) {
            if (s.saves_failed_ != before) then(s, s.last_failed_save_); else s.save_files(request, assets, then);
        });
        return;
    }
    const bool project = request.all, documents = names_documents(request);
    SaveDone saved = [project, assets, then = std::move(then)](Session& s, const SaveResult& r) {
        std::string error = r.error;
        if (!r.ok || (project && s.pending_save_ == nullptr && s.project_dirty_ && !s.save_project(error, true))) { then(s, error); return; }
        const std::shared_ptr<PendingProjectSave> file = project ? s.pending_save_ : nullptr;
        const auto step = [file, assets, wanted = s.assets_revision_, then](Session& to, bool closing) {
            std::string why;
            if (closing) { then(to, "the project was closed"); return true; }
            if (file != nullptr && !to.project_saved(*file, why) && why.empty()) return false;
            if (assets && why.empty()) {
                constexpr std::uint64_t kNever = ~std::uint64_t{0};
                std::uint64_t seen = kNever;
                if (to.assets_ != nullptr && (to.assets_written_ == kNever || to.assets_written_ < wanted)) (void)to.publish_assets(seen);
                if (to.writing_assets()) return false;
                if (to.assets_unwritten_) why = "cannot write the asset manifest";
            }
            then(to, why);
            return true;
        };
        if (!step(s, false)) s.until(step);
    };
    SaveResult nothing;
    nothing.ok = true;
    if (documents) save_beside(std::move(request), std::move(saved)); else saved(*this, nothing);
}

CommandResult save_command(Session& s, SaveRequest request, std::function<core::json::Value(Session&, const SaveResult&)> value) {
    if (s.answers_now()) {
        const SaveResult now = s.save_now(std::move(request));
        return now.ok ? CommandResult::success(value(s, now)) : CommandResult::fail(now.error);
    }
    struct Answer { bool ended = false; CommandResult result; };
    const auto answer = std::make_shared<Answer>();
    const bool person = !s.unattended();
    const auto waited = std::make_shared<bool>(false);
    s.save_beside(std::move(request), [answer, waited, person, value = std::move(value)](Session& to, const SaveResult& r) {
        answer->ended = true;
        answer->result = r.ok ? CommandResult::success(value(to, r)) : CommandResult::fail(r.error);
        if (r.ok || !*waited || !person) return;
        to.log(core::Severity::Error, "editor", r.error);
        if (to.tell_save_failed) to.tell_save_failed(r.error);
    });
    if (answer->ended) return std::move(answer->result);
    *waited = true;
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"saving", core::json::Value(true)}}));
    r.later = [answer](Session&, CommandResult& out) {
        if (!answer->ended) return false;
        out = answer->result;
        return true;
    };
    return r;
}

namespace {
// A command that waits for files beside the frames, then its rest: a client's inside the call that asks for the answer, a person's between two frames.
struct Awaited {
    std::string command;
    core::json::Value params;
    std::uint64_t project = 0;
    bool person = false, over = false;
    std::string error;                                                  // over: why the rest does not run
    std::function<std::optional<CommandResult>(Session&, Awaited&)> rest;  // nothing: there is more to wait for
    LaterAnswer next;                                          // the rest's own answer comes later too
    std::optional<CommandResult> answer;
    std::optional<Session::EditMark> began;  // of the rest of a command that records
    bool recorded = false;
    bool within = false;  // it waits inside another one's rest, which records and tells for both
    CallerMarks caller;
};
constinit thread_local bool in_rest = false;

std::optional<CommandResult> rest_of(Session& s, Awaited& w) {
    const bool outer = std::exchange(in_rest, true);
    std::optional<CommandResult> r = w.rest(s, w);
    in_rest = outer;
    return r;
}

bool look_at(Session& s, Awaited& w) {
    if (w.answer) return true;
    const CallerMarksScope as_caller(w.caller);
    const EditorCommand* const command = find_editor_command(w.command);
    const bool records = command != nullptr && command->records && !w.within;
    CommandResult out;
    const auto record = [&] {
        if (!records || std::exchange(w.recorded, true)) return;
        s.record_command(w.command, out.resolved.type() == core::json::Type::Object ? out.resolved : w.params);
        for (const SessionHook& h : session_hook_registry.all()) if (h.after_edit != nullptr) h.after_edit(s, w.command, *w.began);
    };
    if (records && w.over && !w.began) w.began = s.edit_mark();
    if (w.next) {
        if (!w.next(s, out)) { if (out.made) record(); return false; }  // the edit is made, only its answer is not there yet
    }
    else if (!w.over) return false;
    else {
        if (!w.error.empty()) out = CommandResult::fail(w.error);
        else if (s.project_revision() != w.project) out = CommandResult::fail("the project was closed");
        else if (std::optional<CommandResult> r = rest_of(s, w)) out = std::move(*r);
        else return false;
        if (out.later) { if (out.made) record(); w.next = std::move(out.later); return false; }
    }
    if (out.ok) record();
    out.unlogged = out.ok && w.within && command != nullptr && command->records;
    if (!out.ok && !out.refused && !w.within) s.log(core::Severity::Warning, "editor", w.command + ": " + out.error);
    if (!w.error.empty() && w.error != kUnsavedCancelled && w.person && s.tell_save_failed) s.tell_save_failed(w.error);
    w.answer = std::move(out);
    return true;
}

void watch(Session& s, const std::shared_ptr<Awaited>& w) {
    s.until([w](Session& to, bool closing) {
        if (!closing) return look_at(to, *w);
        // a rest that opens another project goes on past the end of this one
        if (w->next && !w->answer) watch(to, w);
        else if (!w->answer) w->answer = CommandResult::fail(w->command + ": the project was closed");
        return true;
    });
}

// After what `w` waits for was asked for: the rest at once when it is over already, else its answer later.
CommandResult answer_after(Session& s, const std::shared_ptr<Awaited>& w) {
    if (w->over) {
        if (!w->error.empty()) return CommandResult::fail(w->error);
        if (std::optional<CommandResult> r = w->rest(s, *w)) return std::move(*r);
    }
    w->person = !s.unattended();
    if (w->person) watch(s, w);
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"saving", core::json::Value(true)}}));
    r.later = [w](Session& to, CommandResult& out) {
        if (!w->person) (void)look_at(to, *w);
        if (!w->answer) return false;
        out = *w->answer;
        return true;
    };
    return r;
}

std::shared_ptr<Awaited> awaited_by(Session& s, std::string_view command, const CommandArgs& a) {
    const auto w = std::make_shared<Awaited>();
    w->command = std::string(command);
    w->params = a.params;
    w->project = s.project_revision();
    w->within = in_rest;
    w->caller = CallerMarks::current();
    return w;
}
}  // namespace

CommandResult saved_first(Session& s, std::string_view command, const CommandArgs& a, SaveRequest request, bool assets, std::function<CommandResult(Session&)> rest) {
    if (!s.saves_beside()) {
        std::string error;
        const bool project = request.all;
        SaveResult r;
        if (names_documents(request)) r = s.save_now(std::move(request)); else r.ok = s.settle_project_files(r.error);
        if (!r.ok) return CommandResult::fail(std::move(r.error));
        if (project && !s.wait_project_save(error)) return CommandResult::fail(std::move(error));
        if (assets && !s.save_assets()) return CommandResult::fail("cannot write the asset manifest");
        return rest(s);
    }
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    w->rest = [rest = std::move(rest)](Session& to, Awaited&) { return std::optional<CommandResult>(rest(to)); };
    s.save_files(std::move(request), assets, [w](Session&, const std::string& error) { w->error = error; w->over = true; });
    return answer_after(s, w);
}

CommandResult looked_first(Session& s, std::string_view command, const CommandArgs& a, std::string title, std::function<void()> look, std::function<CommandResult(Session&)> rest) {
    if (!s.saves_beside()) { look(); return rest(s); }
    if (!s.files_running().empty()) return in_turn(s, command, a);
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    const auto stopped = std::make_shared<bool>(false);
    w->rest = [rest = std::move(rest), stopped](Session& to, Awaited&) { return std::optional<CommandResult>(*stopped ? CommandResult::fail("cancelled, nothing was changed") : rest(to)); };
    std::string error;
    const auto ended = [w, stopped](Session&, bool cancelled) { *stopped = cancelled; w->over = true; };
    if (!s.look_beside_frame(std::move(title), [look = std::move(look)](core::Work&) { look(); }, ended, error, true)) return CommandResult::fail(std::move(error));
    return answer_after(s, w);
}

namespace {
void reload_each(Session& s, const std::shared_ptr<Awaited>& w, const std::shared_ptr<ReloadsRefused>& refused, const std::shared_ptr<const std::vector<std::string>>& names, std::size_t at) {
    if (at == names->size()) { w->over = true; return; }
    const Session::Beside beside(s);
    s.reload_beside({(*names)[at]}, [w, refused, names, at](Session& to, const std::vector<std::string>&, const std::string& error) {
        if (!error.empty()) refused->emplace((*names)[at], error);
        reload_each(to, w, refused, names, at + 1);
    });
}
}  // namespace

CommandResult reloaded_first(Session& s, std::string_view command, const CommandArgs& a, std::vector<std::string> names, std::function<CommandResult(Session&, const ReloadsRefused&)> rest) {
    const auto refused = std::make_shared<ReloadsRefused>();
    if (!s.saves_beside()) {
        for (const std::string& name : names) if (std::string error; !s.reload_scene(name, error)) refused->emplace(name, std::move(error));
        return rest(s, *refused);
    }
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    w->rest = [rest = std::move(rest), refused](Session& to, Awaited&) { return std::optional<CommandResult>(rest(to, *refused)); };
    reload_each(s, w, refused, std::make_shared<const std::vector<std::string>>(std::move(names)), 0);
    return answer_after(s, w);
}

CommandResult files_first(Session& s, std::string_view command, const CommandArgs& a, FilePlan plan, std::function<CommandResult(Session&, const scene::Result&)> rest,
                          std::function<std::optional<scene::Command>(const scene::Document&)> make) {
    if (!s.saves_beside()) {
        FileResult files;
        const scene::Result made = s.apply_files(plan, files, std::move(make));
        return rest(s, made);
    }
    if (!s.files_running().empty()) return in_turn(s, command, a);
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    const auto made = std::make_shared<scene::Result>();
    w->rest = [rest = std::move(rest), made](Session& to, Awaited&) { return std::optional<CommandResult>(rest(to, *made)); };
    Session::FilesCommand change;
    if (make != nullptr) change = [w, &s, make = std::move(make)](const scene::Document& now) { w->began = s.edit_mark(); return make(now); };
    // the rest follows its step at once, before another edit comes between them
    const auto waits = std::make_shared<bool>(false);
    {
        const Session::Beside beside(s);
        s.run_files(std::move(plan), s.active() != nullptr ? s.active()->name : std::string(), std::move(change), [w, made, waits](Session& to, const scene::Result& r, const FileResult&) {
            *made = r;
            w->over = true;
            if (*waits) (void)look_at(to, *w);
        });
    }
    CommandResult out = answer_after(s, w);
    *waits = true;
    return out;
}

CommandResult turned_first(Session& s, std::string_view command, const CommandArgs& a, bool redo, std::function<CommandResult(Session&, const scene::Result&)> rest) {
    if (!s.saves_beside()) return rest(s, redo ? s.redo() : s.undo());
    const Session::EditMark began = s.edit_mark();
    scene::Result r;
    {
        const Session::Beside beside(s);
        r = redo ? s.redo() : s.undo();
    }
    if (std::size_t waiting = 0; r.kept && !s.files_running().empty()) {
        const CallerMarks caller = CallerMarks::current();
        const std::shared_ptr<Session::WaitingTurn> last = last_waiting(s, command, &waiting, &caller);
        return waiting < 2 ? in_turn(s, command, a) : last->answer();
    }
    if (!r.running) return rest(s, r);
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    w->over = true;
    w->began = began;
    w->rest = [rest = std::move(rest), r, turn = s.file_turn](Session& to, Awaited&) -> std::optional<CommandResult> {
        if (turn == to.file_turn && !to.files_running().empty()) return std::nullopt;
        scene::Result ended = r;
        ended.running = false;
        ended.reason = turn->reason;
        ended.ok = ended.reason.empty();
        return rest(to, ended);
    };
    const std::string title = s.files_running();
    CommandResult out = answer_after(s, w);
    if (out.later) out.value = core::json::Value(core::json::Object{{"running", core::json::Value(title)}});
    return out;
}

CommandResult in_steps(Session& s, const CommandArgs& a, std::function<std::optional<CommandResult>(Session&)> step) {
    const EditorCommand* const command = find_editor_command(a.command);
    const auto once = [step = std::move(step), records = command != nullptr && command->records](Session& to) {
        CommandLogHold parts(to);
        std::optional<CommandResult> r = step(to);
        if (records) parts.drop();
        return r;
    };
    if (!s.saves_beside()) {
        const Session::AtOnce now(s);
        std::optional<CommandResult> r = once(s);
        return r ? std::move(*r) : CommandResult::fail("a part of it did not end");
    }
    const std::shared_ptr<Awaited> w = awaited_by(s, a.command, a);
    w->began = s.edit_mark();
    w->rest = [once](Session& to, Awaited&) { const Session::Beside beside(to); return once(to); };
    CommandResult out = answer_after(s, w);
    w->over = true;  // from the next frame on: inside this call every part would run at once
    return out;
}

std::optional<CommandResult> CommandPart::run(Session& s, std::string_view command, const core::json::Value& params) {
    if (!std::exchange(runs, true)) asked = s.run(command, params);
    if (asked.later) {
        const auto later = asked.later;
        CommandResult r;
        if (!later(s, r)) return std::nullopt;
        asked = std::move(r);
        asked.later = nullptr;
        if (std::exchange(asked.unlogged, false)) s.record_command(command, asked.resolved.type() == core::json::Type::Object ? asked.resolved : params);
    }
    runs = false;
    return std::exchange(asked, CommandResult());
}

CommandResult checked_first(Session& s, std::string_view command, const CommandArgs& a, std::string title, std::function<void()> check, std::function<CommandResult(Session&)> rest) {
    if (!s.saves_beside()) { check(); return rest(s); }
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    w->rest = [rest = std::move(rest)](Session& to, Awaited&) { return std::optional<CommandResult>(rest(to)); };
    std::string error;
    if (!s.start_background(command, std::move(title), std::move(check), [w](Session&) { w->over = true; }, error)) return CommandResult::fail(std::move(error));
    return answer_after(s, w);
}

CommandResult answer_beside(Session& s, const CommandArgs& a, std::string title, std::function<CommandResult()> work, std::function<CommandResult(Session&, CommandResult)> then) {
    const auto made = std::make_shared<CommandResult>();
    const auto rest = [made, then = std::move(then)](Session& to) { return then ? then(to, std::move(*made)) : std::move(*made); };
    if (!s.saves_beside()) { *made = work(); return rest(s); }
    const std::shared_ptr<Awaited> w = awaited_by(s, a.command, a);
    w->rest = [rest](Session& to, Awaited&) { return std::optional<CommandResult>(rest(to)); };
    static std::uint64_t asked = 0;  // two clients may ask the same at once
    std::string error;
    if (!s.start_background(std::string(a.command) + " " + std::to_string(++asked), std::move(title), [work = std::move(work), made] { *made = work(); }, [w](Session&) { w->over = true; }, error))
        return CommandResult::fail(std::move(error));
    return answer_after(s, w);
}

namespace {
// The annotation drafts of a project that is to go, written by a job; asked again once a mark came since.
struct DraftCheck { std::uint64_t state = 0; bool over = false; std::string why; };
// True once `w` may go on or its error says what would be lost; false while the job runs, after which `w` is looked at again.
bool drafts_checked(Session& s, const std::shared_ptr<Awaited>& w, const std::shared_ptr<DraftCheck>& check) {
    const AnnotationDrafts drafts = annotation_drafts(s);
    if (!drafts.keep) return true;
    if (!check->over || check->state != drafts.state) {
        check->state = drafts.state;
        check->over = w->over = false;
        static std::uint64_t asked = 0;  // two commands may ask at once
        std::string error;
        if (s.start_background("annotate.keep " + std::to_string(++asked), "Keep the annotation's draft", [check, keep = drafts.keep] { check->why = keep(); }, [w, check](Session&) { check->over = w->over = true; }, error)) return false;
        check->why = drafts.keep();
        check->over = w->over = true;
    }
    w->error = check->why;
    return true;
}
}  // namespace

CommandResult settled_first(Session& s, std::string_view command, const CommandArgs& a, UnsavedScope scope, std::string scene, Closing closing, GivesUp gives_up,
                            std::function<CommandResult(Session&, const Closing&)> rest) {
    const auto go = [scope, scene, gives_up, rest = std::move(rest)](Session& to, const Closing& settled) {
        std::string error;
        if (gives_up == GivesUp::First && settled.answer == UnsavedAnswer::Discard && !to.discard_unsaved(scope, scene, settled, error)) return CommandResult::fail(std::move(error));
        return rest(to, settled);
    };
    if (!s.saves_beside()) {
        std::string error;
        if (scope == UnsavedScope::Project && !annotation_drafts_kept(s, error)) return CommandResult::fail(std::move(error));
        return s.ask_closing(scope, scene, closing, error) ? go(s, closing) : CommandResult::fail(std::move(error));
    }
    const std::shared_ptr<Awaited> w = awaited_by(s, command, a);
    const auto settled = std::make_shared<Closing>();
    const auto settle = [scope, scene, closing, settled](Session& to, const std::shared_ptr<Awaited>& of) {
        of->over = false;
        to.settle_beside(scope, scene, closing, [settled, of](Session&, const Closing& c, const std::string& error) { *settled = c; of->error = error; of->over = true; });
    };
    const auto begun = std::make_shared<bool>(false);
    const auto check = std::make_shared<DraftCheck>();
    w->rest = [scope, scene, settled, settle, go, begun, check, self = std::weak_ptr<Awaited>(w)](Session& to, Awaited&) -> std::optional<CommandResult> {
        const std::shared_ptr<Awaited> of = self.lock();
        // a refused draft is told before anything is asked about, and one that got a mark since before the project goes
        if (scope == UnsavedScope::Project && !drafts_checked(to, of, check)) return std::nullopt;
        if (!of->error.empty()) return CommandResult::fail(of->error);
        while (!*begun || to.files_running().empty()) {
            // an edit made meanwhile is asked about like the first ones
            if (std::exchange(*begun, true) && !to.asks_to_close(scope, scene, *settled)) return go(to, *settled);
            settle(to, of);
            if (!of->over) return std::nullopt;
            if (!of->error.empty()) return CommandResult::fail(of->error);
        }
        return std::nullopt;  // the edit of a step whose files change now comes with them
    };
    w->over = true;
    return answer_after(s, w);
}

}  // namespace jage::editor
