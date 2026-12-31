// Hide and pick lock for editing (manual 14, "Hide and lock"): the marks, the Hierarchy's eye and the commands.
#include "jage/editor/edit_marks.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string side_of(const Session& s) { return s.seat() != nullptr ? s.seat()->name : std::string(); }

struct MarkChange { std::uint64_t stable = 0; bool lock = false, on = false; std::string by; };  // by: who hid it, before or after

void turn(EditMarks& m, const MarkChange& c, bool on) {
    std::set<std::uint64_t>& marks = c.lock ? m.locked : m.hidden;
    if (on) marks.insert(c.stable); else marks.erase(c.stable);
    if (c.lock) return;
    if (on && !c.by.empty()) m.hidden_by[c.stable] = c.by; else m.hidden_by.erase(c.stable);
}
}  // namespace

// A change of the marks on the undo stack, as a selection is: it holds what changed, so another side's marks stay as they are.
class MarksStep final : public scene::UndoEffect {
public:
    MarksStep(Session& s, std::string title, std::string side, std::vector<MarkChange> changes) : s_(s), title_(std::move(title)), side_(std::move(side)), changes_(std::move(changes)) {}
    bool undo(std::string&) override { put(changes_, false); return true; }
    bool redo(std::string&) override { put(changes_, true); return true; }
    bool writes_outside() const noexcept override { return false; }
    std::string_view title() const noexcept override { return title_; }
    std::size_t bytes() const noexcept override {
        std::size_t n = title_.size() + side_.size() + changes_.capacity() * sizeof(MarkChange);
        for (const MarkChange& c : changes_) n += c.by.size();
        return n;
    }
    void touches(scene::StepTouch& touch) const override { for (const MarkChange& c : changes_) touch.view.push_back(c.lock ? ~c.stable : c.stable); }
    [[nodiscard]] const std::string& side() const noexcept { return side_; }
    void join(std::vector<MarkChange> more) { put(more, true); changes_.insert(changes_.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end())); }
private:
    void put(const std::vector<MarkChange>& changes, bool forward) {
        for (const MarkChange& c : changes) turn(s_.edit_marks, c, c.on == forward);
        ++s_.edit_marks.revision;
        s_.touch("marks");
    }
    Session& s_;
    std::string title_, side_;
    std::vector<MarkChange> changes_;
};

