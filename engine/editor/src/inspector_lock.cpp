#include "inspector_lock.hpp"

#include <algorithm>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

bool same_mark(const SelectionMark& a, const SelectionMark& b) { return a.document == b.document && a.ids == b.ids && a.primary == b.primary; }

template <class R, class... A>
void hold(std::function<R(A...)>& handler, Session& s, const std::shared_ptr<const InspectorSubject>& subject) {
    if (!handler) return;
    handler = [&s, subject, inner = std::move(handler)](A... a) -> R {
        const InspectorScope scope(s, subject);
        if (!scope.holds()) return R();
        return inner(std::forward<A>(a)...);
    };
}

// The entity a lock names in `d`: under its id, or under another one that carries its stable id.
scene::LocalId standing(const scene::Document& d, scene::LocalId id, std::uint64_t stable, bool search) {
    if (const scene::Entity* e = d.find(id); e != nullptr && e->stable == stable) return id;
    if (search && stable != 0)
        for (const scene::LocalId other : d.all()) if (const scene::Entity* e = d.find(other); e != nullptr && e->stable == stable) return other;
    return {};
}
}  // namespace

InspectorScope::InspectorScope(Session& session, std::shared_ptr<const InspectorSubject> subject) : session_(session) {
    if (subject == nullptr || session.inspector_scope_ != nullptr) return;
    const bool asset = subject->document.empty();
    OpenDocument* own = asset ? session.active() : session.document(subject->document);
    const bool other = own != nullptr && own->name != session.active_;
    holds_ = session.seat_ == nullptr && (asset || (own != nullptr && !(other && session.playing())));
    if (!holds_) return;
    subject_ = std::move(subject);
    window_ = session.selection_mark();
    camera_ = session.camera;
    if (other) {
        if (!(session.in_edited_world(session.active_) && session.in_edited_world(own->name))) {
            if (OpenDocument* here = session.active()) here->camera = session.camera;
            session.camera = own->camera;
        }
        session.active_ = own->name;
    }
    session.selection_ = subject_->ids;
    session.primary_ = subject_->primary;
    material_ = std::exchange(session.inspected_material, subject_->materials.empty() ? std::string() : subject_->materials.front());
    materials_ = std::exchange(session.inspected_materials, subject_->materials);
    volume_ = std::exchange(session.inspected_volume, subject_->volume);
    put_ = session.selection_mark();
    session.inspector_scope_ = this;
}

InspectorScope::~InspectorScope() {
    if (subject_ == nullptr) return;
    Session& s = session_;
    s.inspector_scope_ = nullptr;
    const SelectionMark now = s.selection_mark();
    const bool asset = s.inspected_materials != subject_->materials || s.inspected_volume != subject_->volume;
    if (!asset && !same_mark(now, put_)) {
        s.settle_inspector_lock();
        const bool followed = s.inspector_lock_ != nullptr && now.document == s.inspector_lock_->document && now.ids == s.inspector_lock_->ids;
        if (followed ? same_mark(window_, put_) : (!now.ids.empty() || now.document != put_.document)) return;  // the selection went along, or a command chose another
    }
    const OpenDocument* back = s.document(window_.document);
    if (back == nullptr && !window_.document.empty()) return;  // closed inside: what is active now stays
    if (now.document != window_.document) {
        if (!(s.in_edited_world(now.document) && s.in_edited_world(window_.document))) {
            if (OpenDocument* there = s.active()) there->camera = s.camera;
            s.camera = camera_;
        }
        s.active_ = window_.document;
    }
    s.selection_.clear();
    s.primary_ = {};
    if (asset) return;  // a command showed another asset: it stands with nothing selected
    for (const scene::LocalId id : window_.ids) if (s.playing() || back->doc->find(id) != nullptr) s.selection_.push_back(id);
    s.primary_ = std::ranges::find(s.selection_, window_.primary) != s.selection_.end() ? window_.primary : (s.selection_.empty() ? scene::LocalId{} : s.selection_.back());
    s.inspected_material = std::move(material_);
    s.inspected_materials = std::move(materials_);
    s.inspected_volume = std::move(volume_);
}

