#include "jage/sequencer/document.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/scene/project.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/tween/ease.hpp"

namespace jage::sequencer {
namespace {

using core::json::Type;
using core::json::Value;
using Names = std::set<std::string, std::less<>>;
using Text = std::string_view;

const Value& get(const Value& object, Text name) {
    static const Value absent;
    const auto* v = object.find(name);
    return v ? *v : absent;
}

Text field(const Value& object, Text name) { return get(object, name).as_string(); }

bool integer(const Value& v, std::int64_t low, std::int64_t high = INT64_MAX) {
    return v.type() == Type::Int && !v.is_unsigned_int() && v.as_int() >= low && v.as_int() <= high;
}

bool choice(const Value& object, Text name, std::initializer_list<Text> values) {
    if (!object.find(name)) return true;
    return std::ranges::find(values, field(object, name)) != values.end();
}

bool ease(const Value& v) {
    tween::Ease parsed{};
    return !v.find("ease") || tween::parse_ease(field(v, "ease"), parsed);
}

void order(Value& object, Text array, Text key) {
    auto* items = object.find(array);
    if (!items || items->type() != Type::Array) return;
    std::stable_sort(items->as_array().begin(), items->as_array().end(), [key](const auto& a, const auto& b) {
        return get(a, key).as_int() < get(b, key).as_int();
    });
}

bool canonical(Value& root) {
    std::vector<Value*> work{&root};
    while (!work.empty()) {
        auto& node = *work.back();
        work.pop_back();
        if (node.type() == Type::Array) {
            for (auto& item : node.as_array()) work.push_back(&item);
        } else if (node.type() == Type::Object) {
            auto& members = node.as_object();
            const auto rank = [](Text name) { return name == "format" ? 0 : name == "version" ? 1 : 2; };
            std::ranges::sort(members, [&](const auto& a, const auto& b) {
                return rank(a.first) == rank(b.first) ? a.first < b.first : rank(a.first) < rank(b.first);
            });
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (i && members[i - 1].first == members[i].first) return false;
                work.push_back(&members[i].second);
            }
        }
    }
    order(root, "markers", "t");
    order(root, "tracks", "id");
    if (auto* tracks = root.find("tracks"); tracks && tracks->type() == Type::Array) {
        for (auto& track : tracks->as_array()) {
            order(track, "keys", "t");
            order(track, "clips", "start_ns");
            order(track, "cues", "start_ns");
            for (Text lane : {"fov", "focus_distance", "roll", "distance", "position", "rotation", "scale"}) {
                order(track, lane, "t");
                if (auto* clips = track.find("clips"); clips && clips->type() == Type::Array)
                    for (auto& clip : clips->as_array()) order(clip, lane, "t");
            }
        }
    }
    return true;
}

std::string upgrade(Value& root) {
    if (field(root, "format") != "jage-sequence") return "expected format jage-sequence";
    const auto& version = get(root, "version");
    if (!integer(version, 1)) return "invalid sequence version";
    if (std::string newer; jage::core::newer_format(root, "jage-sequence", newer)) return newer;
    using Step = bool (*)(Value&);
    static constexpr std::array<Step, kDocumentVersion - 1> steps{};
    for (auto n = version.as_int(); n < kDocumentVersion; ++n) {
        if (!steps[static_cast<std::size_t>(n - 1)](root)) return "migration failed at version " + std::to_string(n);
        root.set("version", n + 1);
    }
    return {};
}

std::string header(const Value& root) {
    if (!integer(get(root, "duration_ns"), 0)) return "expected nonnegative duration_ns";
    if (!integer(get(root, "frame_rate"), 1, 1000000000)) return "expected a positive frame_rate up to one frame per ns";
    if (!choice(root, "clock", {"simulation", "presentation"}) || !choice(root, "time", {"scaled", "unscaled", "audio"}) ||
        !choice(root, "hold_frame", {"gameplay", "black"})) return "invalid clock, time or hold_frame";
    if (get(root, "tracks").type() != Type::Array) return "expected tracks array";
    for (Text name : {"bindings", "markers"})
        if (root.find(name) && get(root, name).type() != Type::Array) return "expected array for " + std::string(name);
    for (Text name : {"letterbox", "camera"}) {
        const auto* settings = root.find(name);
        if (!settings) continue;
        if (settings->type() != Type::Object) return "expected object for " + std::string(name);
        if (name == "letterbox" && !(get(*settings, "aspect").as_double() > 0)) return "expected positive letterbox aspect";
        if (!ease(*settings) || !choice(*settings, "listener", {"camera", "gameplay"})) return "invalid camera ease or listener";
        for (Text duration : {"fade_in_ns", "fade_out_ns", "blend_in_ns", "blend_out_ns", "skip_blend_ns"})
            if (settings->find(duration) && !integer(get(*settings, duration), 0)) return "invalid " + std::string(duration);
    }
    const auto& markers = get(root, "markers").as_array();
    for (const auto& marker : markers)
        if (!integer(get(marker, "t"), 0, get(root, "duration_ns").as_int()) || field(marker, "name").empty()) return "invalid marker";
    return {};
}

std::size_t lanes(const Value& v) {
    if (v.is_number()) return 1;
    const auto& array = v.as_array();
    if (array.size() > 4 || !std::ranges::all_of(array, [](const Value& n) { return n.is_number(); })) return 0;
    return array.size();
}

std::string keys(const Value& array, std::int64_t duration) {
    if (array.type() != Type::Array) return "expected a key array";
    std::int64_t last = -1;
    std::size_t arity = 0;
    for (const auto& key : array.as_array()) {
        const auto& t = get(key, "t");
        const auto& value = get(key, "v");
        const auto n = value.type() == Type::Bool ? 5u : lanes(value);
        if (!integer(t, 0, duration) || t.as_int() <= last || !ease(key) || !n || (arity && n != arity) ||
            (key.find("step") && get(key, "step").type() != Type::Bool)) return "bad key after time " + std::to_string(last);
        for (Text slope : {"in_slope", "out_slope"})
            if (key.find(slope) && lanes(get(key, slope)) != n) return "bad key slope at " + std::to_string(t.as_int());
        last = t.as_int();
        arity = n;
    }
    return {};
}

std::string check_lanes(const Value& object, std::int64_t duration) {
    for (Text lane : {"keys", "fov", "focus_distance", "roll", "distance", "position", "rotation", "scale"}) {
        if (const auto* a = object.find(lane)) {
            const auto issue = keys(*a, duration);
            if (!issue.empty()) return std::string(lane) + ": " + issue;
        }
    }
    return {};
}

std::string migrate_args(Value& clip) {
    if (!clip.find("args_type")) return {};
    const schema::ReadScope scope("sequencer");
    const auto* type = schema::find_type(field(clip, "args_type"));
    auto* args = clip.find("args");
    if (!type || !args || args->type() != Type::Object) return "unknown action parameter schema or missing args";
    const auto& stamp = get(*args, "$v");
    if (args->find("$v") && !integer(stamp, 1, type->version)) return "invalid parameter version";
    const auto version = args->find("$v") ? static_cast<std::uint32_t>(stamp.as_int()) : 1u;
    std::string error;
    if (!schema::migrate_fields(*type, *args, version, error)) return error;
    if (type->version > 1) args->set("$v", static_cast<std::int64_t>(type->version));
    return {};
}

std::string migrate_path(Value& track, Text path, std::size_t dot) {
    if (!track.find("path_version")) return {};
    const schema::ReadScope scope("sequencer");
    const auto* type = schema::find_type(path.substr(0, dot));
    const auto& stamp = get(track, "path_version");
    if (!type || !integer(stamp, 1, type->version)) return "invalid path_version or unknown component";
    const auto version = static_cast<std::uint32_t>(stamp.as_int());
    if (version == type->version) return {};
    const auto sub = path.find('.', dot + 1);
    const std::string old(path.substr(dot + 1, sub - dot - 1));
    std::string name;
    Value filled{core::json::Object{}};  // what the steps give a component that names nothing: other fields' older defaults
    if (std::string error; !schema::migrate_fields(*type, filled, version, error)) return error;
    auto upgrade_key = [&](Value& value) -> std::string {
        Value fields(core::json::Object{{old, value}});
        std::string error;
        if (!schema::migrate_fields(*type, fields, version, error)) return error;
        if (fields.type() == Type::Object)
            std::erase_if(fields.as_object(), [&](const auto& f) {
                const Value* same = f.first != old ? filled.find(f.first) : nullptr;
                return same != nullptr && core::json::write_line(*same) == core::json::write_line(f.second);
            });
        if (fields.type() != Type::Object || fields.as_object().size() != 1) return "ambiguous field migration";
        const auto& [key, result] = fields.as_object().front();
        if (!name.empty() && name != key) return "inconsistent field migration";
        name = key;
        value = result;
        return {};
    };
    if (auto* list = track.find("keys"); list && list->type() == Type::Array) {
        for (auto& key : list->as_array()) {
            auto* v = key.find("v");
            if (!v) return "missing key value";
            if (const auto issue = upgrade_key(*v); !issue.empty()) return issue;
        }
    }
    if (name.empty()) {
        Value empty;
        if (const auto issue = upgrade_key(empty); !issue.empty()) return issue;
    }
    const std::string suffix = sub == Text::npos ? std::string{} : std::string(path.substr(sub));
    track.set("path", std::string(path.substr(0, dot + 1)) + name + suffix);
    track.set("path_version", static_cast<std::int64_t>(type->version));
    return {};
}

struct Reader {
    const ResolveAsset& resolve;
    Names active;
    std::map<std::pair<std::string, unsigned>, Names> checked;
    std::size_t remaining = kMaxDocumentBytes * 4;