namespace {
bool marked(const EditMarks& m, std::uint64_t stable, bool lock) { return (lock ? m.locked : m.hidden).contains(stable); }

void want(const EditMarks& m, std::vector<MarkChange>& out, std::uint64_t stable, bool lock, bool on, const std::string& side) {
    if (stable == 0 || marked(m, stable, lock) == on) return;
    const auto by = m.hidden_by.find(stable);
    out.push_back({stable, lock, on, lock ? std::string() : on ? side : by != m.hidden_by.end() ? by->second : std::string()});
}

// Makes the changes one undo step of the caller; `join`: a client's call that goes on with its step before, which grows by them.
std::string commit(Session& s, const char* title, std::vector<MarkChange> changes, bool join = false) {
    if (changes.empty()) return {};
    EditMarks& m = s.edit_marks;
    const std::string side = side_of(s);
    if (const std::shared_ptr<MarksStep> last = m.newest.lock(); join && !side.empty() && last != nullptr && last->side() == side && last->title() == title && s.newest_step_effect() == last) {
        last->join(std::move(changes));
        return {};
    }
    auto step = std::make_shared<MarksStep>(s, title, side, std::move(changes));
    std::string none;
    if (s.active() == nullptr) { (void)step->redo(none); return {}; }  // no scene holds the step
    if (std::string refused = s.add_view_step(step); !refused.empty()) return refused;
    m.newest = step;
    (void)step->redo(none);
    return {};
}

// What isolating `ids` hides: what stands beside them and beside their parents, up to the roots.
std::set<std::uint64_t> others(const scene::Document& doc, const std::vector<scene::LocalId>& ids) {
    const auto up = [&](const scene::Entity& e) { return e.parent.valid() ? doc.find(e.parent) : nullptr; };
    std::set<scene::LocalId> named(ids.begin(), ids.end()), kept;
    std::set<scene::LocalId> open;  // the parents whose other children go; an invalid id stands for the roots
    for (const scene::LocalId id : ids) {
        const scene::Entity* at = doc.find(id);
        bool inside = false;  // it is shown with a named object above it
        for (const scene::Entity* e = up(*at); e != nullptr && !inside; e = up(*e)) inside = named.contains(e->id);
        if (inside) continue;
        for (const scene::Entity* e = at; e != nullptr && kept.insert(e->id).second; e = up(*e)) open.insert(e->parent);
    }
    std::set<std::uint64_t> out;
    for (const scene::LocalId parent : open)
        for (const scene::LocalId id : parent.valid() ? doc.find(parent)->children : doc.roots())
            if (!kept.contains(id)) if (const scene::Entity* o = doc.find(id); o != nullptr && o->stable != 0) out.insert(o->stable);
    return out;
}

// The objects of the active scene a call names: `ids`, `id`, the children of `parent`, else the selection. An unknown one of a list goes to `unknown`.
std::vector<scene::LocalId> named_here(Session& s, const CommandArgs& a, Array& unknown, std::string& error) {
    std::vector<scene::LocalId> out;
    const scene::Document& doc = *s.active()->doc;
    const auto at = [&](const std::string& id) { return id == "primary" ? s.primary() : scene::LocalId::parse(id); };
    if (const Value* many = a.get("ids"); many != nullptr) {
        if (many->type() != core::json::Type::Array) { error = "ids is an array of local ids"; return out; }
        for (const Value& v : many->as_array()) {
            const scene::LocalId id = v.type() == core::json::Type::String ? scene::LocalId::parse(v.as_string()) : scene::LocalId{};
            if (doc.find(id) != nullptr) out.push_back(id); else unknown.push_back(v);
        }
        if (out.empty() && !unknown.empty()) error = "no entity " + core::json::write(unknown.front()) + (unknown.size() > 1 ? " nor any other of the " + std::to_string(unknown.size()) + " ids" : "");
    } else if (const std::string id = a.str("id"), parent = a.str("parent"); !id.empty() || !parent.empty()) {
        const scene::Entity* e = doc.find(at(id.empty() ? parent : id));
        if (e == nullptr) error = "no entity " + (id.empty() ? parent : id);
        else if (!id.empty()) out.push_back(e->id);
        else if (out = e->children; out.empty()) error = e->name + " has no children";
    } else {
        for (const scene::LocalId chosen : s.selection()) if (doc.find(chosen) != nullptr) out.push_back(chosen);
    }
    if (out.empty() && error.empty()) error = "nothing selected";
    return out;
}

// The entities a call names, by stable id: `stables` in any open scene, else those of the active one.
std::vector<std::uint64_t> named(Session& s, const CommandArgs& a, Array& unknown, std::string& error) {
    std::vector<std::uint64_t> out;
    if (s.active() == nullptr) { error = "no active scene"; return out; }
    if (const Value* list = a.get("stables"); list != nullptr) {
        if (list->type() != core::json::Type::Array) { error = "stables is an array of stable ids"; return out; }
        std::set<std::uint64_t> open;
        for (const auto& x : s.documents()) for (const scene::LocalId id : x->doc->all()) open.insert(x->doc->find(id)->stable);
        for (const Value& v : list->as_array()) {
            std::uint64_t stable = 0;
            if (v.type() == core::json::Type::String && scene::parse_stable_ref(v.as_string(), stable) && open.contains(stable)) out.push_back(stable); else unknown.push_back(v);
        }
        if (out.empty()) { error = unknown.empty() ? "nothing selected" : "no entity with the stable id " + core::json::write(unknown.front()) + " in an open scene"; return out; }
    } else {
        for (const scene::LocalId id : named_here(s, a, unknown, error)) out.push_back(s.active()->doc->find(id)->stable);
        if (!error.empty()) return {};
    }
    std::set<std::uint64_t> seen;
    std::erase_if(out, [&](std::uint64_t stable) { return !seen.insert(stable).second; });
    return out;
}

Value marks_value(const Session& s) {
    Object o;
    o.emplace_back("hidden", Value(static_cast<std::int64_t>(s.edit_marks.hidden.size())));
    o.emplace_back("locked", Value(static_cast<std::int64_t>(s.edit_marks.locked.size())));
    return Value(std::move(o));
}

bool switch_ok(const CommandArgs& a) { const Value* v = a.get("on"); return v == nullptr || v->type() == core::json::Type::Bool; }

// a call that names nothing and sets nothing
bool only_reads(const CommandArgs& a) {
    for (const char* k : {"id", "ids", "parent", "on"}) if (a.get(k) != nullptr) return false;
    return !a.flag("toggle");
}

CommandResult done(Session& s, std::string refused, Array unknown = {}) {
    if (!refused.empty()) return CommandResult::fail(std::move(refused));
    Value v = marks_value(s);
    if (!unknown.empty()) v.set("unknown", Value(std::move(unknown)));
    return CommandResult::success(std::move(v));
}

// `on` as given; without it every named entity takes the opposite of the first one's state
CommandResult mark(Session& s, const CommandArgs& a, bool lock) {
    if (a.get("stables") == nullptr && only_reads(a)) return CommandResult::success(marks_value(s));
    std::string error;
    Array unknown;
    const std::vector<std::uint64_t> stables = named(s, a, unknown, error);
    if (!error.empty()) return CommandResult::fail(error);
    if (!switch_ok(a)) return CommandResult::fail("on is true or false");
    const bool on = a.flag("on", !marked(s.edit_marks, stables.front(), lock));
    const std::string side = side_of(s);
    std::vector<MarkChange> changes;
    for (const std::uint64_t stable : stables) want(s.edit_marks, changes, stable, lock, on, side);
    return done(s, commit(s, lock ? (on ? "Lock" : "Unlock") : on ? "Hide" : "Show", std::move(changes), a.get("on") != nullptr), std::move(unknown));
}

std::string show_only(Session& s, const std::set<std::uint64_t>& hidden) {
    const std::string side = side_of(s);
    std::vector<MarkChange> changes;
    for (const std::uint64_t stable : s.edit_marks.hidden) if (!hidden.contains(stable)) want(s.edit_marks, changes, stable, false, false, side);
    for (const std::uint64_t stable : hidden) want(s.edit_marks, changes, stable, false, true, side);
    return commit(s, hidden.empty() ? "Show All" : "Show Only This", std::move(changes));
}

constexpr std::string_view kWindow = "window";

CommandResult view_hide(Session& s, const CommandArgs& a) { return mark(s, a, false); }
CommandResult view_lock(Session& s, const CommandArgs& a) { return mark(s, a, true); }
CommandResult view_isolate(Session& s, const CommandArgs& a) {
    if (only_reads(a)) return CommandResult::success(marks_value(s));
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    std::string error;
    Array unknown;
    const std::vector<scene::LocalId> at = named_here(s, a, unknown, error);
    if (!error.empty()) return CommandResult::fail(error);
    if (!switch_ok(a)) return CommandResult::fail("on is true or false");
    std::set<std::uint64_t> next = others(*s.active()->doc, at);
    if (!a.flag("on", next != s.edit_marks.hidden)) next.clear();
    return done(s, show_only(s, next), std::move(unknown));
}
CommandResult view_show_all(Session& s, const CommandArgs& a) {
    const std::string by = a.str("by");
    std::vector<MarkChange> changes;
    for (const std::uint64_t stable : s.edit_marks.hidden) {
        const auto owner = s.edit_marks.hidden_by.find(stable);
        if (by.empty() || by == (owner != s.edit_marks.hidden_by.end() ? std::string_view(owner->second) : kWindow)) want(s.edit_marks, changes, stable, false, false, {});
    }
    if (!by.empty() && changes.empty()) return CommandResult::fail("nothing is hidden by " + by + ": view.hidden lists who hid what");
    const std::size_t count = changes.size();
    if (std::string refused = commit(s, by.empty() ? "Show All" : "Show Group", std::move(changes)); !refused.empty()) return CommandResult::fail(refused);
    if (count != 0 && s.seat() == nullptr) { s.edit_marks.shown = count; s.edit_marks.shown_revision = s.edit_marks.revision; }
    return CommandResult::success(marks_value(s));
}
CommandResult view_unlock_all(Session& s, const CommandArgs&) {
    std::vector<MarkChange> changes;
    for (const std::uint64_t stable : s.edit_marks.locked) want(s.edit_marks, changes, stable, true, false, {});
    return done(s, commit(s, "Unlock All", std::move(changes)));
}
CommandResult view_hidden(Session& s, const CommandArgs& a) {
    const std::size_t limit = static_cast<std::size_t>(std::max(0.0, a.num("limit", 100)));
    Array groups;
    for (const HiddenGroup& g : hidden_groups(s)) {
        Array list;
        for (const HiddenEntity& e : g.entities) {
            if (list.size() >= limit) break;
            list.emplace_back(Object{{"stable", Value(scene::stable_ref_text(e.stable))}, {"name", Value(e.name)}, {"document", Value(e.document)}});
        }
        groups.emplace_back(Object{{"by", Value(g.by.empty() ? std::string(kWindow) : g.by)}, {"count", Value(static_cast<std::int64_t>(g.entities.size()))}, {"entities", Value(std::move(list))}});
    }
    Value v = marks_value(s);
    v.set("groups", Value(std::move(groups)));
    return CommandResult::success(std::move(v));
}
constexpr CommandParam kMark[] = {{"id", "string", "local id ('primary' for the selection's primary; default the selection)", false}, {"ids", "array", "local ids, one undo step; the answer names unknown ones", false}, {"parent", "string", "every object directly under this one", false}, {"stables", "array", "stable ids of any open scenes, one undo step", false}, {"on", "bool", "true or false; without it named entities turn over", false}, {"toggle", "bool", "true turns the selection over; a call without any argument only reads", false}};
constexpr CommandParam kIsolate[] = {{"id", "string", "local id (default the selection)", false}, {"ids", "array", "local ids, shown together; the answer names unknown ones", false}, {"parent", "string", "every object directly under this one", false}, {"on", "bool", "true hides everything else, false shows everything; without it a named entity turns over", false}, {"toggle", "bool", "true turns the selection over; a call without any argument only reads", false}};
constexpr CommandParam kShowAll[] = {{"by", "string", "only what this side hid: window, or a client's name as view.hidden lists it", false}};
constexpr CommandParam kHidden[] = {{"limit", "number", "entities listed per group (default 100)", false}};
constexpr CommandParam kNoArgs[] = {{"", "", "", false}};
}  // namespace