bool Session::lock_inspector(std::string& error) {
    const WindowScope window(*this);
    if (graph_choice.shown) { error = "the Inspector shows a part of an animation graph, which cannot be locked: select an object, or name it with id"; return false; }
    const InspectorContent* const content = inspected_content.empty() ? nullptr : inspector_content_registry.find(inspected_content);
    if (content != nullptr && content->build != nullptr && content->revision != nullptr && content->revision(*this) != 0) { error = "the Inspector shows a part of the document of another panel, which cannot be locked: select an object, or name it with id"; return false; }
    if (primary_.valid() && active() != nullptr) return lock_inspector(active_, selection_, primary_, error);
    auto subject = std::make_shared<InspectorSubject>();
    subject->materials = !inspected_materials.empty() ? inspected_materials : inspected_material.empty() ? std::vector<std::string>{} : std::vector<std::string>{inspected_material};
    if (subject->materials.empty()) subject->volume = inspected_volume;
    if (subject->materials.empty() && subject->volume.empty()) { error = "the Inspector shows no object to lock: select one, or name it with id"; return false; }
    inspector_lock_ = std::move(subject);
    touch("inspector");
    return true;
}

bool Session::lock_inspector(std::string_view scene_name, std::vector<scene::LocalId> ids, scene::LocalId primary, std::string& error) {
    const OpenDocument* d = document(scene_name);
    if (d == nullptr) { error = "scene " + std::string(scene_name) + " is not open"; return false; }
    if (ids.empty()) { error = "no entity named"; return false; }
    const scene::Document& shown = play_doc_ != nullptr && scene_name == active_ ? *play_doc_ : *d->doc;
    auto subject = std::make_shared<InspectorSubject>();
    subject->document = d->name;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = shown.find(id);
        if (e == nullptr) { error = "no entity " + id.str() + " in scene " + d->name; return false; }
        subject->stables.push_back(e->stable);
    }
    subject->primary = primary;
    subject->ids = std::move(ids);
    inspector_lock_ = std::move(subject);
    touch("inspector");
    return true;
}

void Session::unlock_inspector() {
    if (inspector_lock_ == nullptr) return;
    inspector_lock_.reset();
    touch("inspector");
}

void Session::settle_inspector_lock() {
    if (inspector_lock_ == nullptr || playing()) return;
    const InspectorSubject& at = *inspector_lock_;
    if (at.document.empty()) {
        const auto gone = [&](const std::string& path) {
            const std::string full = assets() != nullptr ? assets()->checked_file(path) : std::string();
            return full.empty() || !platform::exists(full);
        };
        if (at.volume.empty() ? std::ranges::any_of(at.materials, gone) : gone(at.volume)) unlock_inspector();
        return;
    }
    const OpenDocument* own = document(at.document);
    bool stands = own != nullptr;
    for (std::size_t i = 0; stands && i < at.ids.size(); ++i) stands = standing(*own->doc, at.ids[i], at.stables[i], false).valid();
    if (stands) return;
    std::vector<const OpenDocument*> places;
    if (own != nullptr) places.push_back(own);
    if (in_edited_world(at.document)) for (const auto& d : documents_) if (d.get() != own && in_edited_world(d->name)) places.push_back(d.get());
    // all that are left in the first one's chunk, as a selection follows
    for (const OpenDocument* d : places) {
        auto next = std::make_shared<InspectorSubject>();
        next->document = d->name;
        for (std::size_t i = 0; i < at.ids.size(); ++i) {
            const scene::LocalId id = standing(*d->doc, at.ids[i], at.stables[i], true);
            if (!id.valid()) continue;
            next->ids.push_back(id);
            next->stables.push_back(at.stables[i]);
            if (at.ids[i] == at.primary) next->primary = id;
        }
        if (next->ids.empty()) continue;
        if (!next->primary.valid()) next->primary = next->ids.back();
        inspector_lock_ = std::move(next);
        touch("inspector");
        return;
    }
    unlock_inspector();
}

void hold_handlers(Session& s, ui::Element& tree) {
    const InspectorScope* scope = s.inspector_scope();
    if (scope == nullptr) return;
    tree.visit([&s, &tree, subject = scope->subject()](ui::Element& e) {
        if (&e == &tree) return;
        const auto each = [&](auto&... handlers) { (hold(handlers, s, subject), ...); };
        each(e.on_bind_row, e.on_pointer_trickle, e.on_pointer_bubble, e.on_pointer_capture_out, e.on_key_trickle, e.on_key, e.on_text, e.on_drag_start, e.on_drag_over, e.on_drop, e.on_drag_leave, e.on_context_menu);
        each(e.on_click, e.on_change, e.on_focus, e.on_blur, e.on_text_changed, e.on_confirm, e.on_hover, e.on_pointer, e.on_navigation, e.on_navigation_trickle);
    });
}

