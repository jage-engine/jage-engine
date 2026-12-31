#include "terrain_unsaved.hpp"

#include <algorithm>
#include <set>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
constexpr std::string_view kFolder = "recovery/terrain";
constexpr std::string_view kRecord = "record.jsonl";
constexpr std::string_view kLock = "lock";

TerrainUnsaved::State state_of_bytes(const std::vector<std::uint8_t>& bytes) { return {true, core::sha256(bytes)}; }
std::string_view text_view(const std::vector<std::uint8_t>& bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }
std::string text_of(const TerrainUnsaved::State& s) { return s.present ? s.hash.hex() : std::string(); }
bool state_from(const Value* v, TerrainUnsaved::State& out) {
    out = {};
    if (v == nullptr || v->type() != Type::String) return false;
    const std::string& t = v->as_string();
    if (t.empty()) return true;
    if (t.size() != 64) return false;
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = digit(t[2 * i]), lo = digit(t[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.hash.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    out.present = true;
    return true;
}
bool copy_name(std::string_view name) {
    return name.ends_with(".bin") && name.size() > 4 && std::all_of(name.begin(), name.end() - 4, [](char c) { return c >= '0' && c <= '9'; });
}
bool tile_file(std::string_view path) {
    const std::string_view name = platform::file_name(path);
    return name == scene::kTerrainFile || name == terrain::kSculptFile || name == scene::kPaintFile || name == scene::kBlendFile || name == scene::kHolesFile;
}
std::string chunk_key_of(std::string_view rel_path) {
    return tile_file(rel_path) ? std::string(platform::parent_path(rel_path)) : std::string(rel_path);
}
bool of_world(std::string_view scope, std::string_view world) { return scope.empty() || scope == world || (scope.starts_with(world) && scope.substr(world.size()).starts_with('/')); }
bool covers(std::string_view scope, const std::vector<std::string>& worlds) { return std::any_of(worlds.begin(), worlds.end(), [&](const std::string& w) { return of_world(scope, w); }); }
void unite(std::vector<std::string>& into, const std::vector<std::string>& more) { for (const std::string& w : more) if (std::find(into.begin(), into.end(), w) == into.end()) into.push_back(w); }
std::string listed(const std::vector<std::string>& files) {
    std::string text;
    for (std::size_t i = 0; i < files.size() && i < 4; ++i) text += (i == 0 ? "" : ", ") + files[i];
    return text + (files.size() > 4 ? ", ... (" + std::to_string(files.size()) + " files)" : "");
}
void unique_push(std::vector<std::string>& list, std::string value) {
    if (std::find(list.begin(), list.end(), value) == list.end()) list.push_back(std::move(value));
}
}  // namespace

TerrainUnsaved::TerrainUnsaved(const scene::Project& project) : project_(project) {
    if (!project_.cache_file(kFolder, root_, refused_)) { root_.clear(); return; }
    std::vector<platform::FileInfo> list;
    if (!platform::exists(root_) || !platform::list_directory(root_, list)) return;
    for (const platform::FileInfo& f : list) {
        if (!f.directory || f.link) continue;
        Set set;
        set.folder = platform::join(root_, f.name);
        set.lock = std::make_unique<platform::FileLock>();
        // a folder whose lock is held belongs to an editor that runs
        if (!set.lock->acquire(platform::join(set.folder, kLock))) continue;
        // the record comes before the first terrain file, so without one nothing was written
        if (!platform::exists(platform::join(set.folder, kRecord))) { (void)drop(set); continue; }
        if (!read_record(set)) {
            core::emit(core::Severity::Warning, "editor", "unsaved terrain of an earlier session is not readable and stays in " + set.folder);
            continue;
        }
        // strokes undone before the end left nothing to ask about
        const bool differs = std::any_of(set.entries.begin(), set.entries.end(), [&](const auto& e) { State now; std::string ignored; return !state_of(e.first, now, nullptr, ignored) || now != e.second.original; });
        if (!differs) { (void)drop(set); continue; }
        left_.push_back(std::move(set));
    }
    std::sort(left_.begin(), left_.end(), [](const Set& a, const Set& b) { return a.wall_ns != b.wall_ns ? a.wall_ns < b.wall_ns : a.folder < b.folder; });
}

TerrainUnsaved::~TerrainUnsaved() {
    std::string ignored;
    const bool settled = settle({}, ignored);
    if (settled && count() == 0) (void)drop(own_);
    std::vector<std::function<void()>> cancels;
    (void)writes_.give_up_scope({}, cancels);
    for (auto& fn : cancels) if (fn) fn();
    pending_.clear();
}

bool TerrainUnsaved::full_path(const std::string& relative, std::string& full, std::string& error) const { return project_.resolved_root()->inside(relative, full, error); }

bool TerrainUnsaved::state_of(const std::string& relative, State& out, std::vector<std::uint8_t>* bytes, std::string& error) const {
    out = {};
    std::string full;
    if (!full_path(relative, full, error)) return false;
    if (!platform::exists(full)) return true;
    std::vector<std::uint8_t> local;
    std::vector<std::uint8_t>& into = bytes != nullptr ? *bytes : local;
    if (!platform::read_file(full, into)) { error = "cannot read " + full; return false; }
    out = state_of_bytes(into);
    return true;
}

bool TerrainUnsaved::begin(std::string& error) {
    if (own_.lock != nullptr) return true;
    if (root_.empty()) { error = refused_.empty() ? "no project cache" : refused_; return false; }
    if (!project_.drives().there(error)) return false;
    if (!platform::create_directories(root_)) { error = "cannot create " + root_; return false; }
    const std::string base = std::to_string(platform::current_process_id()) + "-" + std::to_string(platform::monotonic_ns());
    for (int k = 0; k < 100; ++k) {
        const std::string folder = platform::join(root_, k == 0 ? base : base + "-" + std::to_string(k));
        if (platform::exists(folder) || !platform::create_directories(folder)) continue;
        auto lock = std::make_unique<platform::FileLock>();
        if (!lock->acquire(platform::join(folder, kLock))) continue;
        own_.folder = folder;
        own_.lock = std::move(lock);
        return true;
    }
    error = "cannot create a recovery folder in " + root_;
    return false;
}

Value TerrainUnsaved::line_of(std::int64_t wall_ns, std::uint64_t edits, std::uint32_t copies, const Entries& entries, bool whole) {
    Array files;
    for (const auto& [path, e] : entries) {
        Array worlds;
        for (const std::string& w : e.worlds) worlds.emplace_back(w);
        files.emplace_back(Object{
            {"path", Value(e.path)},
            {"worlds", Value(std::move(worlds))},
            {"copy", Value(e.copy.empty() ? std::string() : std::string(platform::file_name(e.copy)))},
            {"original", Value(text_of(e.original))},
            {"last", Value(text_of(e.last))},
            {"next", Value(text_of(e.next))},
            {"back", Value(e.back.empty() ? std::string() : std::string(platform::file_name(e.back)))},
            {"outside", Value(e.outside)},
            {"latest", Value(e.latest)},
        });
    }
    return Value(Object{{"version", Value(1)}, {"whole", Value(whole)}, {"time", Value(wall_ns)}, {"edits", Value(static_cast<std::int64_t>(edits))}, {"copies", Value(static_cast<std::int64_t>(copies))}, {"files", Value(std::move(files))}});
}

bool TerrainUnsaved::Record::rewrite(const std::string& text, std::uint64_t edits, std::uint32_t copies, std::string& error) {
    const std::lock_guard lock(mutex);
    file.reset();
    if (!platform::write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) { error = "cannot write " + path; return false; }
    file = std::make_unique<platform::AppendFile>();
    if (!file->open(path)) file.reset();
    has_whole = true;
    max_edits = std::max(max_edits, edits);
    max_copies = std::max(max_copies, copies);
    return true;
}

bool TerrainUnsaved::Record::append_entries(std::int64_t wall_ns, std::uint64_t edits, std::uint32_t copies, const Entries& entries, std::string& error) {
    const std::lock_guard lock(mutex);
    const bool whole = !has_whole;
    max_edits = std::max(max_edits, edits);
    max_copies = std::max(max_copies, copies);
    std::string line = core::json::write_line(line_of(wall_ns, max_edits, max_copies, entries, whole));
    if (!line.ends_with('\n')) line += '\n';
    if (!whole && file != nullptr) {
        if (file->write(line) && file->sync()) return true;
        file.reset();
        error = "cannot write " + path;
        return false;
    }
    std::string text;
    if (!whole && platform::exists(path) && !platform::read_text(path, text)) { error = "cannot read " + path; return false; }
    if (!whole) text.resize(text.rfind('\n') == std::string::npos ? 0 : text.rfind('\n') + 1);
    const std::string full = whole ? line : text + line;
    file.reset();
    if (!platform::write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(full.data()), full.size()))) { error = "cannot write " + path; return false; }
    file = std::make_unique<platform::AppendFile>();
    if (!file->open(path)) file.reset();
    has_whole = true;
    return true;
}