Mark mark_of(const std::set<std::uint64_t>& marks, const scene::Document& doc, scene::LocalId id) {
    if (marks.empty()) return Mark::None;
    Mark found = Mark::Own;
    for (const scene::Entity* e = doc.find(id); e != nullptr; e = e->parent.valid() ? doc.find(e->parent) : nullptr) {
        if (e->stable != 0 && marks.contains(e->stable)) return found;
        found = Mark::Parent;
    }
    return Mark::None;
}

namespace {
void run_mark(Session& s, const char* command, scene::LocalId id, bool on) { (void)s.run(command, Value(Object{{"id", Value(id.str())}, {"on", Value(on)}})); }
}  // namespace
void set_hidden(Session& s, scene::LocalId id, bool on) { run_mark(s, "view.hide", id, on); }
void set_locked(Session& s, scene::LocalId id, bool on) { run_mark(s, "view.lock", id, on); }
void isolate(Session& s, scene::LocalId id) { (void)s.run("view.isolate", Value(Object{{"id", Value(id.str())}})); }

std::vector<HiddenGroup> hidden_groups(const Session& s) {
    std::map<std::string, std::vector<HiddenEntity>> by;
    if (!s.edit_marks.hidden.empty())
        for (const auto& d : s.documents())
            for (const scene::LocalId id : d->doc->all()) {
                const scene::Entity* e = d->doc->find(id);
                if (!s.edit_marks.hidden.contains(e->stable)) continue;
                const auto owner = s.edit_marks.hidden_by.find(e->stable);
                by[owner != s.edit_marks.hidden_by.end() ? owner->second : std::string()].push_back({e->stable, e->name, d->name});
            }
    std::vector<HiddenGroup> out;
    for (auto& [side, entities] : by) out.push_back({side, std::move(entities)});
    return out;
}

