// Keep After Stop: the values changed by edits of a Play, and what of them Stop writes into the scene (manual 14, "Keep After Stop").
#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace g = core::geo;

constexpr std::string_view kNameField = "name";  // of an object's name, which no component holds

bool same(const Value& a, const Value& b) { return core::json::write_line(a) == core::json::write_line(b); }
bool is_object(const Value& v) { return v.type() == core::json::Type::Object; }

// A component as its type reads it, so that two forms of the same values are equal.
Value read_form(const std::string& type, const Value& value) {
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr || !is_object(value)) return value;
    std::vector<std::uint8_t> storage(st->size);
    if (st->copy != nullptr) st->copy(storage.data(), st->defaults); else std::memcpy(storage.data(), st->defaults, st->size);
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*st, value, storage.data(), issues, scene::scene_ref_codec());
    Value out = schema::to_json(*st, storage.data(), scene::scene_ref_codec());
    if (st->destroy != nullptr) st->destroy(storage.data());
    return out;
}

Value singleton_of(const scene::Document& doc, const std::string& type) {
    const auto it = doc.singletons().find(type);
    if (it == doc.singletons().end()) return read_form(type, Value(Object{}));
    return read_form(type, it->second);
}

// Null when the scene has no such component.
Value scene_value(const Session& s, const scene::Document& doc, scene::LocalId id, const std::string& type) {
    if (!id.valid()) return singleton_of(doc, type);
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return {};
    if (type.empty()) return Value(e->name);
    if (const auto own = e->components.find(type); own != e->components.end() && e->prefab == nullptr) return read_form(type, own->second);
    if (e->prefab == nullptr) return {};
    const std::map<std::string, Value> all = prefab_effective_root_components(s, *e);
    const auto it = all.find(type);
    return it != all.end() ? read_form(type, it->second) : Value();
}

Value played_value(const scene::Document& doc, scene::LocalId id, const std::string& type) {
    if (!id.valid()) return singleton_of(doc, type);
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return {};
    if (type.empty()) return Value(e->name);
    const auto it = e->components.find(type);
    return it != e->components.end() ? read_form(type, it->second) : Value();
}

const Value* value_at(const Value& component, std::string_view path) {
    const Value* at = &component;
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        at = is_object(*at) ? at->find(std::string(path.substr(0, dot))) : nullptr;
        path = dot == std::string_view::npos ? std::string_view() : path.substr(dot + 1);
    }
    return at;
}
void put_value(Value& component, std::string_view path, const Value& value) {
    const std::size_t dot = path.find('.');
    const std::string key(path.substr(0, dot));
    if (dot == std::string_view::npos) { component.set(key, value); return; }
    Value inner = component.find(key) != nullptr ? *component.find(key) : Value(Object{});
    put_value(inner, path.substr(dot + 1), value);
    component.set(key, std::move(inner));
}

void add_path(std::vector<std::string>& paths, std::string path) {
    if (std::ranges::find(paths, path) == paths.end()) paths.push_back(std::move(path));
}
// Where two forms of a component differ; a vector and a list are one value.
void differing(const Value& was, const Value& now, const std::string& at, std::vector<std::string>& paths) {
    if (!is_object(was) || !is_object(now)) { if (!same(was, now)) add_path(paths, at); return; }
    for (const auto& [key, value] : now.as_object()) {
        if (key.starts_with("$")) continue;
        const Value* before = was.find(key);
        differing(before != nullptr ? *before : Value(), value, at.empty() ? key : at + "." + key, paths);
    }
}
// The value a set field belongs to: the entry of a vector or a list is all of it; empty for a struct, whose differing fields say it.
std::string whole_value(const Value& component, std::string_view path) {
    const Value* at = &component;
    std::string out;
    while (is_object(*at) && !path.empty()) {
        const std::size_t dot = path.find('.');
        const std::string key(path.substr(0, dot));
        at = at->find(key);
        if (at == nullptr) return {};
        out += out.empty() ? key : "." + key;
        path = dot == std::string_view::npos ? std::string_view() : path.substr(dot + 1);
    }
    return is_object(*at) ? std::string() : out;
}
void set_fields(const scene::Command& c, scene::LocalId id, const std::string& type, const Value& now, std::vector<std::string>& paths) {
    for (const scene::Command& part : c.batch) set_fields(part, id, type, now, paths);
    if (c.type != scene::CommandType::SetProperty || c.target != id || !c.name.starts_with(type + "/")) return;
    if (std::string path = whole_value(now, std::string_view(c.name).substr(type.size() + 1)); !path.empty()) add_path(paths, std::move(path));
}