bool TerrainUnsaved::write_record(Set& set, std::string& error) const {
    if (set.record == nullptr) set.record = std::make_shared<Record>(platform::join(set.folder, kRecord));
    std::unique_lock<std::mutex> commit_lock;
    if (&set == &own_) commit_lock = std::unique_lock<std::mutex>(*commit_mutex_);
    Entries on_disk = set.entries;
    if (&set == &own_) {
        for (auto& [path, e] : on_disk) { e.latest = false; e.back.clear(); }
        for (auto it = pending_.rbegin(); it != pending_.rend(); ++it) {
            const Pending& w = *it->second;
            if (w.committed.load(std::memory_order_acquire)) continue;
            const bool kept_done = w.kept_done.load(std::memory_order_acquire);
            for (const PrevEntry& pe : w.prev_entries) {
                if (!set.entries.contains(pe.path)) continue;
                if (kept_done) {
                    if (const auto kv = w.kept.written.find(pe.path); kv != w.kept.written.end()) on_disk.insert_or_assign(pe.path, kv->second);
                } else if (pe.before.has_value()) {
                    Entry restored = *pe.before;
                    restored.latest = false;
                    restored.back.clear();
                    on_disk.insert_or_assign(pe.path, std::move(restored));
                } else {
                    on_disk.erase(pe.path);
                }
            }
        }
    }
    for (auto it = on_disk.begin(); it != on_disk.end();) {
        const Entry& e = it->second;
        if (!e.copy_written && e.original.present && !e.copy.empty() && !platform::exists(e.copy)) it = on_disk.erase(it);
        else ++it;
    }
    std::string text = core::json::write_line(line_of(set.wall_ns, set.edits, set.copies, on_disk, true));
    if (!text.ends_with('\n')) text += '\n';
    return set.record->rewrite(text, set.edits, set.copies, error);
}

bool TerrainUnsaved::Kept::put(std::string& error) {
    for (const auto& [file, bytes] : copies) {
        if (bytes == nullptr || !platform::write_file(file, *bytes)) { error = "cannot keep a copy in " + file; return false; }
    }
    if (!written.empty() && !record->append_entries(wall_ns, edits, copy_count, written, error)) return false;
    for (const std::string& file : spent) (void)platform::remove_file(file);
    copies.clear();
    copies.shrink_to_fit();
    return true;
}

bool TerrainUnsaved::read_record(Set& set) const {
    std::string text;
    if (!platform::read_text(platform::join(set.folder, kRecord), text)) return false;
    bool first = true;
    for (std::size_t at = 0; at < text.size(); first = false) {
        const std::size_t end = text.find('\n', at);
        if (end == std::string::npos) break;  // cut off in the write, so its terrain files were not touched
        Value v;
        core::json::ParseError pe;
        if (!core::json::parse(std::string_view(text).substr(at, end - at), v, pe) || v.type() != Type::Object) return false;
        at = end + 1;
        const Value *version = v.find("version"), *whole = v.find("whole"), *time = v.find("time"), *edits = v.find("edits"), *copies = v.find("copies"), *files = v.find("files");
        const auto number = [](const Value* n, std::int64_t most) { return n != nullptr && n->type() == Type::Int && n->as_int() >= 0 && n->as_int() <= most; };
        if (!number(version, 1) || version->as_int() != 1 || whole == nullptr || whole->type() != Type::Bool || (first && !whole->as_bool()) || !number(time, INT64_MAX) || !number(edits, INT64_MAX) || !number(copies, 0x7fffffff) ||
            files == nullptr || files->type() != Type::Array) return false;
        set.wall_ns = time->as_int();
        set.edits = static_cast<std::uint64_t>(edits->as_int());
        set.copies = static_cast<std::uint32_t>(copies->as_int());
        if (whole->as_bool()) set.entries.clear();
        for (auto& [path, e] : set.entries) { e.latest = false; e.back.clear(); }
        for (const Value& f : files->as_array()) {
            Entry e;
            const Value *path = f.find("path"), *worlds = f.find("worlds"), *copy = f.find("copy"), *out = f.find("outside"), *back = f.find("back"), *latest = f.find("latest");
            if (path == nullptr || path->type() != Type::String || worlds == nullptr || worlds->type() != Type::Array || copy == nullptr || copy->type() != Type::String || out == nullptr || out->type() != Type::Bool ||
                back == nullptr || back->type() != Type::String || latest == nullptr || latest->type() != Type::Bool ||
                !state_from(f.find("original"), e.original) || !state_from(f.find("last"), e.last) || !state_from(f.find("next"), e.next)) return false;
            for (const Value& w : worlds->as_array()) { if (w.type() != Type::String) return false; e.worlds.push_back(w.as_string()); }
            e.path = path->as_string();
            const std::string& c = copy->as_string(), &b = back->as_string();
            e.outside = out->as_bool();
            e.latest = latest->as_bool();
            e.copy_written = true;
            std::string full, refused;
            if (e.original.present != !c.empty() || (!c.empty() && !copy_name(c)) || (!b.empty() && !copy_name(b)) || !full_path(e.path, full, refused)) return false;
            if (!c.empty()) e.copy = platform::join(set.folder, c);
            if (!b.empty()) e.back = platform::join(set.folder, b);
            std::string key = e.path;
            set.entries.insert_or_assign(std::move(key), std::move(e));
        }
    }
    return !first;
}

