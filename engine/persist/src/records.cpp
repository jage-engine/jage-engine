// Save records: capture an entity's persistent components with their schema versions, migrate them forward, apply them (manual 33).
#include "jage/persist/records.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/schema/schema.hpp"

static_assert(jage::core::format_version("jage-save") == jage::persist::kRecordFormat, "core/file_format.hpp names the version this file reads and writes");

namespace jage::persist {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kTransient[] = {
    "NetConnection", "NetConnectionId", "NetInGame", "NetApproved", "NetDisconnectRequest", "NetCommandTarget", "NetFocus", "NetSeesAll", "NetExtrapolation", "NetGhost",
    "ZoneLinger", "ZoneLeaveAtOnce", "ZoneLeaving", "ZoneUnconfirmed", "NetGhostPrefab", "NetOwner", "NetOwnedLocally", "NetPredicted", "NetPredictedSpawn", "Simulated", "NetAutoCommandTarget",
    "NetInterpolationDelay", "DrawnBetweenSteps", "NetEventSource", "NetEventTarget", "NetTime", "NetTickRate", "NetWorldInfo", "NetDriver", "NetRelevancy",
    "NetAdmission", "NetAccount", "NetServerInfo", "NetListening", "NetJoin", "NetPlayerPrefab", "LocalToWorld", "Parent", "Children",
    "SceneOwner", "StableId", "PrefabTemplate", "PrefabTemplateHidden", "PersistentActor", "StreamingSource"};

std::mutex g_retired_mutex;
std::unordered_set<std::string>& retired() {
    static std::unordered_set<std::string> s;
    return s;
}

constinit thread_local ecs::World* t_world = nullptr;
constinit thread_local std::vector<std::uint64_t>* t_kept = nullptr;  // a migration's references by stable id, never resolved
constinit thread_local std::vector<std::uint64_t>* t_missing = nullptr;  // stable ids an apply found no entity for

std::string entity_to_text(std::uint64_t id) {
    if (t_kept != nullptr) return id != 0 && id <= t_kept->size() ? "stable:" + std::to_string((*t_kept)[static_cast<std::size_t>(id - 1)]) : std::string();
    if (id == 0 || t_world == nullptr) return {};
    const ecs::Entity e = ecs::Entity::from_id(id);
    if (!t_world->alive(e)) return {};
    const ecs::StableId* s = t_world->get_read<ecs::StableId>(e);
    return s != nullptr && s->value != 0 ? "stable:" + std::to_string(s->value) : std::string();
}

bool entity_from_text(std::string_view text, std::uint64_t& id) {
    id = 0;
    if (text.empty()) return true;
    if (!text.starts_with("stable:")) return false;
    std::uint64_t stable = 0;
    const std::string_view n = text.substr(7);
    if (std::from_chars(n.data(), n.data() + n.size(), stable).ec != std::errc()) return false;
    if (t_kept != nullptr) {
        t_kept->push_back(stable);
        id = t_kept->size();
        return true;
    }
    if (t_world == nullptr) return false;
    const ecs::Entity e = ecs::find_stable(*t_world, stable);
    id = t_world->alive(e) ? e.id() : 0;
    if (id == 0 && stable != 0 && t_missing != nullptr) t_missing->push_back(stable);
    return true;
}

std::string asset_to_text(std::uint64_t id, std::uint64_t) {
    return core::is_script_local_id(id) ? std::string("0") : std::to_string(id);
}

const schema::RefCodec& record_codec() {
    static const schema::RefCodec codec = [] {
        schema::RefCodec c = schema::default_ref_codec();
        c.entity_to_text = &entity_to_text;
        c.entity_from_text = &entity_from_text;
        c.asset_to_text = &asset_to_text;
        return c;
    }();
    return codec;
}

// A migration keeps every reference as its stable id: the target may load later or into another world.
struct KeepRefs {
    KeepRefs() : previous(t_kept) { t_kept = &kept; }
    ~KeepRefs() { t_kept = previous; }
    KeepRefs(const KeepRefs&) = delete;
    KeepRefs& operator=(const KeepRefs&) = delete;
    std::vector<std::uint64_t> kept;
    std::vector<std::uint64_t>* previous;
};

// An apply's references that found no entity, named once it is done.
struct MissingScope {
    MissingScope() : previous(t_missing) { t_missing = &ids; }
    ~MissingScope() { t_missing = previous; }
    MissingScope(const MissingScope&) = delete;
    MissingScope& operator=(const MissingScope&) = delete;
    std::vector<std::uint64_t> ids;
    std::vector<std::uint64_t>* previous;
};

struct WorldScope {
    explicit WorldScope(const ecs::World& w) : previous(t_world) { t_world = const_cast<ecs::World*>(&w); }
    ~WorldScope() { t_world = previous; }
    ecs::World* previous;
};

bool has_kept_out_field(const schema::Type& t) noexcept {
    for (const schema::Field& f : t.fields)
        if (f.not_saved) return true;
    return false;
}

// Removes "$v" and every field no save record holds.
void erase_unsaved(const schema::Type& t, Value& v) {
    if (v.type() != core::json::Type::Object) return;
    const bool marked = has_kept_out_field(t);
    std::erase_if(v.as_object(), [&](const auto& kv) {
        if (kv.first == "$v") return true;
        if (!marked) return false;
        for (const schema::Field& f : t.fields)
            if (f.not_saved && f.name == kv.first) return true;
        return false;
    });
}


// A fixed text struct's value as its text when it is valid UTF-8 and the bytes past it are zero; schema::from_json reads both forms.
void fixed_text_value(Value& v) {
    const Value* length = v.type() == core::json::Type::Object ? v.find("length") : nullptr;
    const Value* bytes = v.type() == core::json::Type::Object ? v.find("bytes") : nullptr;
    if (length == nullptr || bytes == nullptr || !length->is_number() || bytes->type() != core::json::Type::Array) return;
    const auto& b = bytes->as_array();
    const std::int64_t n = length->as_int();
    if (n < 0 || static_cast<std::uint64_t>(n) > b.size()) return;
    std::string text;
    text.reserve(static_cast<std::size_t>(n));
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) text.push_back(static_cast<char>(static_cast<unsigned char>(b[i].as_int())));
    // bytes past the length that are not zero keep the byte form: a restore is then byte for byte
    for (std::size_t i = static_cast<std::size_t>(n); i < b.size(); ++i)
        if (b[i].as_int() != 0) return;
    if (core::valid_utf8(text)) v = Value(std::move(text));
}