bool field_meets(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty() || a == b) return true;
    return a.size() < b.size() ? b.starts_with(a) && b[a.size()] == '.' : a.starts_with(b) && a[b.size()] == '.';
}
// What places a root on the Earth: a place there is its WorldPosition and the Transform that follows from it.
bool is_place(const Session::PlayValue& v) { return v.type == "WorldPosition" || (v.type == "Transform" && (v.field == "position" || v.field == "rotation")); }
bool is_placement(std::string_view type) { return type == "Transform" || type == "AffineTransform" || type == "WorldPosition"; }

std::string value_name(const scene::Document& doc, const Session::PlayValue& v) {
    const scene::Entity* e = v.id.valid() ? doc.find(v.id) : nullptr;
    std::string out = e != nullptr ? e->name + " " : std::string();
    if (v.type.empty()) return out + "name";
    return out + v.type + (v.field.empty() ? std::string() : "/" + v.field);
}
std::string short_text(const Value& value) {
    std::string text = value.type() == core::json::Type::String ? value.as_string() : core::json::write_line(value);
    constexpr std::size_t kLongest = 60;
    if (text.size() <= kLongest) return text;
    std::size_t end = kLongest;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) --end;
    return text.substr(0, end) + "...";
}

// A value that names an object the scene does not have; empty when all of them are there.
std::string names_missing(const scene::Document& doc, const Session::PlayValue& at, Value value) {
    const schema::Type* st = schema::find_type(at.type);
    if (st == nullptr) return {};
    std::string missing;
    const auto look = [&](std::string_view, Value& cell) {
        if (cell.type() != core::json::Type::String || cell.as_string().empty() || !missing.empty()) return;
        const scene::LocalId id = scene::LocalId::parse(cell.as_string());
        if (std::uint64_t stable = 0; !scene::parse_stable_ref(cell.as_string(), stable) && (!id.valid() || doc.find(id) == nullptr)) missing = cell.as_string();
    };
    if (at.field.empty()) scene::visit_entity_refs(*st, value, look);
    else scene::visit_override_entity_refs(*st, at.field, value, look);
    return missing.empty() ? std::string() : "it names an object that is only in this Play (" + missing + ")";
}

// The commands that give one object's component, or the scene's, the kept values: an instance takes overrides, its prefab stays.
std::string write_commands(const Session& s, const scene::Document& doc, scene::LocalId id, const std::string& type,
                           const std::vector<std::pair<std::string, Value>>& fields, std::vector<scene::Command>& out) {
    if (!id.valid()) {
        const auto stands = doc.singletons().find(type);
        Value whole = stands != doc.singletons().end() ? stands->second : Value(Object{});
        if (const schema::Type* st = schema::find_type(type)) schema::migrate_in_place(*st, whole);
        for (const auto& [field, value] : fields) put_value(whole, field, value);
        out.push_back(scene::cmd_set_singleton(type, std::move(whole)));
        return {};
    }
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return "the scene does not have it any more";
    if (type.empty()) { out.push_back(scene::cmd_rename(id, fields.front().second.as_string())); return {}; }
    if (fields.front().first.empty()) { out.push_back(scene::cmd_set_component(id, type, fields.front().second)); return {}; }
    if (e->prefab != nullptr && !e->components.contains(type)) {
        if (is_placement(type)) {
            Value whole = scene_value(s, doc, id, type);
            // the prefab's unknown fields go along: the instance's own component takes the place of the prefab's
            const std::map<std::string, Value> all = prefab_effective_root_components(s, *e);
            const schema::Type* st = schema::find_type(type);
            if (const auto held = all.find(type); held != all.end() && st != nullptr) (void)schema::carry_unknown(*st, held->second, whole);
            for (const auto& [field, value] : fields) put_value(whole, field, value);
            if (type == "Transform") append_transform(out, *e, std::move(whole));
            else out.push_back(scene::cmd_set_component(id, type, std::move(whole)));
            return {};
        }
        for (const auto& [field, value] : fields) {
            std::string error;
            if (!prefab_property_commands(s, *e, type, field, value, out, error)) out.push_back(scene::cmd_set_override(id, type + "/" + field, value));
            if (!error.empty()) return error;
        }
        return {};
    }
    for (const auto& [field, value] : fields) out.push_back(scene::cmd_set_property(id, type, field, value));
    return {};
}