void TerrainUnsaved::prune_pending() {
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (writes_.contains(it->first)) { ++it; continue; }
        for (const PrevEntry& pe : it->second->prev_entries) {
            if (const auto e = own_.entries.find(pe.path); e != own_.entries.end()) e->second.copy_written = true;
        }
        it = pending_.erase(it);
    }
}

bool TerrainUnsaved::note(Write& w, std::string& error) {
    if (!begin(error)) return false;
    const terrain::FileWrites& writes = w.pending->files;
    Kept& out = w.pending->kept;
    std::uint32_t copies = own_.copies;
    const auto keep = [&](const std::shared_ptr<const std::vector<std::uint8_t>>& bytes, std::string& file) {
        file = platform::join(own_.folder, std::to_string(copies++) + ".bin");
        out.copies.emplace_back(file, bytes);
        w.pending->new_copies.push_back(file);
    };
    Entries written;
    for (std::size_t i = 0; i < writes.files().size(); ++i) {
        const terrain::FileWrites::File& f = writes.files()[i];
        std::string path;
        if (!project_.resolved_root()->relative_of(f.path, path, error)) return false;
        const State now = w.states[i].first;
        const auto held = own_.entries.find(path);
        w.pending->prev_entries.push_back(PrevEntry{path, held == own_.entries.end() ? std::nullopt : std::optional<Entry>(held->second)});
        const bool copy_missing = held != own_.entries.end() && held->second.original.present && !held->second.copy_written && !writes_.holds(path) && !platform::exists(held->second.copy);
        // a file whose strokes are all undone is as saved: what another program made of it since is the saved state now
        const bool anew = held == own_.entries.end() || copy_missing || (held->second.last == held->second.original && now != held->second.original);
        Entry e = anew ? Entry{} : held->second;
        if (anew) {
            e.path = path;
            e.original = now;
            e.copy_written = !now.present;
            if (now.present) keep(f.before, e.copy);
        } else if (now != e.last && now != e.next) {
            e.outside = true;
        }
        unite(e.worlds, {w.pending->world});
        e.last = now;
        e.next = w.states[i].second;
        e.latest = true;
        if (!anew && !held->second.back.empty()) out.spent.push_back(held->second.back);
        e.back.clear();
        if (writes.files().size() > 1 && now.present && now != e.original) keep(f.before, e.back);
        written.insert_or_assign(path, std::move(e));
    }
    if (own_.record == nullptr) own_.record = std::make_shared<Record>(platform::join(own_.folder, kRecord));
    for (const auto& [path, e] : written) {
        if (const auto held = own_.entries.find(path); held != own_.entries.end() && held->second.copy != e.copy && !held->second.copy.empty()) out.spent.push_back(held->second.copy);
        own_.entries.insert_or_assign(path, e);
    }
    own_.wall_ns = platform::wall_ns();
    own_.copies = copies;
    ++own_.edits;
    out.record = own_.record;
    out.wall_ns = own_.wall_ns;
    out.edits = own_.edits;
    out.copy_count = own_.copies;
    out.written = std::move(written);
    return true;
}

bool TerrainUnsaved::plan_write(std::string_view world, const terrain::StrokeEdit& edit, bool after, bool wait, Write& out, std::string& error) const {
    const std::shared_ptr<const platform::ResolvedRoot> root = project_.resolved_root();
    const auto add = [&](std::string_view folder, std::string_view file) {
        std::string full, rel;
        if (!platform::checked_child(root.get(), folder, file, full, error) || !root->relative_of(full, rel, error)) return false;
        unique_push(out.paths, rel);
        unique_push(out.chunks, chunk_key_of(rel));
        return true;
    };
    for (const terrain::TileDiff& diff : edit.tiles) {
        const std::string_view file = diff.layer == terrain::EditLayer::Sculpt ? terrain::kSculptFile : diff.layer == terrain::EditLayer::Paint ? scene::kPaintFile : diff.layer == terrain::EditLayer::Blend ? scene::kBlendFile : scene::kHolesFile;
        if (!add(diff.directory, file)) return false;
    }
    for (const terrain::FileDiff& diff : edit.files) if (!add(platform::parent_path(diff.path), platform::file_name(diff.path))) return false;
    if (std::string why; writes_.failed_for(out.chunks, out.paths, why)) {
        error = "a previous terrain write on this chunk failed (" + why + "): undo it, retry, or save copies first";
        return false;
    }
    if (wait && !writes_.settle_chunks(out.chunks, out.paths, error, true)) return false;
    out.pending->world = std::string(world);
    if (!out.pending->files.prepare(edit, after, error, root.get())) return false;
    const auto state = [](bool present, const std::shared_ptr<const std::vector<std::uint8_t>>& bytes) { return present && bytes != nullptr ? state_of_bytes(*bytes) : State{}; };
    for (const terrain::FileWrites::File& f : out.pending->files.files()) out.states.emplace_back(state(f.had_file, f.before), state(f.has_file, f.after));
    return true;
}

bool TerrainUnsaved::prepare(std::string_view world, const terrain::StrokeEdit& edit, bool after, Write& out, std::string& error) const { return plan_write(world, edit, after, true, out, error); }

bool TerrainUnsaved::begin_write(Write& w, std::string& error) {
    prune_pending();
    if (w.pending->files.files().empty()) return true;
    w.edits_before = own_.edits;
    w.copies_before = own_.copies;
    w.had_record = own_.record != nullptr;
    if (!note(w, error)) return false;
    w.run = [w = w.pending, root = project_.resolved_root(), commit_mutex = commit_mutex_, paths = w.paths, ask_kept = before_kept, ask_files = before_files, ask_paths = before_files_paths](std::string& why, bool& out_outside, std::vector<std::string>& changed_rel) {
        out_outside = false;
        changed_rel.clear();
        if (!w->kept_done.load(std::memory_order_acquire) && ask_kept && !ask_kept(why)) return false;
        const std::lock_guard commit_lock(*commit_mutex);
        if (!w->kept_done.load(std::memory_order_acquire)) {
            if (!w->kept.put(why)) return false;
            w->kept_done.store(true, std::memory_order_release);
        } else if (!w->kept.written.empty() && !w->kept.record->append_entries(w->kept.wall_ns, w->kept.edits, w->kept.copy_count, w->kept.written, why)) {
            return false;
        }
        if ((ask_files && !ask_files(why)) || (ask_paths && !ask_paths(paths, why))) return false;
        std::vector<std::string> changed_full;
        if (!w->files.commit(why, false, &changed_full)) {
            if (!changed_full.empty()) {
                out_outside = true;
                for (const std::string& full : changed_full) {
                    std::string rel, ignored;
                    changed_rel.push_back(root != nullptr && root->relative_of(full, rel, ignored) ? rel : full);
                }
            }
            return false;
        }
        w->committed.store(true, std::memory_order_release);
        w->files.hide();
        return true;
    };
    return true;
}