bool shown_step_is_next(Session& s) {
    const EditMarks& m = s.edit_marks;
    const std::shared_ptr<MarksStep> last = m.newest.lock();
    return m.shown_revision != 0 && m.shown_revision == m.revision && last != nullptr && last->side().empty() && s.newest_step_effect() == last;
}

EyeState eye_of(const Session& s, const scene::Document& doc, scene::LocalId id) {
    if (!kEyeHides) { const bool on = entity_enabled(doc, id); return {on, false, on ? "Disable (saved with the scene)" : "Enable (saved with the scene)"}; }
    const Mark m = mark_of(s.edit_marks.hidden, doc, id);
    if (m == Mark::Parent) return {false, true, "Hidden with its parent"};
    return {m == Mark::None, false, m == Mark::None ? "Hide while editing; Alt-click shows this alone" : "Show again"};
}

void press_eye(Session& s, scene::LocalId id, bool alt) {
    if (s.active() == nullptr) return;
    const scene::Document& doc = *s.active()->doc;
    if (!kEyeHides) { set_entity_enabled(s, id, !entity_enabled(doc, id)); return; }
    if (alt) isolate(s, id);
    else set_hidden(s, id, mark_of(s.edit_marks.hidden, doc, id) != Mark::Own);
}

bool entity_enabled(const scene::Document& doc, scene::LocalId id) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return true;
    const auto it = e->components.find("Enabled");
    const Value* v = it != e->components.end() ? it->second.find("value") : nullptr;
    return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool();
}