// The commands with the values as the document has them now that they are applied: they go in unread, whatever types are registered by then.
std::vector<scene::Command> as_they_read(const scene::Document& doc, const std::vector<scene::Command>& applied) {
    using Kind = scene::CommandType;
    std::vector<scene::Command> out;
    std::vector<std::pair<scene::LocalId, std::string>> done;
    for (const scene::Command& c : applied) {
        const scene::Entity* const e = c.target.valid() ? doc.find(c.target) : nullptr;
        if (e != nullptr && (c.type == Kind::SetProperty || c.type == Kind::SetComponent)) {
            const std::pair<scene::LocalId, std::string> one{c.target, c.name.substr(0, c.name.find('/'))};
            if (std::ranges::find(done, one) != done.end()) continue;
            done.push_back(one);
            out.push_back(scene::cmd_set_component(c.target, one.second, e->components.at(one.second)));
            out.back().as_is = true;
        } else if (e != nullptr && e->prefab != nullptr && c.type == Kind::SetOverride) {
            const auto it = std::ranges::find_if(e->prefab->overrides, [&](const scene::Override& o) { return o.path == c.name; });
            out.push_back(it != e->prefab->overrides.end() ? scene::cmd_put_override(c.target, c.name, it->value) : c);
        } else {
            out.push_back(c);
        }
    }
    return out;
}
}  // namespace

void Session::begin_play_changes() {
    const OpenDocument* d = active();
    play_opened_ = d != nullptr ? d->opened : 0;
    play_new_ = play_doc_ != nullptr ? play_doc_->next_id() : scene::LocalId{};
    if (origin_ != nullptr && origin_->valid()) play_frame_ = origin_->frame();
}

OpenDocument* Session::play_scene() {
    const auto it = std::ranges::find_if(documents_, [this](const auto& d) { return d->opened == play_opened_; });
    return it != documents_.end() ? it->get() : nullptr;
}

Session::PlayBefore Session::play_values_of(const scene::Command& command) const {
    using Kind = scene::CommandType;
    PlayBefore out;
    const auto add = [&](scene::LocalId id, const std::string& type) { if (!out.contains({id, type})) out.emplace(std::pair{id, type}, played_value(*play_doc_, id, type)); };
    const auto visit = [&](auto& self, const scene::Command& c) -> void {
        for (const scene::Command& part : c.batch) self(self, part);
        if (c.type == Kind::SetProperty || c.type == Kind::SetComponent || c.type == Kind::RemoveComponent) add(c.target, c.name.substr(0, c.name.find('/')));
        else if (c.type == Kind::SetSingleton || c.type == Kind::RemoveSingleton) add({}, c.name);
        else if (c.type == Kind::Rename) add(c.target, {});
    };
    visit(visit, command);
    return out;
}