bool TerrainUnsaved::put(Write& w, std::string& error) {
    bool outside = false;
    std::vector<std::string> changed;
    return !w.run || w.run(error, outside, changed);
}

void TerrainUnsaved::end_write(Write& w, bool ok) {
    if (!w.run) return;
    if (ok) {
        for (const PrevEntry& pe : w.pending->prev_entries) {
            if (const auto it = own_.entries.find(pe.path); it != own_.entries.end()) {
                it->second.last = it->second.next;
                it->second.copy_written = true;
            }
        }
        return;
    }
    if (w.pending->kept_done.load(std::memory_order_acquire)) return;
    for (const PrevEntry& pe : w.pending->prev_entries) {
        if (pe.before.has_value()) own_.entries.insert_or_assign(pe.path, *pe.before);
        else own_.entries.erase(pe.path);
    }
    own_.edits = w.edits_before;
    own_.copies = w.copies_before;
    if (!w.had_record) own_.record.reset();
}

bool TerrainUnsaved::write(std::string_view world, const terrain::StrokeEdit& edit, bool after, std::string& error, bool late, std::uint64_t* out_step) {
    if (out_step != nullptr) *out_step = 0;
    prune_pending();
    Write w;
    if (!plan_write(world, edit, after, !late, w, error) || !begin_write(w, error)) return false;
    if (w.pending->files.files().empty()) return true;
    if (late) {
        WritesBehind::Step step;
        step.world = std::string(world);
        step.bytes = w.pending->files.approx_bytes();
        for (const terrain::FileWrites::File& f : w.pending->files.files()) {
            std::string rel;
            if (project_.resolved_root()->relative_of(f.path, rel, error)) {
                unique_push(step.paths, rel);
                unique_push(step.chunks, chunk_key_of(rel));
            }
        }
        step.run = w.run;
        step.on_cancel = [pending = w.pending] { pending->files.hide(); };
        w.pending->files.show();
        const std::uint64_t id = writes_.add(std::move(step));
        w.pending->id = id;
        pending_[id] = w.pending;
        for (const PrevEntry& pe : w.pending->prev_entries) {
            if (const auto it = own_.entries.find(pe.path); it != own_.entries.end()) it->second.last = it->second.next;
        }
        if (out_step != nullptr) *out_step = id;
        return true;
    }
    const bool ok = put(w, error);
    end_write(w, ok);
    return ok;
}

TerrainUnsaved::UndoPending TerrainUnsaved::undo_pending(std::uint64_t step_id, std::string& error) {
    if (step_id == 0) return UndoPending::AlreadyOnDisk;
    std::function<void()> cancel_cb;
    const WritesBehind::CancelResult res = writes_.cancel_step(step_id, cancel_cb);
    if (res == WritesBehind::CancelResult::NotFound) { prune_pending(); return UndoPending::AlreadyOnDisk; }
    if (res == WritesBehind::CancelResult::Conflict) { error = "a newer terrain stroke on the same chunk is still pending"; return UndoPending::Error; }
    if (cancel_cb) cancel_cb();
    const auto it = pending_.find(step_id);
    if (it != pending_.end()) {
        const std::shared_ptr<Pending> w = std::move(it->second);
        pending_.erase(it);
        for (const PrevEntry& pe : w->prev_entries) {
            if (pe.before.has_value()) {
                Entry restored = *pe.before;
                if (restored.original.present && !restored.copy.empty() && platform::exists(restored.copy)) restored.copy_written = true;
                own_.entries.insert_or_assign(pe.path, std::move(restored));
            } else {
                own_.entries.erase(pe.path);
            }
        }
        const auto used = [&](const std::string& copy) {
            return std::any_of(own_.entries.begin(), own_.entries.end(), [&](const auto& kv) { return kv.second.copy == copy || kv.second.back == copy; });
        };
        for (const std::string& cp : w->new_copies) if (!cp.empty() && !used(cp)) (void)platform::remove_file(cp);
        if (w->kept_done.load(std::memory_order_acquire)) {
            if (own_.entries.empty() && writes_.idle()) {
                (void)drop(own_);
            } else {
                std::string ignored;
                (void)write_record(own_, ignored);
            }
        } else if (own_.entries.empty() && writes_.idle() && (own_.record == nullptr || !platform::exists(own_.record->path))) {
            (void)drop(own_);
        }
    }
    prune_pending();
    return UndoPending::Cancelled;
}

bool TerrainUnsaved::failed_chunk(std::string_view chunk_dir_full, std::string& reason) const {
    std::string rel, ignored;
    if (!project_.resolved_root()->relative_of(chunk_dir_full, rel, ignored)) return false;
    return writes_.failed_chunk(rel, reason);
}

std::vector<std::string> TerrainUnsaved::pending_outside(std::string_view scope) const {
    std::vector<std::string> out;
    for (const WritesBehind::Failure& f : writes_.failures(scope)) {
        if (!f.outside) continue;
        for (const std::string& p : f.changed_paths) unique_push(out, p);
    }
    return out;
}