FieldCommit held_commit(Session& s, FieldCommit commit) {
    if (const InspectorScope* scope = s.inspector_scope()) hold(commit, s, scope->subject());
    return commit;
}

namespace {
void hold_rows(Session& s, const std::shared_ptr<const InspectorSubject>& subject, std::vector<ui::MenuItem>& items) {
    for (ui::MenuItem& m : items) { hold(m.run, s, subject); hold_rows(s, subject, m.items); }
}
}  // namespace

std::vector<ui::MenuItem> held_menu(Session& s, std::vector<ui::MenuItem> items) {
    if (const InspectorScope* scope = s.inspector_scope()) hold_rows(s, scope->subject(), items);
    return items;
}

namespace {
CommandResult inspector_lock(Session& s, const CommandArgs& a) {
    std::string error;
    const Value* list = a.get("ids");
    if (list != nullptr && list->type() != core::json::Type::Array) return CommandResult::fail("ids is a list of local ids");
    const bool named = list != nullptr || !a.str("id").empty();
    const bool on = a.get("on") != nullptr ? a.flag("on") : named || s.inspector_lock() == nullptr;
    if (!named && a.get("on") == nullptr && !a.flag("toggle")) {
        // only reads
    } else if (!on) {
        s.unlock_inspector();
    } else if (named) {
        std::vector<scene::LocalId> ids;
        if (list != nullptr) for (const Value& v : list->as_array()) ids.push_back(scene::LocalId::parse(v.type() == core::json::Type::String ? v.as_string() : std::string()));
        scene::LocalId primary = ids.empty() ? scene::LocalId{} : ids.back();
        if (!a.str("id").empty()) {
            primary = scene::LocalId::parse(a.str("id"));
            if (std::ranges::find(ids, primary) == ids.end()) ids.push_back(primary);
        }
        const std::string place = a.str("scene").empty() && s.active() != nullptr ? s.active()->name : a.str("scene");
        if (!s.lock_inspector(place, std::move(ids), primary, error)) return CommandResult::fail(error);
    } else if (!s.lock_inspector(error)) {
        return CommandResult::fail(error);
    }
    const std::shared_ptr<const InspectorSubject> lock = s.inspector_lock();
    Object o{{"locked", Value(lock != nullptr)}};
    if (lock != nullptr && !lock->document.empty()) {
        Array ids, names;
        const OpenDocument* d = s.document(lock->document);
        const WindowScope window(s);
        const scene::Document& shown = s.playing() && s.play_document() != nullptr && s.active() == d ? *s.play_document() : *d->doc;
        for (const scene::LocalId id : lock->ids) {
            ids.emplace_back(id.str());
            const scene::Entity* e = shown.find(id);
            names.emplace_back(e != nullptr ? e->name : std::string());
        }
        o.emplace_back("scene", Value(lock->document));
        o.emplace_back("ids", Value(std::move(ids)));
        o.emplace_back("names", Value(std::move(names)));
    } else if (lock != nullptr && !lock->volume.empty()) {
        o.emplace_back("volume", Value(lock->volume));
    } else if (lock != nullptr) {
        Array materials;
        for (const std::string& m : lock->materials) materials.emplace_back(m);
        o.emplace_back("materials", Value(std::move(materials)));
    }
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kLock[] = {{"on", "bool", "locked or following the selection; a named entity locks without it", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}, {"id", "string", "local id of the entity to show instead of the shown one", false},
    {"ids", "array", "local ids: the entities shown together, the fields of `id` or of the last one", false}, {"scene", "string", "the open scene of those ids (the active one by default)", false}};
}  // namespace

JAGE_EDITOR_COMMAND("inspector.lock", "Lock Inspector", "View", "", "the window's Inspector stays on the object it shows, or on the named entities, while the selection moves; edits in it change that object. It ends when the object is deleted or its scene closes", kLock, &inspector_lock, false, false, false, None);

}  // namespace jage::editor