void Session::note_play_changes(const PlayBefore& before, const scene::Command& command, PlayTouched& touched) {
    const OpenDocument* const scene = play_scene();
    if (scene == nullptr) return;
    const auto put = [&](PlayValue at, std::optional<Value> value) {
        const auto it = play_changes_.find(at);
        if (!value && it == play_changes_.end()) return;
        touched.try_emplace(at, it != play_changes_.end() ? std::optional<PlayChange>(it->second) : std::nullopt);
        if (!value) play_changes_.erase(it);
        else if (it != play_changes_.end()) it->second.value = std::move(*value);
        else play_changes_.emplace(std::move(at), PlayChange{std::move(*value), side_});
    };
    for (const auto& [at, was] : before) {
        const auto& [id, type] = at;
        const scene::Entity* const there = id.valid() ? scene->doc->find(id) : nullptr;
        if (id.valid() && there == nullptr) continue;  // made in this Play, or a part of a prefab instance
        const Value base = scene_value(*this, *scene->doc, id, type), now = played_value(*play_doc_, id, type);
        if (type.empty()) { put({id, {}, std::string(kNameField)}, same(now, base) ? std::nullopt : std::optional<Value>(now)); continue; }
        if (now.is_null()) {  // the component is gone, and its values with it
            std::vector<PlayValue> gone;
            for (auto it = play_changes_.lower_bound({id, type, {}}); it != play_changes_.end() && it->first.id == id && it->first.type == type; ++it) gone.push_back(it->first);
            for (PlayValue& v : gone) put(std::move(v), std::nullopt);
            continue;
        }
        if (base.is_null()) { put({id, type, {}}, now); continue; }
        std::vector<std::string> paths;
        differing(was.is_null() ? base : was, now, {}, paths);
        set_fields(command, id, type, now, paths);
        // a root the floating origin carries along stands in the play's frame, and in the scene in the one the play began with
        const bool carried = type == "Transform" && there != nullptr && !there->parent.valid() && origin_ != nullptr && origin_->valid() &&
                             scene_value(*this, *scene->doc, id, "WorldPosition").is_null() && played_value(*play_doc_, id, "WorldPosition").is_null();
        for (const std::string& path : paths) {
            const Value* given = value_at(now, path);
            if (given == nullptr) continue;
            Value value = *given;
            if (carried && value.type() == core::json::Type::Array && (path == "position" || path == "rotation")) {
                const g::LocalFrame frame = origin_->frame();
                const Array& n = value.as_array();
                const auto number = [](double v) { return Value(static_cast<double>(static_cast<float>(v))); };
                const bool moved = frame.origin.x != play_frame_.origin.x || frame.origin.y != play_frame_.origin.y || frame.origin.z != play_frame_.origin.z;
                if (moved && path == "position" && n.size() == 3) {
                    const core::Vec3d p = g::transfer(frame, play_frame_, {n[0].as_double(), n[1].as_double(), n[2].as_double()});
                    value = Value(Array{number(p.x), number(p.y), number(p.z)});
                } else if (moved && path == "rotation" && n.size() == 4) {
                    const core::Quatd q = g::normalize(g::mul(g::transfer_rotation(frame, play_frame_), core::Quatd{n[0].as_double(), n[1].as_double(), n[2].as_double(), n[3].as_double()}));
                    value = Value(Array{number(q.x), number(q.y), number(q.z), number(q.w)});
                }
            }
            const Value* stands = value_at(base, path);
            const bool back = stands != nullptr && same(*stands, value);
            put({id, type, path}, back ? std::nullopt : std::optional<Value>(std::move(value)));
        }
    }
}

void Session::swap_play_changes(PlayTouched& values) {
    for (auto& [at, other] : values) {
        const auto it = play_changes_.find(at);
        std::optional<PlayChange> now;
        if (it != play_changes_.end()) now = std::move(it->second);
        if (!other) { if (it != play_changes_.end()) play_changes_.erase(it); }
        else {
            // the mark is on the value's place, not on one of the numbers it had
            if (now) { other->keep = now->keep; other->side = now->side; }
            play_changes_.insert_or_assign(at, std::move(*other));
        }
        other = std::move(now);
    }
}