bool TerrainUnsaved::retry(std::string_view scope, const FileTransactionHost& host, bool overwrite_outside, std::string& error) {
    prune_pending();
    const std::vector<WritesBehind::Failure> fails = writes_.failures(scope);
    std::vector<std::string> outside_files;
    std::vector<std::uint64_t> outside_ids;
    for (const WritesBehind::Failure& f : fails) {
        if (!f.outside) continue;
        outside_ids.push_back(f.id);
        for (const std::string& p : f.changed_paths) unique_push(outside_files, p);
    }
    if (!outside_files.empty() && !overwrite_outside) {
        error = "another program changed " + listed(outside_files) + " since the last stroke: overwrite=true keeps the foreign files and writes the strokes over them";
        return false;
    }
    if (!outside_ids.empty()) {
        std::vector<std::shared_ptr<Pending>> outside_steps;
        {
            const std::lock_guard commit_lock(*commit_mutex_);
            for (const std::uint64_t id : outside_ids) {
                const auto it = pending_.find(id);
                if (it == pending_.end()) continue;
                const std::shared_ptr<Pending>& w = it->second;
                if (!w->kept_done.load(std::memory_order_acquire)) {
                    if (!w->kept.put(error)) return false;
                    w->kept_done.store(true, std::memory_order_release);
                } else if (!w->kept.written.empty() && !w->kept.record->append_entries(w->kept.wall_ns, w->kept.edits, w->kept.copy_count, w->kept.written, error)) {
                    return false;
                }
                outside_steps.push_back(w);
            }
            struct Target { std::string full; bool has_file = false; std::shared_ptr<const std::vector<std::uint8_t>> after; };
            std::map<std::string, Target> targets;
            for (const std::shared_ptr<Pending>& w : outside_steps) {
                for (const terrain::FileWrites::File& f : w->files.files()) {
                    std::string rel;
                    if (!project_.resolved_root()->relative_of(f.path, rel, error)) return false;
                    targets[rel] = Target{f.path, f.has_file, f.after};
                }
            }
            FilePlan plan("Pending terrain strokes over foreign changes");
            for (const auto& [rel, t] : targets) {
                std::optional<core::ContentHash> current_hash;
                if (platform::exists(t.full)) {
                    std::vector<std::uint8_t> disk;
                    if (!platform::read_file(t.full, disk)) { error = "cannot read " + t.full; return false; }
                    current_hash = core::content_hash(std::span<const std::uint8_t>(disk));
                }
                if (t.has_file) {
                    const std::string bytes = t.after != nullptr ? std::string(reinterpret_cast<const char*>(t.after->data()), t.after->size()) : std::string();
                    plan.write(rel, bytes, current_hash);
                } else if (current_hash.has_value()) {
                    plan.remove(rel);
                }
            }
            FileResult result;
            const std::shared_ptr<FileTransaction> done = FileTransaction::apply(host, plan, result);
            if (done == nullptr) { error = result.text(); return false; }
            kept_ = done->kept_id();
            for (const std::shared_ptr<Pending>& w : outside_steps) w->committed.store(true, std::memory_order_release);
        }
        for (const std::shared_ptr<Pending>& w : outside_steps) {
            std::function<void()> cancel_cb;
            if (writes_.finish_step(w->id, cancel_cb) && cancel_cb) cancel_cb();
            for (const PrevEntry& pe : w->prev_entries) {
                if (const auto e = own_.entries.find(pe.path); e != own_.entries.end()) {
                    e->second.outside = false;
                    e->second.copy_written = true;
                }
            }
            pending_.erase(w->id);
        }
    }
    const bool ok = writes_.settle(scope, error, true);
    prune_pending();
    return ok;
}

bool TerrainUnsaved::save_pending_copies(std::string_view scope, const FileTransactionHost& host, std::string_view folder,
                                         std::string& out_id, std::string& out_folder, std::vector<std::string>& out_files, std::string& error) {
    out_id.clear();
    out_folder.clear();
    out_files.clear();
    prune_pending();
    const std::vector<std::uint64_t> ids = writes_.pending_ids(scope);
    if (ids.empty()) { error = "no pending terrain writes to save as copies"; return false; }

    struct Latest { bool has_file = false; std::shared_ptr<const std::vector<std::uint8_t>> bytes; };
    std::map<std::string, Latest> latest;
    for (const std::uint64_t id : ids) {
        const auto it = pending_.find(id);
        if (it == pending_.end()) continue;
        for (const terrain::FileWrites::File& f : it->second->files.files()) {
            std::string rel;
            if (!project_.resolved_root()->relative_of(f.path, rel, error)) return false;
            latest[rel] = Latest{f.has_file, f.after};
        }
    }
    if (latest.empty()) { error = "no pending terrain writes to save as copies"; return false; }

    std::string target;
    std::unique_ptr<KeptStore> store;
    if (folder.empty()) {
        if (host.kept.empty()) { error = "no kept store folder"; return false; }
        store = std::make_unique<KeptStore>(host.kept);
        if (!store->make("files", "Pending terrain strokes", out_id, error)) return false;
        target = platform::join(store->path(out_id), "files");
    } else {
        target = std::string(folder);
    }
    if (!platform::create_directories(target)) { error = "cannot create " + target; return false; }

    std::uint64_t total_bytes = 0;
    Array written_arr, removed_arr, fail_arr;
    for (const auto& [rel, file] : latest) {
        if (!file.has_file) { removed_arr.emplace_back(rel); continue; }
        const std::string dest = platform::join(target, rel);
        const std::string parent(platform::parent_path(dest));
        if (!parent.empty() && !platform::create_directories(parent)) { error = "cannot create " + parent; return false; }
        if (file.bytes == nullptr || !platform::write_file(dest, *file.bytes)) { error = "cannot write " + dest; return false; }
        total_bytes += file.bytes->size();
        out_files.push_back(rel);
        written_arr.emplace_back(rel);
    }
    for (const WritesBehind::Failure& f : writes_.failures(scope)) {
        Array ps;
        for (const std::string& p : f.paths) ps.emplace_back(p);
        fail_arr.emplace_back(Object{{"world", Value(f.world)}, {"reason", Value(f.reason)}, {"outside", Value(f.outside)}, {"paths", Value(std::move(ps))}});
    }
    const std::string manifest = core::json::write(Value(Object{
        {"files", Value(std::move(written_arr))},
        {"removed", Value(std::move(removed_arr))},
        {"failures", Value(std::move(fail_arr))},
    }));
    const std::string manifest_path = platform::join(target, "manifest.json");
    if (!platform::write_text(manifest_path, manifest)) { error = "cannot write " + manifest_path; return false; }
    total_bytes += manifest.size();
    if (store != nullptr) store->describe(out_id, "Pending terrain strokes (" + std::to_string(out_files.size()) + " files)", total_bytes);
    out_folder = target;
    return true;
}

TerrainUnsaved::Entries TerrainUnsaved::covered(std::string_view scope) const {
    Entries out;
    for (const auto& [path, e] : own_.entries) if (covers(scope, e.worlds)) out.emplace(path, e);
    return out;
}

std::size_t TerrainUnsaved::count(std::string_view scope) const {
    return static_cast<std::size_t>(std::count_if(own_.entries.begin(), own_.entries.end(), [&](const auto& e) { return e.second.last != e.second.original && covers(scope, e.second.worlds); }));
}

std::string TerrainUnsaved::what(const Entries& entries) {
    std::map<std::string, std::set<std::string_view>> chunks;
    bool table = false, objects = false;
    for (const auto& [path, e] : entries) {
        if (e.next == e.original) continue;
        if (tile_file(path)) chunks[e.worlds.empty() ? std::string() : e.worlds.front()].insert(platform::parent_path(path));
        else (path.find("/objects/") != std::string::npos ? objects : table) = true;
    }
    std::vector<std::string> parts;
    for (const auto& [world, in] : chunks) parts.push_back("terrain of " + std::to_string(in.size()) + (in.size() == 1 ? " chunk" : " chunks") + (world.empty() ? "" : " in " + world));
    if (table) parts.emplace_back("the terrain layers");
    if (objects) parts.emplace_back("objects dropped to the terrain");
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
    return out;
}
std::string TerrainUnsaved::describe(std::string_view scope) const { return what(covered(scope)); }