// Every fixed text struct inside a value of type t, in nested structs, their arrays and buffers, written as its text.
void fixed_text_as_strings(const schema::Type& t, Value& v) {
    if (v.type() != core::json::Type::Object) return;
    for (auto& [name, value] : v.as_object()) {
        const schema::Field* f = nullptr;
        for (const schema::Field& c : t.fields)
            if (c.name == name) f = &c;
        if (f == nullptr) continue;
        const bool structs = f->kind == schema::Kind::Struct || (f->kind == schema::Kind::Buffer && f->element == schema::Kind::Struct);
        const schema::Type* nested = structs ? schema::find_type(f->type) : nullptr;
        if (nested == nullptr) continue;
        const auto one = [&](Value& e) {
            if (schema::fixed_text(*nested)) fixed_text_value(e);
            else fixed_text_as_strings(*nested, e);
        };
        if (value.type() == core::json::Type::Array && (f->kind == schema::Kind::Buffer || f->count > 1))
            for (Value& e : value.as_array()) one(e);
        else one(value);
    }
}

// The live bytes of a component's not_saved fields, written back after the record's read.
class KeptFields {
public:
    void take(const schema::Type& t, void* data) {
        std::size_t total = 0;
        for (const schema::Field& f : t.fields) {
            if (!f.not_saved) continue;
            const void* p = schema::field_ptr(data, f);
            total += f.kind == schema::Kind::Buffer ? sizeof(std::size_t) + f.buffer_size(p) * f.element_size : std::size_t{f.size} * f.count;
        }
        bytes_.reserve(total);
        for (const schema::Field& f : t.fields) {
            if (!f.not_saved) continue;
            void* p = schema::field_ptr(data, f);
            if (f.kind == schema::Kind::Buffer) {
                const std::size_t n = f.buffer_size(p);
                append(&n, sizeof n);
                append(f.buffer_data(p), n * f.element_size);
            } else {
                append(p, std::size_t{f.size} * f.count);
            }
        }
    }
    void put(const schema::Type& t, void* data) const {
        std::size_t at = 0;
        for (const schema::Field& f : t.fields) {
            if (!f.not_saved) continue;
            void* p = schema::field_ptr(data, f);
            if (f.kind == schema::Kind::Buffer) {
                std::size_t n = 0;
                std::memcpy(&n, bytes_.data() + at, sizeof n);
                at += sizeof n;
                f.buffer_resize(p, n);
                if (n != 0) std::memcpy(f.buffer_data(p), bytes_.data() + at, n * f.element_size);
                at += n * f.element_size;
            } else {
                std::memcpy(p, bytes_.data() + at, std::size_t{f.size} * f.count);
                at += std::size_t{f.size} * f.count;
            }
        }
    }

private:
    void append(const void* p, std::size_t n) {
        if (n == 0) return;
        const auto* b = static_cast<const std::uint8_t*>(p);
        bytes_.insert(bytes_.end(), b, b + n);
    }
    std::vector<std::uint8_t> bytes_;
};

