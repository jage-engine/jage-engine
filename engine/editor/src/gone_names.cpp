#include "jage/editor/session.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include "document_steps.hpp"
#include "names_elsewhere.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/references.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/paths.hpp"

// Names of objects that are gone (manual 14, "Deleting an object others name"): a delete empties what names its objects, scene.empty_dead_names the rest.
namespace jage::editor {
namespace {
bool destroys(const scene::Command& c) { return c.type == scene::CommandType::DestroyEntity || std::ranges::any_of(c.batch, &destroys); }

// Everything below what the command destroys or moves, as the document is before it.
void collect_taken(const scene::Document& doc, const scene::Command& c, std::map<scene::LocalId, TakenObject>& out) {
    if (c.type == scene::CommandType::DestroyEntity || c.type == scene::CommandType::Reparent)
        for (const scene::LocalId id : doc.subtree(c.target)) { const scene::Entity* e = doc.find(id); out.emplace(id, TakenObject{e->stable, e->name, {}}); }
    for (const scene::Command& b : c.batch) collect_taken(doc, b, out);
}

// The stable ids that went with `taken`. An id is not gone while another object has it, in one of `docs` or where `held` finds it, nor is what its instance holds.
std::set<std::uint64_t> gone_of(const std::map<scene::LocalId, TakenObject>& taken, const std::vector<const scene::Document*>& docs, const std::function<bool(std::uint64_t)>& held) {
    std::set<std::uint64_t> left, out;
    for (const auto& [id, t] : taken) if (t.stable != 0) left.insert(t.stable);
    for (const scene::Document* doc : docs) for (const scene::LocalId id : doc->all()) left.erase(doc->find(id)->stable);
    std::erase_if(left, held);
    for (const auto& [id, t] : taken) if (left.contains(t.stable)) { out.insert(t.stable); out.insert(t.inner.begin(), t.inner.end()); }
    return out;
}
bool in_world(const std::string& document, const std::string& world) { return !world.empty() && (document == world || (document.starts_with(world) && document[world.size()] == '/')); }

std::string listed(const std::vector<std::string>& fields) {
    constexpr std::size_t kShown = 3;
    std::string out;
    for (std::size_t i = 0; i < std::min(fields.size(), kShown); ++i) out += (i == 0 ? "" : ", ") + fields[i];
    return fields.size() > kShown ? out + " and " + std::to_string(fields.size() - kShown) + " more" : out;
}
}  // namespace

std::map<scene::LocalId, TakenObject> Session::taken_by(const scene::Document& doc, const scene::Command& command, const scene::PrefabLoader& load) {
    std::map<scene::LocalId, TakenObject> out;
    if (destroys(command)) collect_taken(doc, command, out);
    for (auto& [id, t] : out) {
        if (t.stable == 0 || doc.find(id)->prefab == nullptr) continue;
        scene::Document expanded;
        std::vector<scene::Issue> issues;
        (void)scene::expand_entity(doc, id, load, expanded, issues);
        for (const scene::LocalId e : expanded.all()) if (const std::uint64_t stable = expanded.find(e)->stable; stable != 0 && stable != t.stable) t.inner.push_back(stable);
    }
    return out;
}

std::set<std::uint64_t> Session::empty_names_of(OpenDocument& d, std::map<scene::LocalId, TakenObject>& taken) {
    std::erase_if(taken, [&](const auto& t) { return d.doc->find(t.first) != nullptr; });
    if (taken.empty()) return {};
    JAGE_PROFILE_ZONE("editor.empty-names", "editor");
    const std::string world = world_of(d.name);
    std::vector<const scene::Document*> docs;
    for (const auto& o : documents_) if (o.get() == &d || in_world(o->name, world)) docs.push_back(o->doc.get());
    // closed documents as the world's open read them
    const streaming::WorldNames* const known = in_edited_world(d.name) ? &world_editing_->names : nullptr;
    std::set<std::uint64_t> gone = gone_of(taken, docs, [&](std::uint64_t id) {
        return known != nullptr && std::ranges::any_of(streaming::WorldNames::of(known->objects, id), [&](const streaming::WorldNames::At& at) { return document(known->documents[at.document]) == nullptr; });
    });
    if (renamed_) std::erase_if(gone, [&](std::uint64_t id) { return renamed_->contains(id); });
    std::vector<scene::Command> commands;
    const std::vector<scene::NamedField> fields = scene::empty_names(*d.doc, [&](const scene::Entity*, std::string_view target) {
        std::uint64_t stable = 0;
        return scene::parse_stable_ref(target, stable) ? gone.contains(stable) : taken.contains(scene::LocalId::parse(target));
    }, commands);
    if (!commands.empty() && d.undo->apply(scene::cmd_batch(std::move(commands))).ok) d.undo->join(2);
    for (const scene::NamedField& f : fields) emptied_.push_back(EmptiedName{d.name, f});
    return gone;
}

std::string UnreachedNames::hint() const {
    return world.empty() ? std::string() : "The chunks of " + world + " that are not open were not looked at, so a field there may still name what was deleted: Tools > Empty Names of Deleted Objects (scene.empty_dead_names) finds and empties it.";
}

std::set<std::string> Session::closed_documents_naming(const std::set<std::uint64_t>& ids) const {
    std::set<std::string> out;
    if (world_editing_ == nullptr) return out;
    const streaming::WorldNames& known = world_editing_->names;
    for (const std::uint64_t id : ids) for (const streaming::WorldNames::At& at : streaming::WorldNames::of(known.named, id)) if (document(known.documents[at.document]) == nullptr) out.insert(known.documents[at.document]);
    return out;
}

void put_unreached(core::json::Value& value, const UnreachedNames& left) {
    const auto put = [&](const char* key, const std::vector<std::string>& documents) {
        core::json::Array names;
        for (const std::string& name : documents) names.emplace_back(name);
        if (!names.empty()) value.set(key, core::json::Value(std::move(names)));
    };
    put("not_reached", left.closed);
    put("not_whole", left.partly);
    if (!left.world.empty()) value.set("not_searched", core::json::Value(left.world));
}

std::vector<std::string> Session::closed_in_step(bool redo) const {
    const OpenDocument* const d = active();
    if (d == nullptr || playing()) return {};
    scene::StepTouch touch;
    if (in_edited_world(d->name)) {
        const auto& steps = redo ? world_editing_->redo : world_editing_->undo;
        std::map<std::string_view, std::size_t> parts;
        if (!steps.empty()) for (const std::string& name : steps.back()) if (const OpenDocument* const part = document(name); part != nullptr) part->undo->step_touch(redo, parts[name]++, touch);
    } else d->undo->step_touch(redo, 0, touch);
    std::erase_if(touch.documents, [&](const std::string& name) { return document(name) != nullptr; });
    return std::move(touch.documents);
}

UnreachedNames Session::open_documents_naming(const std::string& edited, std::set<std::uint64_t>& ids) {
    UnreachedNames left;
    const std::string world = world_of(edited);
    if (project_ == nullptr || world.empty() || ids.empty()) return left;
    // without the stream only every file of every chunk would say who names them: not on this thread
    if (!in_edited_world(edited)) { left.world = world; return left; }
    const streaming::WorldNames& known = world_editing_->names;
    const auto closed = [&](const streaming::WorldNames::At& at) { return document(known.documents[at.document]) == nullptr; };
    std::erase_if(ids, [&](std::uint64_t id) { return std::ranges::any_of(streaming::WorldNames::of(known.objects, id), closed); });
    if (!ids.empty()) left.partly = known.partly;
    for (const std::string& name : closed_documents_naming(ids)) {
        std::string error;
        if (load_scene(name, false, error) != nullptr) continue;
        if (left.closed.empty()) left.why = std::move(error);
        left.closed.push_back(name);
    }
    return left;
}

void Session::empty_names_elsewhere(const std::string& edited, std::set<std::uint64_t>& gone) {
    OpenDocument* const from = document(edited);
    const std::string world = world_of(edited);
    if (from == nullptr || project_ == nullptr || gone.empty() || world.empty()) return;
    const bool streamed = in_edited_world(edited);
    // the closed documents that name one of them are opened: their fields are part of this step
    unreached_ = open_documents_naming(edited, gone);
    if (gone.empty()) return;
    std::vector<DocumentsStep::Part> parts;
    for (const auto& d : documents_) {
        if (d->name == edited || !in_world(d->name, world)) continue;
        std::vector<scene::Command> commands;
        const std::vector<scene::NamedField> fields = scene::empty_names(*d->doc, [&](const scene::Entity*, std::string_view target) {
            std::uint64_t stable = 0;
            return scene::parse_stable_ref(target, stable) && gone.contains(stable);
        }, commands);
        if (commands.empty()) continue;
        const scene::Command all = scene::cmd_batch(std::move(commands));
        if (streamed) {
            if (!apply_joined(*d, all).ok) continue;
        } else {
            const scene::Result r = scene::apply(*d->doc, all);
            if (!r.ok) continue;
            mark_unsaved(*d);
            ++d->revision;
            parts.push_back({d->name, all, r.inverse});
        }
        for (const scene::NamedField& f : fields) emptied_.push_back(EmptiedName{d->name, f});
    }
    if (!parts.empty() && from->undo->apply(scene::cmd_batch({}), false, std::make_shared<DocumentsStep>(*this, std::move(parts))).ok) from->undo->join(2);
}

void Session::say_emptied(const std::map<scene::LocalId, TakenObject>& taken) {
    if (!unreached_.world.empty() && !renamed_) log(core::Severity::Warning, "editor", unreached_.hint());
    if (const std::vector<std::string>& at = unreached_.closed; !at.empty()) log(core::Severity::Warning, "editor", std::to_string(at.size()) + (at.size() == 1 ? " chunk names" : " chunks name") + " what was deleted and did not open, so " + (at.size() == 1 ? "its" : "their") + " fields keep the name: " + listed(at) + " (" + unreached_.why + ")");
    if (const std::vector<std::string>& at = unreached_.partly; !at.empty()) log(core::Severity::Warning, "editor", std::to_string(at.size()) + (at.size() == 1 ? " document was" : " documents were") + " not read whole, so a name of what was deleted may stay there: " + listed(at));
    if (emptied_.empty()) return;
    std::set<std::string> objects;
    std::vector<std::string> fields;
    for (const EmptiedName& n : emptied_) {
        std::uint64_t stable = 0;
        const bool by_stable = scene::parse_stable_ref(n.field.target, stable);
        const auto it = by_stable ? std::ranges::find_if(taken, [&](const auto& t) { return t.second.stable == stable || std::ranges::find(t.second.inner, stable) != t.second.inner.end(); }) : taken.find(scene::LocalId::parse(n.field.target));
        if (it != taken.end()) objects.insert(it->second.name);
        fields.push_back((n.document == active_ ? std::string() : n.document + ": ") + n.field.text());
    }
    const std::string what = objects.size() == 1 ? *objects.begin() : "a deleted object";
    log(core::Severity::Info, "editor", std::to_string(fields.size()) + (fields.size() == 1 ? " field named " : " fields named ") + what + (fields.size() == 1 ? " and is empty now: " : " and are empty now: ") + listed(fields) + ". Undo brings all of it back.");
}

std::string Session::world_of(const std::string& name) const {
    if (world_editing_ != nullptr && in_edited_world(name)) return world_editing_->world;
    for (const auto& d : documents_) {
        if (d->name != name) continue;
        if (d->doc->kind() == scene::DocumentKind::World) return name;
        if (d->doc->kind() == scene::DocumentKind::Chunk) return name.substr(0, name.rfind('/'));
    }
    return {};
}

scene::Result Session::empty_dead_names(const DeadNames& dead) {
    scene::Result r;
    for (const std::vector<DeadNames::In>* const part : {&dead.documents, &dead.outside})
        for (const DeadNames::In& in : *part) if (document(in.document) == nullptr && load_scene(in.document, false, r.reason) == nullptr) return r;
    if (!deferred_rehomes_.empty()) flush_world_rehome(false);
    if (active() == nullptr) { r.reason = "no active scene"; return r; }
    // every field is found again before one changes
    struct Change { OpenDocument* document; scene::Command command; };
    std::vector<Change> changes;
    std::size_t expected = 0;
    for (const DeadNames::In& in : dead.documents) {
        std::set<std::pair<scene::LocalId, std::string>> gone;
        for (const scene::NamedField& f : in.fields) gone.emplace(f.entity, f.target);
        OpenDocument& d = *document(in.document);
        std::vector<scene::Command> commands;
        const std::vector<scene::NamedField> now = scene::empty_names(*d.doc, [&](const scene::Entity* holder, std::string_view target) { return gone.contains({holder != nullptr ? holder->id : scene::LocalId{}, std::string(target)}); }, commands);
        if (now.size() != in.fields.size()) { r.reason = in.document + " changed since the look, so no field was emptied: do it again"; return r; }
        changes.push_back({&d, scene::cmd_batch(std::move(commands))});
    }
    std::vector<NamesStep::Part> outside;
    for (const DeadNames::In& in : dead.outside) {
        expected += in.fields.size();
        outside.push_back({in.document, in.fields, {}, {}});
    }
    const auto names = std::make_shared<NamesStep>(*this, std::move(outside));
    std::string ignored;
    if (!names->redo(r.reason) || names->emptied() != expected) {
        (void)names->undo(ignored);
        if (r.reason.empty()) r.reason = "a scene of the project changed since the look, so no field was emptied: do it again";
        return r;
    }
    const bool streamed = in_edited_world(active_);
    // the delete whose names these are, while nothing was done since
    DeleteStep& deleted = newest_delete(*this);
    const auto newest_is_the_delete = [&] {
        const OpenDocument* const d = document(deleted.document);
        if (d == nullptr || d->undo->undo_count() == 0 || d->undo->step_side(false, 0) != side_) return false;
        if (streamed) return in_edited_world(deleted.document) && !world_editing_->undo_ids.empty() && world_editing_->undo_ids.back() == deleted.world_step;
        return deleted.document == active_ && d->undo->step_id(false, 0) == deleted.step;
    };
    const bool joins = std::ranges::any_of(dead.outside, [&](const DeadNames::In& in) { return std::ranges::any_of(in.fields, [&](const scene::NamedField& f) { std::uint64_t id = 0; return scene::parse_stable_ref(f.target, id) && deleted.ids.contains(id); }); }) && newest_is_the_delete();
    if (streamed && !joins) {
        world_editing_->undo.push_back({});
        world_editing_->undo_ids.push_back(++world_editing_->next_step_id);
    }
    // a refusal half way leaves every document as it was
    std::vector<Change> back;
    const auto refused = [&](scene::Result why) {
        for (auto it = back.rbegin(); it != back.rend(); ++it) {
            if (streamed) { (void)apply_joined(*it->document, it->command); continue; }
            (void)scene::apply(*it->document->doc, it->command);
            ++it->document->revision;
        }
        if (streamed && !joins && back.empty()) { world_editing_->undo.pop_back(); world_editing_->undo_ids.pop_back(); }
        (void)names->undo(ignored);
        return why;
    };
    scene::Command own = scene::cmd_batch({});
    std::vector<DocumentsStep::Part> parts;
    for (Change& c : changes) {
        OpenDocument& d = *c.document;
        if (!streamed && d.name == active_) { own = std::move(c.command); continue; }
        if (r = streamed ? apply_joined(d, c.command) : scene::apply(*d.doc, c.command); !r.ok) return refused(std::move(r));
        back.push_back({&d, r.inverse});
        if (streamed) continue;
        mark_unsaved(d);
        ++d.revision;
        parts.push_back({d.name, std::move(c.command), r.inverse});
    }
    std::size_t steps = joins ? 1 : 0;
    if (!streamed && !dead.documents.empty()) {
        if (r = apply(own, false, parts.empty() ? nullptr : std::make_shared<DocumentsStep>(*this, std::move(parts))); !r.ok) return refused(std::move(r));
        ++steps;
    }
    r.ok = true;
    if (dead.outside.empty()) return r;
    // the active scene carries the step and does not change with it
    OpenDocument& home = *active();
    if (r = home.undo->apply(scene::cmd_batch({}), false, names); !r.ok) return r;
    ++edits_;
    if (streamed) {
        world_editing_->undo.back().push_back(home.name);
        end_world_redo(home);
    } else if (++steps > 1) {
        home.undo->join(steps);
    }
    if (joins && !streamed) deleted.step = home.undo->step_id(false, 0);
    touch("edit");
    return r;
}

void Session::take_world_names(streaming::WorldNames names) {
    if (world_editing_ == nullptr) return;
    world_editing_->names = std::move(names);
    const std::vector<std::string>& in = world_editing_->names.gone;
    // the pack named each object and field; this says where, and what to do about it
    if (!in.empty()) log(core::Severity::Warning, "editor", std::to_string(in.size()) + (in.size() == 1 ? " document has" : " documents have") + " fields whose object was not found: " + listed(in) + ". It was deleted, or it is part of a prefab instance that lacks its prefab or stands in another chunk. The files stay as they are; Tools > Empty Names of Deleted Objects lists the fields whose object is gone and empties them when you say so.");
}

void Session::renew_world_names(const std::string& world, std::vector<streaming::WorldNames::Part> parts, std::uint64_t closes) {
    if (world_editing_ == nullptr || world_editing_->world != world) return;
    WorldEditing& w = *world_editing_;
    std::erase_if(parts, [&](const streaming::WorldNames::Part& p) { const auto at = w.names_closed.find(p.document); return at != w.names_closed.end() && at->second > closes; });
    if (!parts.empty()) w.names.take(std::move(parts));
}

namespace {
constexpr std::string_view kChunkLook = "chunk-names";
constexpr std::int64_t kLookStandsNs = 2'000'000'000;  // a client's call trusts a look that old

// What a job reads of the edited world: its chunks that changed, then the documents that name one of `ids`.
struct NamesFirst {
    std::string command, document;  // the command that waits, and the document it changes
    core::json::Value params;
    std::string project, world, job;
    std::set<std::uint64_t> ids;
    std::set<std::string> names;
    std::optional<streaming::WorldNames> known;  // its documents and stamps: a look comes first
    std::uint64_t closes = 0;
    std::vector<streaming::WorldNames::Part> changed;
    struct Read { std::string name; std::unique_ptr<scene::Document> doc; std::vector<scene::Issue> issues; };
    std::vector<Read> read;
    std::shared_ptr<std::atomic<bool>> stop;
    bool ended = false, answered = false;
    CommandResult answer;
    LaterAnswer next;  // the answer itself comes later
};
struct NamesWait : CommandState {
    std::shared_ptr<NamesFirst> person;
    std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
    std::int64_t looked_ns = 0;
    std::uint64_t jobs = 0;
    bool runs = false, again = false;  // runs: the command that waited; again: a look was asked for during one
};
constexpr std::string_view kWait = "scene.names_first";
constexpr std::string_view kClosed = "the world was closed before its chunks were read, so nothing was changed";
NamesWait& waits(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state(kWait);
    if (slot == nullptr) slot = std::make_unique<NamesWait>();
    return static_cast<NamesWait&>(*slot);
}

void look(NamesFirst& n, Session& s) {
    n.known.emplace();
    n.known->documents = s.world_editing()->names.documents;
    n.known->stamps = s.world_editing()->names.stamps;
}
std::shared_ptr<NamesFirst> begun(Session& s) {
    auto n = std::make_shared<NamesFirst>();
    n->project = s.project_folder();
    n->world = s.world_editing()->world;
    n->closes = s.world_editing()->names_closes;
    n->stop = waits(s).stop;
    return n;
}

void read_beside(NamesFirst& n) {
    scene::Project project;
    std::string why, cache;
    if (!project.open(n.project, why)) return;
    if (n.known.has_value() && streaming::streaming_cache_path(project, n.world, "names", cache, why)) {
        n.changed = streaming::changed_names(project, n.world, *n.known, std::string(platform::parent_path(cache)), *n.stop);
        for (const streaming::WorldNames::Part& p : n.changed) if (std::ranges::any_of(p.named, [&](std::uint64_t id) { return n.ids.contains(id); })) n.names.insert(p.document);
    }
    for (const std::string& name : n.names) {
        if (n.stop->load(std::memory_order_acquire)) return;
        const schema::ReadScope scope("editor");
        NamesFirst::Read r{name, std::make_unique<scene::Document>(), {}};
        if (project.load_document(name, *r.doc, r.issues, why)) n.read.push_back(std::move(r));  // the open says why one does not read
    }
}
// On the window's thread. False when the world it was read for is closed.
bool take(Session& s, NamesFirst& n) {
    const WorldEditing* const w = s.world_editing();
    if (n.stop->load(std::memory_order_acquire) || w == nullptr || w->world != n.world) return false;
    s.renew_world_names(n.world, std::move(n.changed), n.closes);
    if (n.known.has_value()) waits(s).looked_ns = platform::monotonic_ns();
    for (NamesFirst::Read& r : n.read) if (const auto at = w->names_closed.find(r.name); at == w->names_closed.end() || at->second <= n.closes) s.keep_read(r.name, std::move(r.doc), std::move(r.issues));
    n.read.clear();
    return true;
}
CommandResult run_again(Session& s, const NamesFirst& n) {
    if (s.active() == nullptr || s.active()->name != n.document) return CommandResult::fail("another scene is open since the command began, so nothing was changed");
    waits(s).runs = true;
    CommandResult r = s.run(n.command, n.params);
    waits(s).runs = false;
    return r;
}
void forget_waiting(Session& s) {
    NamesWait& st = waits(s);
    st.stop->store(true, std::memory_order_release);
    st.stop = std::make_shared<std::atomic<bool>>(false);
    st.person.reset();
}
JAGE_EDITOR_SESSION_HOOK(.name = "names-first", .project_closing = &forget_waiting);
}  // namespace

std::optional<CommandResult> read_names_first(Session& s, std::string_view command, core::json::Value params, const std::vector<scene::LocalId>& ids) {
    const OpenDocument* const from = s.active();
    if (!s.rescans_beside() || s.playing() || from == nullptr || !s.in_edited_world(from->name) || waits(s).runs) return std::nullopt;
    const bool client = s.asks_nobody();
    const std::shared_ptr<NamesFirst> n = begun(s);
    for (const std::uint64_t id : ids_below(s, *from->doc, ids)) if (id != 0) n->ids.insert(id);
    n->names = s.closed_documents_naming(n->ids);
    // no window gets the focus back when an agent has pulled
    if (client && platform::monotonic_ns() - waits(s).looked_ns > kLookStandsNs) look(*n, s);
    if (n->ids.empty() || (n->names.empty() && !n->known.has_value())) return std::nullopt;
    n->command = std::string(command);
    n->document = from->name;
    n->params = std::move(params);
    n->job = "names-first-" + std::to_string(++waits(s).jobs);
    const auto end = [n, client](Session& in) {
        n->ended = true;
        if (!take(in, *n)) { n->answer = CommandResult::fail(std::string(kClosed)); n->answered = true; }
        if (client || n->answered) return;
        waits(in).person.reset();
        n->answer = run_again(in, *n);
        n->next = std::exchange(n->answer.later, nullptr);
        n->answered = !n->next;
    };
    std::string error;
    if (!s.start_background(n->job, {}, [n] { read_beside(*n); }, end, error)) return std::nullopt;
    if (!client) waits(s).person = n;
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"running", core::json::Value("reading the chunks that name it")}}));
    r.later = [n](Session& in, CommandResult& out) {
        if (n->next) return n->next(in, out);
        if (!n->answered && n->stop->load(std::memory_order_acquire)) { n->answer = CommandResult::fail(std::string(kClosed)); n->answered = true; }
        if (n->ended && !n->answered) {
            n->answer = run_again(in, *n);
            n->answered = true;
            n->next = std::exchange(n->answer.later, nullptr);
            if (n->next) return false;
        }
        if (n->answered) out = n->answer;
        return n->answered;
    };
    return r;
}

void run_waiting_edit(Session& s) {
    if (s.find_command_state(kWait) == nullptr || waits(s).person == nullptr || s.seat() != nullptr || s.asks_nobody()) return;
    s.finish_background_job(std::exchange(waits(s).person, nullptr)->job);
}

void look_at_chunks(Session& s) {
    if (!s.rescans_beside() || s.world_editing() == nullptr || s.world_editing()->names.documents.empty()) return;
    if (s.background_running(kChunkLook)) { waits(s).again = true; return; }
    const std::shared_ptr<NamesFirst> n = begun(s);
    look(*n, s);
    std::string unused;
    (void)s.start_background(kChunkLook, {}, [n] { read_beside(*n); }, [n](Session& in) { if (take(in, *n) && std::exchange(waits(in).again, false)) look_at_chunks(in); }, unused);
}

}  // namespace jage::editor