bool TerrainUnsaved::outside(const Entry& e) const {
    if (writes_.failed_outside(e.path)) return true;
    State now;
    std::string ignored;
    if (!state_of(e.path, now, nullptr, ignored)) return true;
    if (writes_.holds(e.path)) {
        if (now == e.original) return false;
        if (e.outside) return true;
        if (now == e.last || now == e.next) return false;
        const auto state = [](bool present, const std::shared_ptr<const std::vector<std::uint8_t>>& bytes) {
            return present && bytes != nullptr ? state_of_bytes(*bytes) : State{};
        };
        for (const auto& [id, w] : pending_) {
            if (!writes_.contains(id)) continue;
            for (const terrain::FileWrites::File& f : w->files.files()) {
                std::string rel;
                if (project_.resolved_root()->relative_of(f.path, rel, ignored) && rel == e.path &&
                    (now == state(f.had_file, f.before) || now == state(f.has_file, f.after))) {
                    return false;
                }
            }
        }
        return true;
    }
    return now != e.original && (e.outside || (now != e.last && now != e.next));
}
std::vector<std::string> TerrainUnsaved::changed_outside(std::string_view scope) const {
    std::vector<std::string> out;
    for (const auto& [path, e] : own_.entries) if (covers(scope, e.worlds) && outside(e)) out.push_back(path);
    return out;
}

bool TerrainUnsaved::cross_scope_pending(std::string_view scope) const {
    if (scope.empty()) return false;
    for (const auto& [id, w] : pending_) {
        if (!writes_.contains(id)) continue;
        bool in = false, out = false;
        for (const PrevEntry& pe : w->prev_entries) {
            const auto e = own_.entries.find(pe.path);
            if (e == own_.entries.end()) continue;
            if (covers(scope, e->second.worlds)) in = true;
            if (std::any_of(e->second.worlds.begin(), e->second.worlds.end(), [&](const std::string& world) { return !of_world(scope, world); })) out = true;
        }
        if (in && out) return true;
    }
    return false;
}

bool TerrainUnsaved::drop(Set& set) {
    set.record.reset();
    const std::string record = set.folder.empty() ? std::string() : platform::join(set.folder, kRecord);
    if (!record.empty() && platform::exists(record) && !platform::remove_file(record)) return false;
    // without its record the rest is nothing to recover, so the lock may go before the folder
    if (set.lock != nullptr) set.lock->release();
    if (!set.folder.empty()) (void)platform::remove_directory(set.folder);
    set = Set{};
    return true;
}

bool TerrainUnsaved::remove_entries(const Entries& gone, std::string& error) {
    if (own_.lock == nullptr) return true;
    Entries rest;
    for (const auto& [path, e] : own_.entries) if (!gone.contains(path)) rest.emplace(path, e);
    if (rest.empty() && writes_.idle()) {
        if (drop(own_)) return true;
        error = "cannot remove " + platform::join(own_.folder, kRecord);
        return false;
    }
    if (rest.size() == own_.entries.size()) return true;
    Entries before = std::exchange(own_.entries, std::move(rest));
    if (!write_record(own_, error)) { own_.entries = std::move(before); return false; }
    for (const auto& [path, e] : gone) for (const std::string* file : {&e.copy, &e.back}) if (!file->empty()) (void)platform::remove_file(*file);
    return true;
}

bool TerrainUnsaved::save(std::string_view scope, std::string& error, const FileTransactionHost* host, bool overwrite_outside) {
    Entries saved = covered(scope);
    if (saved.empty() && writes_.idle(scope)) return true;
    // a layer table two worlds wrote is saved for both, so what belongs to it in the other world is saved as well
    for (std::size_t before = 0; before != saved.size();) {
        before = saved.size();
        std::vector<std::string> worlds;
        for (const auto& [path, e] : saved) unite(worlds, e.worlds);
        for (const auto& [path, e] : own_.entries) if (std::any_of(worlds.begin(), worlds.end(), [&](const std::string& w) { return covers(w, e.worlds); })) saved.emplace(path, e);
    }
    std::vector<std::string> settle_scopes;
    if (scope.empty()) {
        settle_scopes.emplace_back();
    } else {
        settle_scopes.emplace_back(scope);
        for (const auto& [path, e] : saved) for (const std::string& w : e.worlds) unique_push(settle_scopes, w);
    }
    for (const std::string& sc : settle_scopes) {
        const bool ok = (overwrite_outside && host != nullptr) ? retry(sc, *host, true, error) : writes_.settle(sc, error, true);
        if (!ok) return false;
    }
    prune_pending();
    // an earlier session's strokes below a saved one stay offered, and going back over the save asks
    for (Set& set : left_) {
        bool touched = false;
        for (auto& [path, e] : set.entries)
            if (const auto it = saved.find(path); it != saved.end() && it->second.last != it->second.original) { e.last = e.next = it->second.last; e.outside = touched = true; }
        if (touched && !write_record(set, error)) return false;
    }
    return remove_entries(saved, error);
}

bool TerrainUnsaved::plan(const Entries& entries, std::vector<Put>& out, std::string& error) const {
    out.clear();
    for (const auto& [path, e] : entries) {
        State now;
        std::vector<std::uint8_t> bytes;
        if (!state_of(path, now, &bytes, error)) return false;
        if (now == e.original) continue;
        Put put;
        put.path = path;
        if (now.present) { put.now = core::content_hash(std::span<const std::uint8_t>(bytes)); put.before = scene::file_hash(text_view(bytes)); }
        if (e.original.present) {
            put.copy = e.copy;
            if (!platform::read_file(e.copy, bytes) || state_of_bytes(bytes) != e.original) { error = "the kept copy of " + path + " is not readable: " + e.copy; return false; }
            put.after = scene::file_hash(text_view(bytes));
        }
        out.push_back(std::move(put));
    }
    return true;
}

bool TerrainUnsaved::allowed(const Entries& entries, std::string_view scope, bool overwrite_outside, std::string& error) const {
    if (cross_scope_pending(scope)) {
        error = "a pending terrain write touches both " + std::string(scope) + " and another world: save, or discard the changes of the whole project";
        return false;
    }
    std::vector<std::string> changed;
    for (const auto& [path, e] : entries) {
        if (e.last != e.original && std::any_of(e.worlds.begin(), e.worlds.end(), [&](const std::string& w) { return !of_world(scope, w); })) {
            error = path + " also holds unsaved edits of another world: save, or discard the changes of the whole project";
            return false;
        }
        if (!overwrite_outside && outside(e)) changed.push_back(path);
    }
    if (changed.empty()) return true;
    error = "another program changed " + listed(changed) + " since the last stroke";
    return false;
}

bool TerrainUnsaved::restore(const Entries& entries, const FileTransactionHost& host, const std::string& title, std::string& error) {
    std::vector<Put> puts;
    if (!plan(entries, puts, error)) return false;
    if (puts.empty()) return true;
    FilePlan files(title);
    for (const Put& put : puts) {
        if (put.copy.empty()) files.remove(put.path, put.now);
        else files.copy(put.copy, put.path, put.now);
    }
    FileResult result;
    const std::shared_ptr<FileTransaction> done = FileTransaction::apply(host, files, result);
    if (done == nullptr) { error = result.text(); return false; }
    kept_ = done->kept_id();
    for (const Put& put : puts) restored_.push_back({put.path, put.before, put.after});
    return true;
}