std::string u64_text(std::uint64_t v) { return std::to_string(v); }
bool u64_of(const Value* v, std::uint64_t& out) {
    out = 0;
    if (v == nullptr) return true;
    if (v->type() == core::json::Type::Int) { out = v->as_uint(); return true; }  // unsigned digits, or an older record's negative int64 of the bits
    if (v->type() != core::json::Type::String) return false;
    const std::string& s = v->as_string();
    return std::from_chars(s.data(), s.data() + s.size(), out).ec == std::errc();
}

}  // namespace

Value record_json(const EntityRecord& r) {
    Array components;
    for (const ComponentRecord& c : r.components) {
        Object co{{"type", Value(c.type)}, {"v", Value(static_cast<std::int64_t>(c.version))}, {"value", c.value}};
        if (!c.enabled) co.emplace_back("enabled", Value(false));
        components.emplace_back(std::move(co));
    }
    Object o;
    o.emplace_back("format", Value("jage-save"));
    o.emplace_back("version", Value(static_cast<std::int64_t>(kRecordFormat)));
    o.emplace_back("key", Value(r.key));
    o.emplace_back("prefab", Value(r.prefab));
    o.emplace_back("stable", Value(u64_text(r.stable)));
    if (r.claim != 0) o.emplace_back("claim", Value(std::uint64_t{r.claim}));  // before `saved`: same_record compares it
    o.emplace_back("saved", Value(r.saved_utc));
    o.emplace_back("build", Value(r.build));
    if (r.authority_score) o.emplace_back("authority", Object{{"score", std::uint64_t(r.authority_score)}, {"at", std::uint64_t(r.authority_at)}});
    o.emplace_back("components", Value(std::move(components)));
    if (!r.shared.empty()) {
        Array shared;
        for (const ecs::SharedValue& sv : r.shared) shared.emplace_back(Object{{"type", Value(u64_text(sv.type))}, {"value", Value(u64_text(sv.value))}});
        o.emplace_back("shared", Value(std::move(shared)));
    }
    if (!r.crossing.empty()) o.emplace_back("crossing", Value(r.crossing));
    if (r.has_origin) o.emplace_back("origin", Value(Array{Value(r.origin.x), Value(r.origin.y), Value(r.origin.z)}));
    if (r.has_origin && r.child) o.emplace_back("child", Value(true));
    return Value(std::move(o));
}

std::string stored_json(const Value& v) {
    std::string out = core::json::write_line(v);
    out.pop_back();
    return out;
}

std::string record_text(const EntityRecord& r) { return stored_json(record_json(r)); }

bool same_record(std::string_view a, std::string_view b) noexcept {
    constexpr std::string_view kSaved = "\"saved\":", kComponents = ",\"components\":";
    const std::size_t sa = a.find(kSaved), sb = b.find(kSaved);
    const std::size_t ca = sa == std::string_view::npos ? sa : a.find(kComponents, sa), cb = sb == std::string_view::npos ? sb : b.find(kComponents, sb);
    if (ca == std::string_view::npos || cb == std::string_view::npos) return a == b;
    return a.substr(0, sa) == b.substr(0, sb) && a.substr(ca) == b.substr(cb);
}

std::string readable_text(std::string_view stored) {
    Value v;
    core::json::ParseError pe;
    return core::json::parse(stored, v, pe) ? core::json::write(v) : std::string(stored);
}