Session::PlayMarks Session::play_marks(scene::LocalId id, std::string_view type, std::string_view field) const {
    PlayMarks out;
    if (play_changes_.empty()) return out;
    for (auto it = play_changes_.lower_bound({id, std::string(type), {}}); it != play_changes_.end() && it->first.id == id && it->first.type == type; ++it) {
        if (!field_meets(it->first.field, field)) continue;
        ++out.changed;
        if (it->second.keep) ++out.kept;
        out.value = out.changed == 1 ? short_text(it->second.value) : std::string();
    }
    return out;
}

std::size_t Session::play_kept() const noexcept { return static_cast<std::size_t>(std::ranges::count_if(play_changes_, [](const auto& c) { return c.second.keep; })); }

std::string Session::play_keep_refusal(scene::LocalId id) {
    if (!playing()) return "not playing";
    if (play_doc_ == nullptr) return "this Play takes no edits, so nothing of it can be kept";
    const OpenDocument* const scene = play_scene();
    if (scene == nullptr) return "the scene of this Play is closed";
    if (!id.valid() || scene->doc->find(id) != nullptr) return {};
    const scene::Entity* const e = play_doc_->find(id);
    if (e == nullptr) return "no object " + id.str() + " in " + scene->name + (play_streamed_.empty() ? std::string() : ": objects of a chunk take no edits in Play");
    for (const scene::Entity* up = e; id.value < play_new_.value && up != nullptr && up->parent.valid();) {
        up = play_doc_->find(up->parent);
        const scene::Entity* const there = up != nullptr ? scene->doc->find(up->id) : nullptr;
        if (there != nullptr) return e->name + " is a part of the prefab instance " + there->name + ": change it in the prefab, or in Edit Mode";
    }
    return e->name + " was made in this Play: Stop takes it away";
}

Session::PlayKeep Session::keep_play_values(scene::LocalId id, const std::optional<std::string>& type, std::string_view field, bool keep) {
    PlayKeep out;
    const OpenDocument* const scene = play_scene();
    if (scene == nullptr) return out;
    const auto first = play_changes_.lower_bound({id, {}, {}});
    const auto last = std::find_if(first, play_changes_.end(), [&](const auto& c) { return c.first.id != id; });
    const auto meant = [&](const PlayValue& v) { return (!type || v.type == *type) && field_meets(v.field, field); };
    const bool on_earth = std::any_of(first, last, [](const auto& c) { return c.first.type == "WorldPosition"; });
    const bool place = on_earth && std::any_of(first, last, [&](const auto& c) { return is_place(c.first) && meant(c.first); });
    for (auto it = first; it != last; ++it) {
        if (!meant(it->first) && !(place && is_place(it->first))) continue;
        if (keep) if (const std::string why = names_missing(*scene->doc, it->first, it->second.value); !why.empty()) { out.refused.push_back(value_name(*scene->doc, it->first) + ": " + why); continue; }
        it->second.keep = keep;
        it->second.side = side_;
        ++out.values;
    }
    if (out.values != 0) touch("play-edit");
    return out;
}