void set_entity_enabled(Session& s, scene::LocalId id, bool on) {
    (void)s.run("component.add", Value(Object{{"id", Value(id.str())}, {"type", Value("Enabled")}, {"value", Value(Object{{"value", Value(on)}})}}));
}

void link_edit_marks_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("view.hide", "Hide or Show in Scene View", "View", "", "hides entities and their children in the Scene view while editing, or shows them again; an undo step that leaves the scene unchanged", kMark, &view_hide, true, true, true, None);
JAGE_EDITOR_COMMAND("view.lock", "Lock or Unlock Picking", "View", "", "makes entities and their children unpickable in the Scene view, or pickable again; an undo step that leaves the scene unchanged", kMark, &view_lock, true, true, true, None);
JAGE_EDITOR_COMMAND("view.isolate", "Show Only This", "View", "", "hides everything else in the Scene view while editing; run again it shows everything; one undo step", kIsolate, &view_isolate, true, true, true, None);
JAGE_EDITOR_COMMAND("view.show_all", "Show All", "View", "", "shows every entity hidden while editing, or those one side hid; one undo step", kShowAll, &view_show_all, true, false, true, None);
JAGE_EDITOR_COMMAND("view.unlock_all", "Unlock All", "View", "", "makes every entity pickable again; one undo step", kNoArgs, &view_unlock_all, true, false, true, None);
JAGE_EDITOR_COMMAND("view.hidden", "List Hidden", "View", "", "what is hidden while editing, grouped by who hid it: the window or a client", kHidden, &view_hidden, true, true, false, None);