bool parse_record(const Value& v, EntityRecord& out, std::string& error) {
    out = EntityRecord{};
    const Value* format = v.find("format");
    if (v.type() != core::json::Type::Object || format == nullptr || format->as_string() != "jage-save") { error = "no save record"; return false; }
    const Value* version = v.find("version");
    if (core::newer_format(v, "jage-save", error)) return false;
    if (version == nullptr || version->as_int() < 1 || version->as_int() > static_cast<std::int64_t>(kRecordFormat)) { error = "a save record of format version " + (version != nullptr ? std::to_string(version->as_int()) : std::string("none")) + ", this build reads " + std::to_string(kRecordFormat); return false; }
    if (const Value* k = v.find("key")) out.key = k->as_string();
    if (const Value* p = v.find("prefab")) out.prefab = p->as_string();
    if (!u64_of(v.find("stable"), out.stable)) { error = "the record's stable id is no number"; return false; }
    std::uint64_t claim = 0;
    if (!u64_of(v.find("claim"), claim) || claim > UINT32_MAX) { error = "the record's claim is no number"; return false; }
    out.claim = static_cast<std::uint32_t>(claim);
    if (const Value* s = v.find("saved")) out.saved_utc = s->as_int();
    if (const Value* b = v.find("build")) out.build = b->as_string();
    if (const Value* c = v.find("crossing")) out.crossing = c->as_string();
    if (const auto* a = v.find("authority")) {
        if (!a->find("score") || !a->find("at") || a->find("score")->as_uint() > UINT32_MAX || a->find("at")->as_uint() > UINT32_MAX) {
            error = "invalid authority counter";
            return false;
        }
        out.authority_score = static_cast<std::uint32_t>(a->find("score")->as_uint());
        out.authority_at = static_cast<std::uint32_t>(a->find("at")->as_uint());
    }
    const Value* list = v.find("components");
    if (list == nullptr || list->type() != core::json::Type::Array) { error = "the record has no components"; return false; }
    for (const Value& c : list->as_array()) {
        const Value* t = c.find("type");
        const Value* ver = c.find("v");
        const Value* val = c.find("value");
        if (t == nullptr || t->as_string().empty() || ver == nullptr || ver->as_int() < 1 || val == nullptr || val->type() != core::json::Type::Object) { error = "a component of the record lacks its type, version or value"; return false; }
        const Value* en = c.find("enabled");
        if (en != nullptr && en->type() != core::json::Type::Bool) { error = "a component's enabled is no boolean"; return false; }
        out.components.push_back(ComponentRecord{t->as_string(), static_cast<std::uint32_t>(ver->as_int()), *val, en == nullptr || en->as_bool()});
    }
    if (const Value* shared = v.find("shared")) {
        if (shared->type() != core::json::Type::Array) { error = "the record's shared values are no list"; return false; }
        for (const Value& sv : shared->as_array()) {
            ecs::SharedValue one;
            if (sv.find("value") == nullptr || !u64_of(sv.find("type"), one.type) || !u64_of(sv.find("value"), one.value) || one.type == 0) { error = "a shared value of the record lacks its type or value"; return false; }
            out.shared.push_back(one);
        }
    }
    if (const Value* origin = v.find("origin")) {
        const auto number = [](const Value& n) { return (n.type() == core::json::Type::Int || n.type() == core::json::Type::Double) && std::isfinite(n.as_double()); };
        if (origin->type() != core::json::Type::Array || origin->as_array().size() != 3 || !std::all_of(origin->as_array().begin(), origin->as_array().end(), number)) { error = "the record's origin is no place of three numbers"; return false; }
        out.has_origin = true;
        out.origin = {origin->as_array()[0].as_double(), origin->as_array()[1].as_double(), origin->as_array()[2].as_double()};
        const Value* child = v.find("child");
        if (child != nullptr && child->type() != core::json::Type::Bool) { error = "the record's child mark is no boolean"; return false; }
        out.child = child != nullptr && child->as_bool();
    }
    return true;
}

bool parse_record_text(std::string_view text, EntityRecord& out, std::string& error) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = "the record is no JSON: " + pe.message; return false; }
    return parse_record(v, out, error);
}