// The step Stop writes, made while the game's own types can still be read. Each object's part is tried on the scene and taken back,
// so that one refused value costs no other.
Session::KeptStep Session::prepare_kept_values() {
    KeptStep out;
    std::erase_if(play_changes_, [](const auto& c) { return !c.second.keep; });
    if (play_changes_.empty() || closing_project_) return out;
    const OpenDocument* const scene = play_scene();
    out.side = play_changes_.begin()->second.side;
    for (auto it = play_changes_.begin(); it != play_changes_.end();) {
        const scene::LocalId id = it->first.id;
        const std::string type = it->first.type;
        const bool on_earth = type == "Transform" && id.valid() && std::ranges::any_of(play_changes_, [&](const auto& c) { return c.first.id == id && c.first.type == "WorldPosition"; });
        KeptPart part{scene != nullptr ? value_name(*scene->doc, it->first) : type};
        std::vector<std::pair<std::string, Value>> fields;
        for (; it != play_changes_.end() && it->first.id == id && it->first.type == type; ++it) {
            ++part.values;
            out.side = std::min(out.side, it->second.side);  // the person's own when one of the marks is theirs
            if (scene != nullptr && part.error.empty()) part.error = names_missing(*scene->doc, it->first, it->second.value);
            if (!on_earth || !is_place(it->first)) fields.emplace_back(it->first.field, it->second.value);
        }
        if (part.values > 1) part.name = part.name.substr(0, part.name.rfind('/'));
        if (scene == nullptr) part.error = "its scene is closed";
        if (part.error.empty() && !fields.empty()) part.error = write_commands(*this, *scene->doc, id, type, fields, part.commands);
        if (part.error.empty() && !part.commands.empty()) {
            const scene::Result tried = scene::apply(*scene->doc, scene::cmd_batch(part.commands));
            if (tried.ok) part.commands = as_they_read(*scene->doc, part.commands);
            else part.error = tried.reason;
            if (tried.ok || tried.partial) (void)scene::apply(*scene->doc, tried.inverse);
        }
        out.parts.push_back(std::move(part));
    }
    return out;
}

// After the play's own world is gone: one step of the scene, and nothing at all when no value is marked.
void Session::write_kept_values(KeptStep step) {
    kept_values_ = {};
    play_changes_.clear();
    if (step.parts.empty()) return;
    OpenDocument* const scene = play_scene();
    std::vector<scene::Command> all;
    for (KeptPart& part : step.parts) if (part.error.empty()) all.insert(all.end(), std::make_move_iterator(part.commands.begin()), std::make_move_iterator(part.commands.end()));
    if (scene != nullptr && !all.empty()) {
        const SelectionMark shown = selection_mark();
        if (active_ != scene->name) set_active(scene->name);
        step.side.swap(side_);
        const scene::Result r = apply(scene::cmd_batch(std::move(all)));
        step.side.swap(side_);
        if (!r.ok) for (KeptPart& part : step.parts) if (part.error.empty()) part.error = r.reason;
        if (active_ != shown.document && document(shown.document) != nullptr) {
            set_active(shown.document);
            select(shown.ids, shown.primary);
        }
    }
    std::size_t wanted = 0;
    for (const KeptPart& part : step.parts) {
        wanted += part.values;
        if (part.error.empty()) kept_values_.values += part.values;
        else kept_values_.lost.push_back(part.name + ": " + part.error);
    }
    const auto values = [](std::size_t n) { return std::to_string(n) + (n == 1 ? " value" : " values"); };
    const std::size_t kept = kept_values_.values;
    const std::string into = scene != nullptr ? " in " + scene->name : std::string();
    if (kept_values_.lost.empty()) {
        kept_values_.said = values(kept) + (kept == 1 ? " changed in Play is kept" : " changed in Play are kept") + into + ": Undo takes " + (kept == 1 ? "it" : "them") + " back";
        return;
    }
    constexpr std::size_t kNamed = 3;
    kept_values_.said = std::to_string(kept) + " of " + values(wanted) + " changed in Play are kept" + into + ". Not kept: ";
    for (std::size_t i = 0; i < std::min(kNamed, kept_values_.lost.size()); ++i) kept_values_.said += (i == 0 ? "" : "; ") + kept_values_.lost[i];
    if (kept_values_.lost.size() > kNamed) kept_values_.said += " and " + std::to_string(kept_values_.lost.size() - kNamed) + " more";
}