    std::string parse(Text bytes, Text file, unsigned depth, Document& doc);
    std::string track(Value& item, const Names& bindings, const Names& missing, std::int64_t duration, unsigned depth);
    std::string clip(Value& item, Text type, const Names& bindings, const Names& missing, std::int64_t duration, unsigned depth);
    std::string asset(Value& item, Text key, unsigned depth, const Names& bindings);
};

std::string Reader::asset(Value& item, Text key, unsigned depth, const Names& bindings) {
    const auto id = assets::AssetId::parse(field(item, key));
    if (!id.valid()) return "expected a nonzero asset id for " + std::string(key);
    item.set(key, id.str());
    if (!resolve) return {};
    const auto path = resolve(id.value);
    if (path.empty()) return "missing " + std::string(key) + " asset " + id.str();
    if (key == "prefab") {
        std::string name, error;
        if (!read_prefab(path, name, error)) return error;
        return {};
    }
    if (key != "sequence") return {};
    if (!path.ends_with(".sequence.json")) return path + ": not a sequence";
    if (active.contains(path)) return "sequence cycle at " + path;
    if (depth >= kMaxSequenceDepth) return "sequence depth exceeds 8 at " + path;
    const auto [it, first] = checked.try_emplace({path, depth});
    if (first) {
        std::string text, error;
        Document child;
        if (!read_source(path, text, error)) { checked.erase(it); return error; }
        error = parse(text, path, depth + 1, child);
        if (!error.empty() || !child.issues.empty()) {
            checked.erase(it);
            return error.empty() ? child.issues.front() : error;
        }
        const auto& declarations = get(child.root, "bindings").as_array();
        for (const auto& entry : declarations) it->second.emplace(field(entry, "name"));
    }
    if (item.find("bindings") && get(item, "bindings").type() != Type::Object) return "expected a binding map";
    const auto& mapping = get(item, "bindings").as_object();
    for (const auto& [from, to] : mapping)
        if (!it->second.contains(from) || !bindings.contains(to.as_string())) return "unknown nested binding " + from;
    return {};
}

std::string Reader::clip(Value& item, Text type, const Names& bindings, const Names& missing, std::int64_t duration, unsigned depth) {
    const auto& start = get(item, "start_ns");
    const auto& end = get(item, "end_ns");
    if (!integer(start, 0, duration) || (item.find("end_ns") && (!integer(end, 0, duration) || end.as_int() <= start.as_int())))
        return "invalid clip interval";
    if (!ease(item) || !choice(item, "on_skip", {"always", "never"}) || !choice(item, "on_seek", {"fire", "never"}))
        return "invalid ease or event policy";
    if (const auto issue = check_lanes(item, duration); !issue.empty()) return issue;
    if (type == "camera") {
        const auto camera = field(item, "camera");
        if (!bindings.contains(camera) || missing.contains(camera) || !item.find("end_ns")) return "invalid camera binding or end_ns";
    } else if (type == "animation") {
        if (!choice(item, "root_motion", {"off", "world", "presented"})) return "invalid root_motion";
        if (item.find("offset_ns") && !integer(get(item, "offset_ns"), 0)) return "invalid offset_ns";
        return asset(item, "clip", depth, bindings);
    } else if (type == "sequence") {
        if (item.find("offset_ns") && !integer(get(item, "offset_ns"), 0)) return "invalid offset_ns";
        return asset(item, "sequence", depth, bindings);
    } else if (type == "subtitle") {
        if (field(item, "term").empty() || !item.find("end_ns")) return "subtitle needs a term and end_ns";
    } else if (type == "action") {
        if (field(item, "action").empty() || (item.find("args") && get(item, "args").type() != Type::Object)) return "invalid action or args";
        if (field(item, "action") == "signal" && field(get(item, "args"), "name").empty()) return "signal needs a name";
        return migrate_args(item);
    } else if (type == "activation") {
        if (item.find("prefab")) return asset(item, "prefab", depth, bindings);
    } else if (type == "audio") {
        Text source;
        for (Text key : {"sound", "group", "music", "snapshot", "clip"}) {
            if (!item.find(key)) continue;
            if (!source.empty()) return "ambiguous audio asset";
            source = key;
        }
        if (source.empty()) return "missing audio asset";
        if (source == "snapshot" && field(item, "name").empty()) return "missing snapshot name";
        if (item.find("master") && (get(item, "master").type() != Type::Bool || source == "snapshot" || source == "music"))
            return "invalid master sound";
        if (item.find("volume")) {
            const auto& volume = get(item, "volume");
            if (!volume.is_number() || volume.as_double() < 0 || volume.as_double() > static_cast<double>(std::numeric_limits<float>::max())) return "invalid sound volume";
        }
        for (Text key : {"offset_ns", "fade_ns"})
            if (item.find(key) && !integer(get(item, key), 0)) return "invalid audio " + std::string(key);
        return asset(item, source, depth, bindings);
    } else if (type == "wait") {
        const auto condition = field(item, "condition");
        if (condition == "chunks_resident") {
            if (!bindings.contains(field(item, "binding"))) return "unknown streaming source";
        } else if ((condition != "custom" && condition != "scene_loaded") || field(item, "name").empty()) return "invalid wait condition";
        if (item.find("timeout_ns") && !integer(get(item, "timeout_ns"), 0)) return "invalid timeout_ns";
    }
    return {};
}

std::string Reader::track(Value& item, const Names& bindings, const Names& missing, std::int64_t duration, unsigned depth) {
    const auto type = field(item, "type");
    if (type.empty() || !track_types.find(type)) return "unknown track type " + std::string(type);
    const auto target = field(item, "target");
    if (item.find("target") || type == "transform" || type == "property" || type == "activation" || type == "animation" || type == "ui") {
        if (!bindings.contains(target) || missing.contains(target)) return "unresolved binding " + std::string(target);
    }
    if (!choice(item, "after", {"release", "hold", "restore"})) return "invalid after state";
    if (type == "property") {
        const auto path = field(item, "path");
        const auto dot = path.find('.');
        if (!dot || dot == Text::npos || dot + 1 == path.size() || path.find('/') != Text::npos) return "invalid field path";
        if (const auto issue = migrate_path(item, path, dot); !issue.empty()) return issue;
    }
    if (type == "audio" && item.find("bus") && field(item, "bus").empty()) return "expected a bus name";
    if (type == "transform" && item.find("path") && !bindings.contains(field(item, "path"))) return "unknown path binding";
    if (type == "ui" && (field(item, "element").empty() || field(item, "property").empty() ||
        !choice(item, "property", {"translate", "scale", "rotate", "opacity", "color", "tint", "background-color", "width", "height",
                                  "left", "top", "right", "bottom", "display", "visibility"}))) return "invalid UI element or property";
    if (const auto issue = check_lanes(item, duration); !issue.empty()) return issue;
    for (Text key : {"clips", "cues"}) {
        auto* list = item.find(key);
        if (!list) continue;
        if (list->type() != Type::Array || (key == "cues") != (type == "subtitle")) return "invalid clip or cue list";
        std::size_t i = 0;
        for (auto& entry : list->as_array()) {
            const auto issue = clip(entry, type, bindings, missing, duration, depth);
            if (!issue.empty()) return "clip " + std::to_string(i) + ": " + issue;
            ++i;
        }
    }
    return {};
}

std::string Reader::parse(Text bytes, Text file, unsigned depth, Document& doc) {
    const std::string prefix = std::string(file) + ": ";
    if (bytes.size() > kMaxDocumentBytes || bytes.size() > remaining) return prefix + "sequence exceeds the byte limit";
    remaining -= bytes.size();
    auto& root = doc.root;
    core::json::ParseError error;
    if (!core::json::parse(platform::without_utf8_bom(bytes), root, error)) return prefix + error.message;
    if (const auto issue = upgrade(root); !issue.empty()) return prefix + issue;
    if (const auto issue = header(root); !issue.empty()) return prefix + issue;
    if (!canonical(root)) return prefix + "duplicate member";
    Names bindings, missing;
    if (auto* list = root.find("bindings")) {
        for (auto& binding : list->as_array()) {
            const std::string name(field(binding, "name"));
            if (name.empty() || !bindings.insert(name).second || field(binding, "kind").empty() ||
                !choice(binding, "kind", {"scene", "runtime", "spawn"})) return prefix + "invalid or duplicate binding " + name;
            if (field(binding, "kind") == "spawn") {
                if (const auto reason = asset(binding, "prefab", depth, bindings); !reason.empty()) {
                    missing.insert(name);
                    doc.issues.push_back(prefix + "binding " + name + ": " + reason);
                }
            }
        }
    }
    const auto where = active.emplace(file).first;
    auto& list = root.find("tracks")->as_array();
    std::set<std::int64_t> ids;
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& id = get(list[i], "id");
        std::string issue;
        if (!integer(id, 1) || !ids.insert(id.as_int()).second) issue = "invalid or duplicate id";
        else {
            auto candidate = list[i];
            issue = track(candidate, bindings, missing, doc.duration_ns(), depth);
            if (issue.empty()) list[i] = std::move(candidate);
        }
        if (issue.empty()) doc.tracks.push_back(i);
        else doc.issues.push_back(prefix + "track " + std::to_string(id.as_int()) + ": " + issue);
    }
    active.erase(where);
    return {};
}

}  // namespace