bool transient_component(std::uint64_t type) noexcept {
    static const std::unordered_set<std::uint64_t> set = [] {
        std::unordered_set<std::uint64_t> s;
        for (const std::string_view n : kTransient) s.insert(core::fnv1a64(n));
        return s;
    }();
    return set.contains(type) || replication::is_input(type) || replication::event_component_routes(type) != 0;
}

void retire_component(std::string_view type_name) {
    std::lock_guard lock(g_retired_mutex);
    retired().insert(std::string(type_name));
}

namespace {
// The origin a world's Transform coordinates stand under; false where metres name no place: a Local world, a Geodetic one without an origin.
bool origin_of(const ecs::World& w, scene::WorldSpace& space, schema::Vec3d& out) noexcept {
    const scene::SceneOrigin* o = scene::find_scene_origin(w);
    space = scene::world_space(w);
    // without an origin a Flat world's Transform holds the world's coordinates
    out = o != nullptr ? o->ecef : schema::Vec3d{};
    return space == scene::WorldSpace::Flat || (o != nullptr && space == scene::WorldSpace::Geodetic);
}
bool same_place(const schema::Vec3d& a, const schema::Vec3d& b) noexcept { return a.x == b.x && a.y == b.y && a.z == b.z; }

}  // namespace

bool named_origin(const ecs::World& w, schema::Vec3d& out) noexcept {
    scene::WorldSpace space{};
    return scene::find_scene_origin(w) != nullptr && origin_of(w, space, out);
}

bool map_places_from(ecs::World& w, ecs::Entity e, std::span<const ecs::TypeId> written, const schema::Vec3d& from, std::vector<std::string>& names) {
    scene::WorldSpace space{};
    schema::Vec3d now{};
    const bool known = origin_of(w, space, now), child = w.has<ecs::Parent>(e);
    if (known && same_place(from, now)) return true;
    if (!known) { scene::map_places(w, e, written, child, nullptr, names); return false; }
    const scene::OriginMap map = scene::origin_map(space, from, now);
    scene::map_places(w, e, written, child, &map, names);
    return true;
}

bool capture_text(const ecs::World& w, ecs::Entity e, const EntityRecord& header, std::string& out, std::string& error) {
    JAGE_PROFILE_ZONE("persist.capture_text", "persist");
    out.clear();
    const ecs::Archetype* a = w.archetype_of(e);
    if (a == nullptr) { error = "the entity is not alive"; return false; }
    const WorldScope scope(w);
    std::uint64_t stable = header.stable;
    if (const ecs::StableId* s = w.get_read<ecs::StableId>(e)) stable = s->value;
    const auto text = [&](std::string_view s) { core::json::append_string(out, s); };
    const auto number = [&](auto v) {
        char b[24];
        const auto r = std::to_chars(b, b + sizeof b, v);
        out.append(b, r.ptr);
    };
    out += R"({"format":"jage-save","version":)";
    number(static_cast<std::int64_t>(kRecordFormat));
    out += R"(,"key":)";
    text(header.key);
    out += R"(,"prefab":)";
    text(header.prefab);
    out += R"(,"stable":)";
    text(u64_text(stable));
    if (header.claim != 0) {
        out += R"(,"claim":)";
        number(header.claim);
    }
    out += R"(,"saved":)";
    number(header.saved_utc);
    out += R"(,"build":)";
    text(header.build);
    if (header.authority_score) {
        out += R"(,"authority":{"score":)" + std::to_string(header.authority_score) + R"(,"at":)" + std::to_string(header.authority_at) + "}";
    }
    out += R"(,"components":[)";
    const schema::TextOptions saved{.saved = true, .fixed_text_strings = true};
    bool first = true;
    for (const ecs::Archetype::Column& col : a->columns()) {
        if (col.schema == nullptr || !col.schema->is_component || col.schema->presentation || col.schema->not_saved || transient_component(col.type)) continue;
        const void* data = w.get_read(e, col.type);
        if (data == nullptr) continue;
        out += first ? R"({"type":)" : R"(,{"type":)";
        first = false;
        text(col.schema->name);
        out += R"(,"v":)";
        number(static_cast<std::int64_t>(col.schema->version));
        out += R"(,"value":)";
        schema::append_json(out, *col.schema, data, record_codec(), saved);
        if (!w.component_enabled(e, col.type)) out += R"(,"enabled":false)";
        out += '}';
    }
    out += ']';
    if (!a->shared().empty()) {
        out += R"(,"shared":[)";
        bool first_shared = true;
        for (const ecs::SharedValue& sv : a->shared()) {
            out += first_shared ? R"({"type":)" : R"(,{"type":)";
            first_shared = false;
            text(u64_text(sv.type));
            out += R"(,"value":)";
            text(u64_text(sv.value));
            out += '}';
        }
        out += ']';
    }
    if (schema::Vec3d origin; named_origin(w, origin)) {
        out += R"(,"origin":[)";
        core::json::append_number(out, origin.x);
        out += ',';
        core::json::append_number(out, origin.y);
        out += ',';
        core::json::append_number(out, origin.z);
        out += ']';
        if (w.has<ecs::Parent>(e)) out += R"(,"child":true)";
    }
    out += '}';
    return true;
}