namespace {
std::vector<scene::LocalId> named_objects(Session& s, const CommandArgs& a, std::string& error) {
    std::vector<scene::LocalId> out;
    const auto add = [&](const std::string& text) {
        const scene::LocalId id = scene::LocalId::parse(text);
        if (!id.valid()) error = "no object id: " + text;
        else if (std::ranges::find(out, id) == out.end()) out.push_back(id);
    };
    if (const Value* ids = a.get("ids"); ids != nullptr && ids->type() == core::json::Type::Array) {
        for (const Value& v : ids->as_array()) add(v.type() == core::json::Type::String ? v.as_string() : std::string());
        return out;
    }
    if (!a.str("id").empty()) { add(a.str("id")); return out; }
    return s.selection();
}

CommandResult play_keep(Session& s, const CommandArgs& a) {
    std::string error;
    std::vector<scene::LocalId> ids = a.flag("scene_values") ? std::vector<scene::LocalId>{} : named_objects(s, a, error);
    if (!error.empty()) return CommandResult::fail(error);
    if (ids.empty()) ids.push_back({});  // the scene itself
    const std::string field = a.str("field");
    std::optional<std::string> type;
    if (a.get("type") != nullptr) type = a.str("type");
    else if (field == kNameField) type.emplace();
    else if (!field.empty()) return CommandResult::fail("field needs the type of its component");
    const bool keep = a.flag("on", true);
    std::size_t values = 0;
    std::vector<std::string> refused;
    for (const scene::LocalId id : ids) {
        if (std::string why = s.play_keep_refusal(id); !why.empty()) { refused.push_back(std::move(why)); continue; }
        Session::PlayKeep r = s.keep_play_values(id, type, field, keep);
        values += r.values;
        refused.insert(refused.end(), std::make_move_iterator(r.refused.begin()), std::make_move_iterator(r.refused.end()));
    }
    if (values == 0) {
        const std::string what = !type ? std::string("nothing") : type->empty() ? std::string("no name") : "no value of " + *type + (field.empty() ? std::string() : "/" + field);
        return CommandResult::fail(refused.empty() ? what + " was changed in this Play" : refused.front());
    }
    Object o{{"values", Value(static_cast<std::int64_t>(values))}, {"keep", Value(keep)}};
    if (!refused.empty()) { Array why; for (std::string& r : refused) why.emplace_back(std::move(r)); o.emplace_back("refused", Value(std::move(why))); }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult play_changes(Session& s, const CommandArgs&) {
    if (!s.playing()) return CommandResult::fail("not playing");
    const scene::Document* const doc = s.play_document();
    Array list;
    std::int64_t kept = 0;
    for (const auto& [at, change] : s.play_changes()) {
        Object o;
        if (at.id.valid()) o.emplace_back("id", Value(at.id.str()));
        if (const scene::Entity* e = doc != nullptr && at.id.valid() ? doc->find(at.id) : nullptr; e != nullptr) o.emplace_back("object", Value(e->name));
        if (!at.type.empty()) o.emplace_back("type", Value(at.type));
        if (!at.field.empty()) o.emplace_back("field", Value(at.field));
        o.emplace_back("value", change.value);
        o.emplace_back("keep", Value(change.keep));
        kept += change.keep ? 1 : 0;
        list.emplace_back(std::move(o));
    }
    return CommandResult::success(Value(Object{{"changed", Value(std::move(list))}, {"kept", Value(kept)}}));
}

constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kKeep[] = {
    {"id", "string", "the object (default: the selection; with nothing selected the scene itself)", false},
    {"ids", "array", "several objects", false},
    {"scene_values", "bool", "the scene's own values, as its Environment, whatever is selected", false},
    {"type", "string", "the component; without one every value changed on the object", false},
    {"field", "string", "a field of the component, or name for the object's name; without one every changed value of the component", false},
    {"on", "bool", "false takes the mark back (true by default)", false},
};
}  // namespace

JAGE_EDITOR_COMMAND("play.keep", "Keep After Stop", "Play", "", "marks values changed in this Play: Stop writes them into the scene as one undo step, on a prefab instance as overrides; what is not marked goes at Stop, and so does every object made in the Play", kKeep, &play_keep, true, true, true, None);
JAGE_EDITOR_COMMAND("play.changes", "Values Changed in Play", "Play", "", "the values this Play's edits changed, by object, component and field, with the value Stop would keep and whether it is marked by play.keep", kNone, &play_changes, true, true, false, None);

}  // namespace jage::editor
