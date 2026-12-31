#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include "jage/animation/avatar.hpp"
#include "jage/assets/assets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/graph.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/sequencer/document.hpp"

namespace jage::editor {

core::json::Value scene_view_transform(const Camera& camera);

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using Text = std::string_view;

const Value& field(const Value& object, Text name) {
    static const Value absent;
    const auto* v = object.find(name);
    return v ? *v : absent;
}

std::int64_t number(const Value& value) {
    if (value.type() == Type::Int && !value.is_unsigned_int() && value.as_int() >= 0) return value.as_int();
    if (value.type() == Type::Double && value.as_double() >= 0 && value.as_double() < static_cast<double>(kMaxWholeArg)
        && std::floor(value.as_double()) == value.as_double()) return value.as_int();
    return -1;
}

std::int64_t number(const CommandArgs& args, Text name) { return number(field(args.params, name)); }

Array& list(Value& item, Text key) {
    if (!item.find(key)) item.set(key, Array{});
    return item.find(key)->as_array();
}

void patch(Value& dst, const Value& src) {
    for (const auto& [key, value] : src.as_object()) {
        if (value.is_null()) dst.erase(key);
        else dst.set(key, value);
    }
}

auto named(Array& entries, Text name) {
    return std::ranges::find_if(entries, [name](const Value& v) { return field(v, "name").as_string() == name; });
}

std::string edit_binding(const CommandArgs& args, Text op, Value& root, const Value& value) {
    auto& entries = list(root, "bindings");
    if (op == "binding.add") entries.push_back(value);
    else {
        const auto it = named(entries, args.str("name"));
        if (it == entries.end()) return "Unknown sequence binding";
        if (op == "binding.remove") entries.erase(it);
        else patch(*it, value);
    }
    return {};
}

std::string move_track(Array& tracks, Value& track, std::int64_t index) {
    if (index < 0 || static_cast<std::size_t>(index) >= tracks.size()) return "Track index out of range";
    std::vector<Value*> order;
    for (auto& item : tracks) if (&item != &track) order.push_back(&item);
    std::stable_sort(order.begin(), order.end(), [](const Value* a, const Value* b) {
        const auto rank = [](const Value& v) { return v.find("order") ? number(field(v, "order")) : INT64_MAX; };
        return rank(*a) < rank(*b);
    });
    order.insert(order.begin() + static_cast<std::ptrdiff_t>(index), &track);
    std::int64_t position = 0;
    for (auto* item : order) item->set("order", position++);
    return {};
}

std::string edit_clip(const CommandArgs& args, Text op, Value& track, const Value& value) {
    auto& clips = list(track, field(track, "type").as_string() == "subtitle" ? "cues" : "clips");
    if (op == "clip.add") { clips.push_back(value); return {}; }
    const auto index = number(args, "index");
    if (index < 0 || static_cast<std::size_t>(index) >= clips.size()) return "Clip index out of range";
    const auto it = clips.begin() + static_cast<std::ptrdiff_t>(index);
    if (op == "clip.remove") clips.erase(it);
    else if (op == "clip.set") patch(*it, value);
    else {
        const auto time = number(args, "t");
        const auto start = number(field(*it, "start_ns"));
        if (start < 0 || time <= start || time >= number(field(*it, "end_ns"))) return "Split must be inside a bounded clip";
        Value right = *it;
        it->set("end_ns", time);
        right.set("start_ns", time);
        const auto type = field(track, "type").as_string();
        if (type == "animation" || type == "audio" || type == "sequence") {
            const auto offset = right.find("offset_ns") ? number(field(right, "offset_ns")) : 0;
            if (offset < 0 || offset > INT64_MAX - (time - start)) return "Invalid split offset";
            right.set("offset_ns", offset + (time - start));
        }
        clips.insert(it + 1, std::move(right));
    }
    return {};
}

const Value* captured(const scene::Entity& entity, Text path) {
    auto dot = path.find('.');
    if (dot == Text::npos) return nullptr;
    const auto it = entity.components.find(std::string(path.substr(0, dot)));
    if (it == entity.components.end()) return nullptr;
    const Value* value = &it->second;
    while (dot != Text::npos && value) {
        path.remove_prefix(dot + 1);
        dot = path.find('.');
        const auto name = path.substr(0, dot);
        if (value->type() != Type::Array) value = value->find(name);
        else {
            if (name.size() != 1) return nullptr;
            auto i = Text("xyzw").find(name);
            if (i == Text::npos) i = Text("rgba").find(name);
            if (i >= value->as_array().size()) return nullptr;
            value = &value->as_array()[i];
        }
    }
    return value;
}

std::string edit_keys(Session& s, const CommandArgs& args, Text op, Value& track, const Value& value) {
    const auto lane = args.str("lane", "keys");
    constexpr Text lanes[] = {"keys", "position", "rotation", "scale", "distance", "fov", "focus_distance", "roll"};
    if (std::ranges::find(lanes, lane) == std::end(lanes)) return "Unknown key lane";
    Value* owner = &track;
    if (args.get("clip")) {
        const auto index = number(args, "clip");
        auto& clips = list(track, "clips");
        if (index < 0 || static_cast<std::size_t>(index) >= clips.size()) return "Key clip index out of range";
        owner = &clips[static_cast<std::size_t>(index)];
    }
    auto& keys = list(*owner, lane);
    const auto time = number(args, "t");
    if (op == "key.remove") {
        if (time < 0 || !std::erase_if(keys, [time](const Value& key) { return number(field(key, "t")) == time; }))
            return "Key time not found";
        return {};
    }
    Array single;
    if (op == "key.capture") {
        const auto* entity = s.active()->doc->find(scene::LocalId::parse(args.str("id")));
        if (!entity || field(track, "type").as_string() != "property" || lane != "keys" || args.get("clip")) return "Capture needs an entity and a property track";
        const auto* v = captured(*entity, field(track, "path").as_string());
        if (!v) return "Cannot read the property on the selected entity";
        single.emplace_back(Object{{"t", time}, {"v", *v}});
    } else if (op == "key.set") single.push_back(value);
    const auto& input = op == "keys.set" ? field(args.params, "keys").as_array() : single;
    if (input.empty()) return "Expected one or more keys";
    static const Array none;
    const Array& removed = op == "keys.set" ? field(args.params, "remove").as_array() : none;
    for (const auto& gone : removed) {
        const auto at = number(gone);
        if (at < 0 || !std::erase_if(keys, [at](const Value& key) { return number(field(key, "t")) == at; })) return "Key time not found";
    }
    std::map<std::int64_t, std::size_t> slots;
    for (std::size_t i = 0; i < keys.size(); ++i) slots.emplace(number(field(keys[i], "t")), i);
    std::set<std::int64_t> seen;
    for (const auto& key : input) {
        const auto t = number(field(key, "t"));
        if (t < 0 || !seen.insert(t).second) return "Invalid or duplicate key time";
        const auto it = slots.find(t);
        if (it == slots.end()) keys.push_back(key);
        else keys[it->second] = key;
    }
    return {};
}

std::string edit_document(Session& s, const CommandArgs& a, Text op, Value& root, Value& result) {
    const auto& value = field(a.params, "value");
    if ((op == "set" || op.ends_with(".add") || (op.ends_with(".set") && op != "keys.set")) && value.type() != Type::Object)
        return "Expected an object in value";
    if (op == "set") {
        if (value.find("format") || value.find("version")) return "Sequence format and version are fixed";
        patch(root, value);
        return {};
    }
    if (op.starts_with("binding.")) return edit_binding(a, op, root, value);
    if (op.starts_with("marker.")) {
        auto& markers = list(root, "markers");
        if (op == "marker.add") markers.push_back(value);
        else {
            const auto index = number(a, "index");
            if (index < 0 || static_cast<std::size_t>(index) >= markers.size()) return "Marker index out of range";
            markers.erase(markers.begin() + static_cast<std::ptrdiff_t>(index));
        }
        return {};
    }
    auto& tracks = list(root, "tracks");
    if (op == "track.add") {
        auto id = number(field(value, "id"));
        if (!value.find("id")) {
            id = tracks.empty() ? 0 : number(field(tracks.back(), "id"));
            if (id == INT64_MAX) return "No free track id after the last track";
            ++id;
        }
        if (id <= 0) return "Expected a positive track id";
        tracks.push_back(value);
        tracks.back().set("id", id);
        result.set("track", id);
        return {};
    }
    const auto id = number(a, "track");
    const auto it = std::ranges::find_if(tracks, [id](const Value& v) { return number(field(v, "id")) == id; });
    if (id <= 0 || it == tracks.end()) return "Unknown track id";
    if (op == "track.remove") tracks.erase(it);
    else if (op == "track.move") return move_track(tracks, *it, number(a, "index"));
    else if (op == "track.set") {
        if (value.find("id")) return "Track ids are fixed";
        patch(*it, value);
    } else if (op.starts_with("clip.")) return edit_clip(a, op, *it, value);
    else if (auto issue = edit_keys(s, a, op, *it, value); !issue.empty() || op != "keys.set") return issue;
    else {
        const auto& lanes = field(a.params, "lanes").as_array();
        for (const auto& entry : lanes) {
            const CommandArgs lane{entry};
            const auto other = number(lane, "track");
            const auto found = std::ranges::find_if(tracks, [other](const Value& v) { return number(field(v, "id")) == other; });
            if (other <= 0 || found == tracks.end()) return "Unknown track id";
            if (auto lane_issue = edit_keys(s, lane, op, *found, value); !lane_issue.empty()) return lane_issue;
        }
    }
    return {};
}

std::string bind_scene(Session& s, const CommandArgs& a, Value& root, Text asset, bool shot,
                       scene::Command& command, Value& result, Value& resolved) {
    auto& doc = *s.active()->doc;
    const auto director = scene::LocalId::parse(a.str("director"));
    const auto* holder = doc.find(director);
    if (!holder || mark_of(s.edit_marks.locked, doc, director) != Mark::None) return "Expected an unlocked director entity";
    const auto name = a.str("name");
    if (name.empty()) return "Expected a binding name";
    auto& declarations = list(root, "bindings");
    const auto binding = named(declarations, name);
    if (binding != declarations.end() && field(*binding, "kind").as_string() != "scene") return "Expected a scene binding";
    const auto it = holder->components.find("SequenceDirector");
    Value component = it == holder->components.end() ? Value(Object{}) : it->second;
    const auto& current = field(component, "sequence").as_string();
    if (!current.empty() && current != asset) return "Director refers to a different sequence";
    component.set("sequence", asset);
    std::vector<scene::Command> batch;
    std::uint64_t stable = 0;
    if (shot) {
        if (binding != declarations.end()) return "Shot needs a new binding name";
        declarations.emplace_back(Object{{"name", name}, {"kind", "scene"}});
        auto& tracks = list(root, "tracks");
        const auto id = number(a, "track");
        if (id <= 0) return "Expected a positive camera track id";
        auto track = std::ranges::find_if(tracks, [id](const Value& v) { return number(field(v, "id")) == id; });
        if (track == tracks.end()) {
            tracks.emplace_back(Object{{"id", id}, {"type", "camera"}});
            track = tracks.end() - 1;
        }
        if (field(*track, "type").as_string() != "camera") return "Expected a camera track";
        list(*track, "clips").emplace_back(Object{{"camera", name}, {"start_ns", number(a, "t")}, {"end_ns", number(a, "end_ns")}});
        const auto created = a.get("new_id") ? scene::LocalId::parse(a.str("new_id")) : doc.next_id();
        if (!created.valid() || created != doc.next_id()) return "Unexpected camera entity id";
        if (a.get("new_stable")) {
            if (!scene::parse_stable_ref(a.str("new_stable"), stable)) return "Invalid camera stable id";
            const auto entities = doc.all();
            for (const auto entity : entities) if (doc.find(entity)->stable == stable) return "Camera stable id is already in use";
        } else stable = scene::random_stable_id();
        const auto view = a.get("view") ? *a.get("view") : scene_view_transform(s.camera);
        const auto& lens = field(view, "fov");
        if (!lens.is_number() || !(lens.as_double() > 0 && lens.as_double() < 180) ||
            field(view, "position").as_array().size() != 3 || field(view, "rotation").as_array().size() != 4) return "Invalid camera view";
        auto create = scene::cmd_create(name, {}, UINT32_MAX, created);
        create.stable = stable;
        batch.push_back(std::move(create));
        batch.push_back(scene::cmd_set_component(created, "Transform", Object{{"position", field(view, "position")}, {"rotation", field(view, "rotation")}}));
        batch.push_back(scene::cmd_set_component(created, "VirtualCamera", Object{{"fov", lens}}));
        result.set("created", created.str());
        resolved = a.params;
        resolved.set("new_id", created.str());
        resolved.set("new_stable", scene::stable_ref_text(stable));
        resolved.set("view", view);
    } else {
        const auto* entity = doc.find(scene::LocalId::parse(a.str("id")));
        if (!entity || binding == declarations.end()) return "Expected an existing entity and declared scene binding";
        stable = entity->stable;
    }
    auto& rows = list(component, "bindings");
    auto row = named(rows, name);
    if (row == rows.end()) {
        rows.emplace_back(Object{{"name", name}});
        row = rows.end() - 1;
    }
    row->set("entity", scene::stable_ref_text(stable));
    batch.push_back(scene::cmd_set_component(director, "SequenceDirector", std::move(component)));
    command = scene::cmd_batch(std::move(batch));
    return {};
}

bool pairs_sides(assets::Database& db, const scene::Document& scene, std::uint64_t stable) {
    for (const auto id : scene.all()) {
        const auto* entity = scene.find(id);
        if (!entity || entity->stable != stable) continue;
        const auto animator = entity->components.find("Animator");
        if (animator == entity->components.end()) return false;
        const auto record = db.lookup(assets::AssetId::parse(field(animator->second, "avatar").as_string()));
        std::string text, error;
        Value json;
        core::json::ParseError parse_error;
        animation::Avatar avatar;
        return record && platform::read_text(db.checked_file(record->path), text) && core::json::parse(text, json, parse_error) &&
               animation::avatar_from_json(json, avatar, error) && !animation::make_mirror(avatar, avatar.skeleton).empty();
    }
    return true;
}

void mirror_issues(Session& s, assets::Database& db, Text path, Text file, const Value& root, std::vector<std::string>& issues) {
    const auto* active = s.active();
    const auto* source = db.manifest().find_path(path);
    if (!active || !active->doc || !source) return;
    const auto asset = source->id.str();
    const auto& scene = *active->doc;
    const auto& tracks = field(root, "tracks").as_array();
    for (const auto& track : tracks) {
        const auto& clips = field(track, "clips").as_array();
        if (field(track, "type").as_string() != "animation" ||
            std::ranges::none_of(clips, [](const Value& clip) { return field(clip, "mirror").as_bool(); })) continue;
        const auto& target = field(track, "target").as_string();
        for (const auto id : scene.all()) {
            const auto* holder = scene.find(id);
            if (!holder) continue;
            const auto director = holder->components.find("SequenceDirector");
            if (director == holder->components.end() || field(director->second, "sequence").as_string() != asset) continue;
            const auto& rows = field(director->second, "bindings").as_array();
            for (const auto& row : rows) {
                std::uint64_t stable = 0;
                if (field(row, "name").as_string() != target || !scene::parse_stable_ref(field(row, "entity").as_string(), stable) ||
                    pairs_sides(db, scene, stable)) continue;
                issues.push_back(std::string(file) + ": track " + std::to_string(number(field(track, "id"))) + ": mirror needs an avatar that pairs left and right bones on " +
                                 holder->name + "'s binding " + target);
            }
        }
    }
}

CommandResult sequence_command(Session& s, const CommandArgs& a, Text op) {
    auto* db = s.assets();
    if (!db) return CommandResult::fail("Open a project with an assets folder");
    const auto path = a.str("path");
    constexpr Text suffix = ".sequence.json";
    std::string folded, error;
    if (!path.ends_with(suffix) || platform::file_name(path).size() <= suffix.size() ||
        !stays_below(path) || !platform::fold_relative(path, folded, error) || folded != path || db->package_asset(path))
        return CommandResult::fail("Expected a project .sequence.json path relative to assets");
    const auto file = db->checked_file(path);
    if (file.empty()) return CommandResult::fail("Invalid project sequence path");
    const auto resolve = [&](std::uint64_t id) {
        const auto record = db->lookup(assets::AssetId{id});
        const auto source = record ? db->checked_file(record->path) : std::string{};
        return platform::is_regular_file(source) ? source : std::string{};
    };
    sequencer::Document doc;
    std::optional<core::ContentHash> before;
    Value result(Object{{"path", path}});
    Value resolved;
    std::optional<scene::Command> joined;
    if (op == "new") {
        if (platform::exists(file)) return CommandResult::fail(path + " already exists");
        const auto duration = a.get("duration_ns") ? number(a, "duration_ns") : 0;
        const auto rate = a.get("frame_rate") ? number(a, "frame_rate") : 30;
        doc.root = Object{{"format", "jage-sequence"}, {"version", sequencer::kDocumentVersion},
                           {"duration_ns", duration}, {"frame_rate", rate}, {"tracks", Array{}}};
    } else {
        std::string raw;
        if (!sequencer::read_source(file, raw, error)) return CommandResult::fail(error);
        before = core::content_hash(raw);
        if (op == "undo" || op == "redo") {
            return graph::restore_file(s, a, op == "redo", path, *before, [result](Session& to) { to.touch("sequence"); return CommandResult::success(result); });
        }
        if (!sequencer::load_document(raw, file, doc, error, resolve)) return CommandResult::fail(error);
        if (op == "get" || op == "validate") {
            mirror_issues(s, *db, path, file, doc.root, doc.issues);
            if (op == "validate" && !doc.issues.empty()) return CommandResult::fail(doc.issues.front());
            Array issues;
            for (const auto& issue : doc.issues) issues.emplace_back(issue);
            result.set("issues", std::move(issues));
            result.set("can_undo", graph::available(s, false, path, *before));
            result.set("can_redo", graph::available(s, true, path, *before));
            if (op == "get") result.set("document", std::move(doc.root));
            return CommandResult::success(std::move(result));
        }
        if (op == "director.bind" || op == "shot.from_view") {
            const auto* source = db->manifest().find_path(path);
            if (!source || source->missing) return CommandResult::fail("Sequence is absent from the asset manifest");
            joined.emplace();
            error = bind_scene(s, a, doc.root, source->id.str(), op == "shot.from_view", *joined, result, resolved);
            if (!error.empty()) return CommandResult::fail(error);
            if (op == "director.bind") {
                const auto applied = s.apply(*joined);
                if (!applied.ok) return CommandResult::fail(applied.reason);
                return CommandResult::success(std::move(result));
            }
        } else if (const auto issue = edit_document(s, a, op, doc.root, result); !issue.empty()) return CommandResult::fail(issue);
    }
    sequencer::Document checked;
    if (!sequencer::load_document(sequencer::write_document(doc), file, checked, error, resolve)) return CommandResult::fail(error);
    const std::set<std::string> known(doc.issues.begin(), doc.issues.end());
    for (const auto& issue : checked.issues)
        if (!known.contains(issue)) return CommandResult::fail(issue);
    return graph::save(s, a, path, before, sequencer::write_document(checked), [result, resolved](Session& to) {
        to.touch("sequence");
        auto reply = CommandResult::success(result);
        reply.resolved = resolved;
        return reply;
    }, joined);
}

constexpr CommandParam kPath{"path", "string", "Project path below assets ending in .sequence.json", true};
constexpr CommandParam kValue{"value", "object", "Fields to add or change", true};
constexpr CommandParam kTrackId{"track", "number", "Positive track id", true};
constexpr CommandParam kIndexArg{"index", "number", "Zero-based position", true};
constexpr CommandParam kTime{"t", "number", "Playhead time in nanoseconds", true};
constexpr CommandParam kBindingName{"name", "string", "Binding name", true};
constexpr CommandParam kEntity{"id", "string", "Scene entity local id", true};
constexpr CommandParam kDirector{"director", "string", "Director entity local id", true};
constexpr CommandParam kLane{"lane", "string", "Key array, default keys"};
constexpr CommandParam kClip{"clip", "number", "Zero-based clip index for lens keys"};
constexpr CommandParam kFile[] = {kPath};
constexpr CommandParam kNew[] = {kPath, {"duration_ns", "number", "Duration in nanoseconds, default zero"}, {"frame_rate", "number", "Frames per second, default 30"}};
constexpr CommandParam kAdd[] = {kPath, kValue};
constexpr CommandParam kName[] = {kPath, kBindingName};
constexpr CommandParam kBinding[] = {kPath, kBindingName, kValue};
constexpr CommandParam kTrack[] = {kPath, kTrackId};
constexpr CommandParam kTrackSet[] = {kPath, kTrackId, kValue};
constexpr CommandParam kIndex[] = {kPath, kTrackId, kIndexArg};
constexpr CommandParam kClipSet[] = {kPath, kTrackId, kIndexArg, kValue};
constexpr CommandParam kSplit[] = {kPath, kTrackId, kIndexArg, kTime};
constexpr CommandParam kKeySet[] = {kPath, kTrackId, kLane, kClip, kValue};
constexpr CommandParam kKeyRemove[] = {kPath, kTrackId, kLane, kClip, kTime};
constexpr CommandParam kKeys[] = {kPath, kTrackId, kLane, kClip, {"keys", "array", "Keys with distinct times", true},
                                  {"remove", "array", "Key times removed before the keys are written"},
                                  {"lanes", "array", "More lanes in the same step, each with track, lane, clip, keys and remove"}};
constexpr CommandParam kMarker[] = {kPath, kIndexArg};
constexpr CommandParam kBind[] = {kPath, kDirector, kBindingName, kEntity};
constexpr CommandParam kCapture[] = {kPath, kTrackId, kEntity, kTime};
constexpr CommandParam kShot[] = {kPath, kDirector, kBindingName, kTrackId, kTime, {"end_ns", "number", "End of shot in nanoseconds", true},
                                   {"view", "object", "Recorded Scene view pose and fov"}, {"new_id", "string", "Recorded camera local id"},
                                   {"new_stable", "string", "Recorded camera stable id"}};

#define JAGE_SEQUENCE_EDIT(op, title, doc, fields, scene, record) \
    JAGE_EDITOR_COMMAND("sequence." op, title, "Sequencer", "", doc, fields, \
        +[](Session& s, const CommandArgs& a) { return sequence_command(s, a, op); }, true, scene, record, None)

JAGE_SEQUENCE_EDIT("new", "New Sequence", "Create an empty sequence under assets", kNew, false, true);
JAGE_SEQUENCE_EDIT("get", "Inspect Sequence", "Return the document, issues and undo availability", kFile, false, false);
JAGE_SEQUENCE_EDIT("set", "Edit Sequence", "Patch the document, using null to remove optional fields", kAdd, false, true);
JAGE_SEQUENCE_EDIT("binding.add", "Add Binding", "Declare a scene, runtime or spawn binding", kAdd, false, true);
JAGE_SEQUENCE_EDIT("binding.set", "Edit Binding", "Patch a named binding", kBinding, false, true);
JAGE_SEQUENCE_EDIT("binding.remove", "Remove Binding", "Remove an unused binding", kName, false, true);
JAGE_SEQUENCE_EDIT("track.add", "Add Track", "Add a track with an optional unique id and return its id", kAdd, false, true);
JAGE_SEQUENCE_EDIT("track.set", "Edit Track", "Patch a track without changing its id", kTrackSet, false, true);
JAGE_SEQUENCE_EDIT("track.remove", "Remove Track", "Remove a track by id", kTrack, false, true);
JAGE_SEQUENCE_EDIT("track.move", "Move Track", "Move a track in display order, preserving every id", kIndex, false, true);
JAGE_SEQUENCE_EDIT("clip.add", "Add Clip", "Insert a clip or subtitle cue by start time", kTrackSet, false, true);
JAGE_SEQUENCE_EDIT("clip.set", "Edit Clip", "Patch an indexed clip or cue", kClipSet, false, true);
JAGE_SEQUENCE_EDIT("clip.remove", "Remove Clip", "Remove one indexed clip or cue", kIndex, false, true);
JAGE_SEQUENCE_EDIT("clip.split", "Split Clip", "Split a bounded clip or cue at an interior time", kSplit, false, true);
JAGE_SEQUENCE_EDIT("key.set", "Set Key", "Insert or replace a key by time", kKeySet, false, true);
JAGE_SEQUENCE_EDIT("key.remove", "Remove Key", "Remove the key at an exact time", kKeyRemove, false, true);
JAGE_SEQUENCE_EDIT("keys.set", "Set Keys", "Remove, insert or replace keys of one or more lanes in one undo step", kKeys, false, true);
JAGE_SEQUENCE_EDIT("marker.add", "Add Marker", "Add a named marker at a time", kAdd, false, true);
JAGE_SEQUENCE_EDIT("marker.remove", "Remove Marker", "Remove one indexed marker", kMarker, false, true);
JAGE_SEQUENCE_EDIT("validate", "Validate Sequence", "Check the document and its referenced assets", kFile, false, false);
JAGE_SEQUENCE_EDIT("undo", "Undo Sequence Edit", "Undo the last edit to this sequence if its bytes still match", kFile, false, true);
JAGE_SEQUENCE_EDIT("redo", "Redo Sequence Edit", "Reapply the undone edit if the sequence still matches", kFile, false, true);
JAGE_SEQUENCE_EDIT("director.bind", "Bind Director", "Connect a scene binding to an entity by stable id in one scene edit", kBind, true, true);
JAGE_SEQUENCE_EDIT("key.capture", "Capture Key", "Read an entity property into a key on a property track", kCapture, true, true);
JAGE_SEQUENCE_EDIT("shot.from_view", "Create Shot from View", "Add a camera, director binding and shot together from the Scene view", kShot, true, true);
#undef JAGE_SEQUENCE_EDIT

}  // namespace

void link_sequence_editor_commands() noexcept {}

}  // namespace jage::editor