void capture_records(const ecs::World& w, std::span<const ecs::Entity> es, std::span<const EntityRecord> rs, std::span<std::string> texts, std::span<std::string> errors) {
    JAGE_PROFILE_ZONE("persist.capture_records", "persist");
    const auto run = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) {
            errors[i].clear();
            if (!capture_text(w, es[i], rs[i], texts[i], errors[i])) texts[i].clear();
        }
    };
    if (es.size() < 8 || !jobs::started() || jobs::worker_count() < 2) {
        run(0, es.size());
        return;
    }
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"persist.capture_records", "persist", es.size(), 0, run, &done});
    jobs::wait(done);
}

bool capture_entity(const ecs::World& w, ecs::Entity e, EntityRecord& out, std::string& error) {
    JAGE_PROFILE_ZONE("persist.capture", "persist");
    const ecs::Archetype* a = w.archetype_of(e);
    if (a == nullptr) { error = "the entity is not alive"; return false; }
    const WorldScope scope(w);
    out.components.clear();
    if (const ecs::StableId* s = w.get_read<ecs::StableId>(e)) out.stable = s->value;
    for (const ecs::Archetype::Column& col : a->columns()) {
        if (col.schema == nullptr || !col.schema->is_component || col.schema->presentation || col.schema->not_saved || transient_component(col.type)) continue;
        const void* data = w.get_read(e, col.type);
        if (data == nullptr) continue;
        Value v = schema::to_json(*col.schema, data, record_codec());
        erase_unsaved(*col.schema, v);
        fixed_text_as_strings(*col.schema, v);
        out.components.push_back(ComponentRecord{std::string(col.schema->name), col.schema->version, std::move(v), w.component_enabled(e, col.type)});
    }
    out.shared.assign(a->shared().begin(), a->shared().end());
    out.has_origin = named_origin(w, out.origin);
    out.child = out.has_origin && w.has<ecs::Parent>(e);
    return true;
}

namespace {
std::atomic<std::uint64_t> g_migration_runs{0};
}  // namespace

std::uint64_t migration_runs() noexcept { return g_migration_runs.load(std::memory_order_relaxed); }

bool migrate_record(EntityRecord& r, MigrationReport& report) {
    JAGE_PROFILE_ZONE("persist.migrate", "persist");
    g_migration_runs.fetch_add(1, std::memory_order_relaxed);
    KeepRefs keep;
    const std::size_t before = report.issues.size();
    std::vector<ComponentRecord> kept;
    for (ComponentRecord& c : r.components) {
        ++report.components;
        const schema::Type* t = schema::find_type(c.type);
        if (t == nullptr || !t->is_component) {
            std::lock_guard lock(g_retired_mutex);
            if (retired().contains(c.type)) { ++report.retired; continue; }
            report.issues.push_back(c.type + (t == nullptr ? ": the component type is not in this build and was not retired" : ": the type is not a component"));
            continue;
        }
        if (t->not_saved || transient_component(t->hash)) { ++report.kept_out; continue; }
        if (c.version > t->version) { report.issues.push_back(c.type + ": saved at version " + std::to_string(c.version) + " by a newer build, this build has " + std::to_string(t->version)); continue; }
        Value obj = c.value;
        if (c.version > 1) obj.set("$v", Value(static_cast<std::int64_t>(c.version)));
        std::vector<std::uint8_t> buf(t->size);
        if (t->trivial || t->copy == nullptr) std::memcpy(buf.data(), t->defaults, t->size);
        else t->copy(buf.data(), t->defaults);
        std::vector<schema::Issue> issues;
        const bool ok = schema::from_json(*t, obj, buf.data(), issues, record_codec());
        for (const schema::Issue& i : issues)
            if (i.error || i.message.starts_with("unknown field")) report.issues.push_back(c.type + (i.field.empty() ? std::string() : "." + i.field) + ": " + (i.error ? i.message : "in the save but not in the schema: dropped without a migration"));
        if (ok && report.issues.size() == before) {
            if (c.version < t->version) {
                ++report.migrated;
                report.steps.push_back(MigrationStep{c.type, c.version, t->version});
            }
            Value now = schema::to_json(*t, buf.data(), record_codec());
            erase_unsaved(*t, now);
            fixed_text_as_strings(*t, now);
            for (const schema::Field& f : t->fields) report.kept_out += f.not_saved && c.value.find(f.name) != nullptr ? 1u : 0u;
            kept.push_back(ComponentRecord{c.type, t->version, std::move(now), c.enabled});
        }
        if (t->destroy != nullptr && !t->trivial) t->destroy(buf.data());
    }
    if (report.issues.size() != before) return false;
    r.components = std::move(kept);
    return true;
}