std::int64_t Document::duration_ns() const noexcept { return get(root, "duration_ns").as_int(); }

bool load_document(Text bytes, Text file, Document& out, std::string& error, const ResolveAsset& resolve) {
    JAGE_PROFILE_ZONE("sequencer.load", "sequencer");
    Document doc;
    Reader reader{resolve, {}, {}};
    error = reader.parse(bytes, file, 1, doc);
    if (!error.empty()) return false;
    out = std::move(doc);
    return true;
}

std::string write_document(const Document& document) {
    Value root = document.root;
    if (!canonical(root)) return {};
    return core::json::write_line(root);
}

bool read_source(Text path, std::string& bytes, std::string& error) {
    std::vector<std::uint8_t> data;
    if (!platform::read_file_bounded(path, kMaxDocumentBytes, data)) {
        error = std::string(path) + ": cannot read sequence within the byte limit";
        return false;
    }
    bytes.assign(data.begin(), data.end());
    return true;
}

bool read_prefab(Text path, std::string& name, std::string& error) {
    name.clear();
    const auto refuse = [&](std::string reason) {
        error = std::string(path) + ": " + reason;
        return false;
    };
    if (!path.ends_with(".prefab")) return refuse("expected a .prefab asset");
    auto folder = platform::parent_path(path);
    while (!folder.empty() && platform::file_name(folder) != "assets") {
        const auto parent = platform::parent_path(folder);
        if (parent == folder) break;
        folder = parent;
    }
    if (platform::file_name(folder) != "assets") return refuse("expected a file in project assets");
    std::string why;
    const auto project = scene::detail::read_project_for_run(platform::parent_path(folder), why);
    if (!project) return refuse(why);
    std::string bytes;
    Value reference;
    core::json::ParseError problem;
    if (!read_source(path, bytes, error)) return false;
    if (!core::json::parse(bytes, reference, problem) || reference.type() != Type::Object ||
        reference.as_object().size() != 1 || field(reference, "prefab").empty()) return refuse("expected one prefab name");
    const auto* entry = project->document(field(reference, "prefab"));
    if (!entry || entry->kind != "prefab") return refuse("unknown prefab " + std::string(field(reference, "prefab")));
    name = entry->name;
    return true;
}

bool load_asset(assets::Database& database, SequenceRef asset, Document& out, std::string& error) {
    const auto resolve = [&](std::uint64_t id) {
        const auto record = database.lookup(assets::AssetId{id});
        return record ? database.checked_file(record->path) : std::string{};
    };
    const auto path = resolve(asset.id);
    if (!path.ends_with(".sequence.json")) {
        error = assets::AssetId{asset.id}.str() + ": expected a sequence asset";
        return false;
    }
    std::string bytes;
    return read_source(path, bytes, error) && load_document(bytes, path, out, error, resolve);
}

}  // namespace jage::sequencer