bool TerrainUnsaved::check_discard(std::string_view scope, bool overwrite_outside, std::string& error) const {
    const Entries entries = covered(scope);
    std::vector<Put> puts;
    return allowed(entries, scope, overwrite_outside, error) && plan(entries, puts, error);
}

bool TerrainUnsaved::discard(std::string_view scope, const FileTransactionHost& host, bool overwrite_outside, std::string& error) {
    writes_.wait_running(scope);
    prune_pending();
    const Entries entries = covered(scope);
    if (!allowed(entries, scope, overwrite_outside, error)) return false;
    std::vector<std::function<void()>> cancels;
    const std::vector<std::uint64_t> dropped = writes_.give_up_scope(scope, cancels);
    for (auto& fn : cancels) if (fn) fn();
    for (const std::uint64_t id : dropped) {
        if (const auto it = pending_.find(id); it != pending_.end()) {
            if (!it->second->kept_done.load(std::memory_order_acquire)) {
                for (const std::string& cp : it->second->new_copies) (void)platform::remove_file(cp);
            }
            pending_.erase(it);
        }
    }
    std::string ignored;
    for (const auto& [path, e] : entries) {
        State now;
        if (!state_of(path, now, nullptr, ignored)) continue;
        if (e.last != now) restored_.push_back({path, 0, 0});  // drawn from pending overlay, never on disk
    }
    return restore(entries, host, "Strokes not saved: " + what(entries), error) && remove_entries(entries, error);
}

std::vector<TerrainUnsaved::Left> TerrainUnsaved::recoverable() const {
    std::vector<Left> out;
    for (const Set& set : left_) out.push_back({set.wall_ns, set.edits, what(set.entries)});
    return out;
}

void TerrainUnsaved::lay_over(Entries& older, const Entries& newer) {
    for (auto& [path, e] : older) { e.latest = false; e.back.clear(); }
    for (const auto& [path, n] : newer) {
        const auto it = older.find(path);
        if (it == older.end()) { older.emplace(path, n); continue; }
        Entry& e = it->second;
        e.outside = e.outside || n.outside || (n.original != e.last && n.original != e.next);
        e.last = n.last;
        e.next = n.next;
        e.back = n.back;
        e.latest = n.latest;
        unite(e.worlds, n.worlds);
    }
}
TerrainUnsaved::Entries TerrainUnsaved::left_entries() const {
    Entries out;
    for (const Set& set : left_) lay_over(out, set.entries);
    return out;
}
std::vector<std::string> TerrainUnsaved::left_changed_outside() const {
    std::vector<std::string> out;
    for (const auto& [path, e] : left_entries()) if (!own_.entries.contains(path) && outside(e)) out.push_back(path);
    return out;
}

bool TerrainUnsaved::finish_cut_write(Set& set, const Entries& newer, std::string& error) const {
    std::map<std::string, State> now;
    bool written = false, missing = false;
    for (const auto& [path, e] : set.entries) {
        if (!e.latest) continue;
        // a later session found the file as the cut left it
        if (const auto over = newer.find(path); over != newer.end()) now[path] = over->second.original;
        else if (!state_of(path, now[path], nullptr, error)) return false;
        if (e.last == e.next) continue;
        written = written || now[path] == e.next;
        missing = missing || now[path] == e.last;
    }
    for (auto& [path, e] : set.entries) {
        if (!e.latest) continue;
        State& at = now[path];
        if (written && missing && at == e.next && e.last != e.next && !newer.contains(path)) {
            std::string file;
            std::vector<std::uint8_t> bytes;
            if (!full_path(path, file, error)) return false;
            if (e.last.present) {
                const std::string& copy = e.back.empty() ? e.copy : e.back;
                if (!platform::read_file(copy, bytes) || state_of_bytes(bytes) != e.last) { error = "the kept copy of " + path + " is not readable: " + copy; return false; }
            }
            if (!(e.last.present ? platform::write_file(file, bytes) : platform::remove_file(file))) { error = "cannot restore " + file; return false; }
            at = e.last;
        }
        if (at == e.last) e.next = e.last;
        else if (at == e.next) e.last = e.next;
    }
    return true;
}

bool TerrainUnsaved::recover(bool keep, const FileTransactionHost& host, bool overwrite_outside, std::string& error) {
    if (left_.empty()) return true;
    if (!settle({}, error)) return false;
    prune_pending();
    if (!keep) {
        const Entries entries = left_entries();
        std::vector<std::string> both;
        Entries settled;
        for (const auto& [path, e] : own_.entries) if (entries.contains(path)) { if (e.last != e.original) both.push_back(path); else settled.emplace(path, e); }
        if (!both.empty()) { error = "this session changed " + listed(both) + " too: save or discard its strokes first"; return false; }
        if (!allowed(entries, {}, overwrite_outside, error) || !restore(entries, host, "Strokes of an earlier session, dropped: " + what(entries), error) || !remove_entries(settled, error)) return false;
        for (Set& set : left_) if (!drop(set)) { error = "cannot remove " + platform::join(set.folder, kRecord); return false; }
        left_.clear();
        return true;
    }
    if (!begin(error)) return false;
    Entries entries;
    for (std::size_t i = 0; i < left_.size(); ++i) {
        Entries newer = own_.entries;
        for (std::size_t k = i + 1; k < left_.size(); ++k) lay_over(newer, left_[k].entries);
        if (!finish_cut_write(left_[i], newer, error)) return false;
        lay_over(entries, left_[i].entries);
    }
    lay_over(entries, own_.entries);
    std::uint32_t copies = own_.copies;
    for (auto& [path, e] : entries) {
        if (e.copy.empty() || e.copy.starts_with(own_.folder)) continue;
        const std::string to = platform::join(own_.folder, std::to_string(copies++) + ".bin");
        if (!platform::copy_file(e.copy, to)) { error = "cannot take over the copy of " + path; return false; }
        e.copy = to;
    }
    std::vector<std::string> spent;
    for (const auto& [path, e] : own_.entries) if (!e.copy.empty() && entries.at(path).copy != e.copy) spent.push_back(e.copy);
    const std::uint64_t edits = own_.edits;
    const std::uint32_t had = std::exchange(own_.copies, copies);
    Entries before = std::exchange(own_.entries, std::move(entries));
    for (const Set& set : left_) { own_.edits += set.edits; own_.wall_ns = std::max(own_.wall_ns, set.wall_ns); }
    if (!write_record(own_, error)) { own_.entries = std::move(before); own_.edits = edits; own_.copies = std::max(had, copies); return false; }
    for (const std::string& file : spent) (void)platform::remove_file(file);
    for (Set& set : left_) (void)drop(set);
    left_.clear();
    return true;
}