bool migrate_record(const ecs::World& w, EntityRecord& r, MigrationReport& report) {
    const WorldScope scope(w);
    return migrate_record(r, report);
}

bool apply_record(ecs::World& w, ecs::Entity e, EntityRecord r, MigrationReport& report, bool keep_place) {
    if (!w.alive(e)) { report.issues.push_back("the entity is not alive"); return false; }
    if (!migrate_record(w, r, report)) return false;
    return apply_migrated_record(w, e, r, report, keep_place);
}

namespace {
const ComponentRecord* component_of(const EntityRecord& r, ecs::TypeId type) {
    for (const ComponentRecord& c : r.components)
        if (const schema::Type* t = schema::find_type(c.type); t != nullptr && t->hash == type) return &c;
    return nullptr;
}
}  // namespace

namespace {
// A record that names an origin, read under another: its root into the frame of the world's origin, then what its components keep in
// Transform coordinates. A record without the key stays as written.
void map_record_places(ecs::World& w, ecs::Entity e, const EntityRecord& r, bool placeless, MigrationReport& report) {
    if (!r.has_origin) return;
    scene::WorldSpace space{};
    schema::Vec3d now{};
    const bool known = origin_of(w, space, now);
    if (known && same_place(r.origin, now)) return;
    std::vector<ecs::TypeId> written;
    for (const ComponentRecord& c : r.components) written.push_back(schema::find_type(c.type)->hash);
    const bool child = r.child || w.has<ecs::Parent>(e);
    std::vector<std::string> names;
    if (!known) {
        scene::map_places(w, e, written, child, nullptr, names);
        for (const std::string& n : names) {
            report.unmapped.push_back(r.key + ": " + n);
            core::emit(core::Severity::Warning, "persist", "the record " + r.key + " keeps " + n + " in the coordinates it was written in: it names an origin, and this world has none to map them to");
        }
        return;
    }
    const scene::OriginMap map = scene::origin_map(space, r.origin, now);
    if (!child && !placeless) {
        const auto wrote = [&](ecs::TypeId type) { return component_of(r, type) != nullptr && w.has(e, type); };
        if (wrote(ecs::type_id<scene::WorldPosition>())) {
            const scene::WorldPosition at = *w.get_read<scene::WorldPosition>(e);
            (void)scene::place_root(w, e, at);
        } else {
            if (wrote(ecs::type_id<scene::Transform>())) {
                scene::Transform& t = *w.get<scene::Transform>(e);
                t.position = map.point(t.position);
                if (space == scene::WorldSpace::Geodetic) t.rotation = map.rotation(t.rotation);
            }
            if (wrote(ecs::type_id<scene::AffineTransform>())) {
                scene::AffineTransform& a = *w.get<scene::AffineTransform>(e);
                scene::map_affine(a, map.axes, map.point(schema::Vec3d{a.matrix[9], a.matrix[10], a.matrix[11]}));
            }
        }
    }
    scene::map_places(w, e, written, child, &map, names);
    report.mapped_places += static_cast<std::uint32_t>(names.size());
}
}  // namespace

bool record_place(const ecs::World& w, const EntityRecord& r, schema::Vec3d& out) {
    const ComponentRecord* c = component_of(r, ecs::type_id<scene::WorldPosition>());
    const Value* p = c != nullptr ? c->value.find("ecef") : nullptr;
    const bool local = p == nullptr;
    if (local) {
        c = component_of(r, ecs::type_id<scene::Transform>());
        p = c != nullptr ? c->value.find("position") : nullptr;
    }
    if (p == nullptr || p->type() != core::json::Type::Array || p->as_array().size() != 3) return false;
    out = {p->as_array()[0].as_double(), p->as_array()[1].as_double(), p->as_array()[2].as_double()};
    if (!local) return true;
    const schema::Vec3 at{static_cast<float>(out.x), static_cast<float>(out.y), static_cast<float>(out.z)};
    scene::SceneOrigin under;
    under.ecef = r.origin;
    under.space = scene::world_space(w);
    // a Transform stands under the origin its record names, wherever this world's is
    out = r.has_origin && under.space != scene::WorldSpace::Local ? scene::to_world(under, at) : scene::to_world(w, at);
    return true;
}

bool apply_migrated_record(ecs::World& w, ecs::Entity e, const EntityRecord& r, MigrationReport& report, bool keep_place) {
    JAGE_PROFILE_ZONE("persist.apply", "persist");
    if (!w.alive(e)) { report.issues.push_back("the entity is not alive"); return false; }
    const WorldScope scope(w);
    // a record from before its entity had a WorldPosition: the prefab's would win over the saved Transform
    const bool derives = w.has<scene::WorldPosition>(e) && !w.has<ecs::Parent>(e) && component_of(r, ecs::type_id<scene::Transform>()) != nullptr &&
                         component_of(r, ecs::type_id<scene::WorldPosition>()) == nullptr;
    const bool placeless = derives && scene::world_space(w) == scene::WorldSpace::Geodetic;
    const scene::Transform stood = placeless && w.has<scene::Transform>(e) ? *w.get_read<scene::Transform>(e) : scene::Transform{};
    if (placeless && !keep_place) {
        report.issues.push_back("WorldPosition: the save is from before this entity had one, and its Transform names no place in a Geodetic world");
        return false;
    }
    MissingScope missing;
    // the world's own stamp of its origin stays: a record's would pass a hand-written origin off as a move already mapped
    const bool origin_stands = scene::find_scene_origin(w) != nullptr;
    for (const ComponentRecord& c : r.components) {
        const schema::Type* t = schema::find_type(c.type);
        const ecs::TypeId id = t->hash;
        if (origin_stands && id == ecs::type_id<scene::SceneOrigin>()) continue;
        const bool had = w.has(e, id);
        if (!had && !w.add(e, id)) { report.issues.push_back(c.type + ": the entity cannot take it"); return false; }
        std::vector<schema::Issue> issues;
        Value stamped = c.value;
        if (t->version > 1) stamped.set("$v", Value(static_cast<std::int64_t>(t->version)));
        void* data = w.get(e, id);
        KeptFields live;
        const bool keeps = had && has_kept_out_field(*t);
        if (keeps) live.take(*t, data);
        if (!schema::from_json(*t, stamped, data, issues, record_codec())) { report.issues.push_back(c.type + ": " + (issues.empty() ? std::string("does not read") : issues.front().message)); return false; }
        if (keeps) live.put(*t, data);
        // a type that lost its enable bit since the save keeps none
        if (t->enableable && w.component_enabled(e, id) != c.enabled) w.set_component_enabled(e, id, c.enabled);
    }
    map_record_places(w, e, r, placeless, report);
    if (placeless) {
        scene::Transform& now = *w.get<scene::Transform>(e);
        now.position = stood.position;
        now.rotation = stood.rotation;
        ++report.kept_place;
    } else if (derives) {
        const scene::Transform saved = *w.get_read<scene::Transform>(e);
        (void)scene::place_root_local(w, e, saved.position, saved.rotation);
    }
    for (const ecs::SharedValue& sv : r.shared)
        if (w.shared_value(e, sv.type) != sv.value || !w.has_shared(e, sv.type)) w.set_shared(e, sv);
    for (const std::uint64_t id : missing.ids) core::emit(core::Severity::Warning, "persist", "a reference to stable id " + std::to_string(id) + " found no entity in the world: it reads as none");
    return true;
}

}  // namespace jage::persist