namespace {
constexpr std::uint8_t kAllTerrainLayers = kTerrainSculptEdit | kTerrainPaintEdit | kTerrainHoleEdit;

class TerrainWork final : public UnsavedWork {
public:
    TerrainWork(Session& s, std::shared_ptr<TerrainWork*> slot) : s_(s), slot_(std::move(slot)) { *slot_ = this; }
    ~TerrainWork() override { if (slot_ != nullptr && *slot_ == this) *slot_ = nullptr; }
    std::string_view kind() const noexcept override { return "terrain"; }
    std::size_t count(std::string_view scope) const override { const TerrainUnsaved* t = of(); return t != nullptr ? t->count(scope) : 0; }
    std::string describe(std::string_view scope) const override { const TerrainUnsaved* t = of(); return t != nullptr ? t->describe(scope) : std::string(); }
    bool save(std::string_view scope, std::string& error) override {
        TerrainUnsaved* t = of();
        if (t == nullptr) return true;
        const FileTransactionHost h = host();
        const bool ok = t->save(scope, error, &h, false);
        show(*t);
        return ok;
    }
    bool save_over_outside(std::string_view scope, std::string& error) override {
        TerrainUnsaved* t = of();
        if (t == nullptr) return true;
        const FileTransactionHost h = host();
        const bool ok = t->save(scope, error, &h, true);
        show(*t);
        return ok;
    }
    bool settle(std::string_view scope, std::string& error, bool retry_failed) override { TerrainUnsaved* t = of(); return t == nullptr || t->settle(scope, error, retry_failed); }
    std::vector<std::string> pending_outside(std::string_view scope) const override { const TerrainUnsaved* t = of(); return t != nullptr ? t->pending_outside(scope) : std::vector<std::string>(); }
    bool discard(std::string_view scope, bool overwrite_outside, std::string& error) override {
        TerrainUnsaved* t = of();
        if (t == nullptr) return true;
        const bool ok = t->discard(scope, host(), overwrite_outside, error);
        show(*t);
        return ok;
    }
    bool check_discard(std::string_view scope, bool overwrite_outside, std::string& error) const override { const TerrainUnsaved* t = of(); return t == nullptr || t->check_discard(scope, overwrite_outside, error); }
    std::vector<std::string> changed_outside(std::string_view scope) const override { const TerrainUnsaved* t = of(); return t != nullptr ? t->changed_outside(scope) : std::vector<std::string>(); }
    std::vector<Recoverable> recoverable() const override {
        std::vector<Recoverable> out;
        if (const TerrainUnsaved* t = of(); t != nullptr) for (const TerrainUnsaved::Left& l : t->recoverable()) out.push_back({l.wall_ns, l.edits, l.what});
        return out;
    }
    std::vector<std::string> left_changed_outside() const override { const TerrainUnsaved* t = of(); return t != nullptr ? t->left_changed_outside() : std::vector<std::string>(); }
    bool recover(bool keep, bool overwrite_outside, std::string& error) override {
        TerrainUnsaved* t = of();
        if (t == nullptr) return true;
        const bool ok = t->recover(keep, host(), overwrite_outside, error);
        show(*t);
        return ok;
    }
    void files_turned() override {
        for (const auto& d : s_.documents()) {
            if (d->doc->kind() != scene::DocumentKind::World || !d->doc->terrain().set) continue;
            const scene::WorldGrid& g = d->doc->grid();
            std::vector<TerrainTileEdit> tiles;
            for (std::uint32_t i = 0; i < g.count_x * g.count_z; ++i) tiles.push_back({i, 0, 0, d->doc->terrain().samples, d->doc->terrain().samples, kAllTerrainLayers});
            s_.note_terrain_edit(tiles, true);
        }
    }
    TerrainUnsaved* of() const {
        if (s_.project() == nullptr) { held_.reset(); return nullptr; }
        if (held_ == nullptr || revision_ != s_.project_revision()) { held_.reset(); held_ = std::make_unique<TerrainUnsaved>(*s_.project()); revision_ = s_.project_revision(); }
        return held_.get();
    }

private:
    FileTransactionHost host() const { FileTransactionHost h = s_.file_host(); h.refusal = nullptr; return h; }
    void show(TerrainUnsaved& t) {
        if (const std::string id = t.take_kept(); !id.empty()) s_.log(core::Severity::Info, "editor", "the replaced terrain files are kept as " + id + ": project.recover from=" + id + " puts them back");
        const std::vector<TerrainUnsaved::Restored> files = t.take_restored();
        if (files.empty()) return;
        for (const auto& d : s_.documents()) {
            if (d->doc->kind() != scene::DocumentKind::World || !d->doc->terrain().set) continue;
            std::string directory, relative, why;
            if (!s_.project()->scene_path(d->name, "", directory, why) || !s_.project()->resolved_root()->relative_of(directory, relative, why)) continue;
            const scene::WorldGrid& g = d->doc->grid();
            std::vector<TerrainTileEdit> tiles;
            for (const TerrainUnsaved::Restored& restored : files) {
                const std::string& f = restored.path;
                if (f == relative + "/" + d->doc->file_name()) {
                    s_.note_own_write(d->name, d->doc->file_name(), restored.before, restored.after);
                    scene::Document disk;
                    std::vector<scene::Issue> issues;
                    if (s_.project()->load_document(d->name, disk, issues, why) && disk.terrain().set) { d->doc->set_terrain(disk.terrain()); ++d->revision; if (d->dirty) s_.mark_unsaved(*d); }
                    continue;
                }
                std::uint32_t x = 0, z = 0;
                if (f.starts_with(relative + "/chunks/") && g.parse_key(platform::file_name(platform::parent_path(f)), x, z))
                    tiles.push_back({z * g.count_x + x, 0, 0, d->doc->terrain().samples, d->doc->terrain().samples, kAllTerrainLayers});
            }
            s_.note_terrain_edit(tiles, true);
        }
    }
    Session& s_;
    std::shared_ptr<TerrainWork*> slot_;
    mutable std::unique_ptr<TerrainUnsaved> held_;
    mutable std::uint64_t revision_ = 0;
};
struct TerrainWorkRef final : CommandState {
    std::shared_ptr<TerrainWork*> slot;
};
}  // namespace

void add_terrain_unsaved(Session& session) {
    auto slot = std::make_shared<TerrainWork*>(nullptr);
    auto work = std::make_unique<TerrainWork>(session, slot);
    auto ref = std::make_unique<TerrainWorkRef>();
    ref->slot = std::move(slot);
    session.command_state("terrain-unsaved") = std::move(ref);
    session.add_unsaved_work(std::move(work));
}
TerrainUnsaved* terrain_unsaved(Session& session) {
    if (session.project() == nullptr) return nullptr;
    const auto& state = session.command_state("terrain-unsaved");
    if (state == nullptr) return nullptr;
    const auto& ref = static_cast<const TerrainWorkRef&>(*state);
    return ref.slot != nullptr && *ref.slot != nullptr ? (*ref.slot)->of() : nullptr;
}

}  // namespace jage::editor
