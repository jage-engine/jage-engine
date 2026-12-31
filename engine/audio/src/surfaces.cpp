// The surface table and its events: the table documents, the zones' share, the play path over mix_surface, the system audio.surfaces.
#include "jage/audio/surfaces.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>

#include "character_motion.hpp"
#include "director.hpp"
#include "internal.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/soundscape.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace jage::audio {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kKindNames[kSurfaceKinds] = {"footstep_walk", "footstep_run", "land", "impact", "slide"};
constexpr std::string_view kStopNames[3] = {"dry", "damp", "wet"};
constexpr float kLowpassOff = 22000;
constexpr double kRecentSeconds = 5;
constexpr std::size_t kRecentCap = 512;
constexpr std::uint32_t kMaxSlideVoices = 8;
constexpr double kMissingRetry = 2;  // seconds between two looks for a group that did not load
constexpr float kRayAbove = 0.5f, kRayLength = 2.5f;

struct LoadedTable {
    std::uint64_t asset = 0;
    std::string project;
    SurfaceTable table;
};

struct EntityState {
    CharacterFollower follower;
    float stride = 0;
    std::uint32_t landings = 0;
    bool seen_landings = false;
    std::uint32_t heard_landing = 0;   // the landing that sounded last and the director's time it did
    double heard_at = -1e9;
    std::uint32_t foot_tick = 0;
    bool has_tick = false;
    std::uint32_t foot_pending = 0;    // named animation events taken since the last frame
    std::array<float, 2> contact{};
    std::uint32_t rises = 0;           // foot contacts that rose above 0.5 since the last frame
    std::uint32_t seen = 0;            // the frame that saw it last
};

struct Slide {
    std::uint64_t key = 0, surfaces = 0;
    std::array<VoiceHandle, kMaxSlideVoices> voices{};
    std::array<float, kMaxSlideVoices> gains{};
    std::uint32_t count = 0;
    bool seen = false;
};

struct SurfaceWorld {
    std::uint64_t id = 0;
    std::unordered_map<std::uint64_t, EntityState> entities;
    std::uint64_t cursor = 0, last_step = 0, step = 0;
    bool log_set = false;
    std::uint32_t frame = 0;
    std::vector<Slide> slides;
    std::vector<physics::ContactRecord> records;
    std::vector<physics::ActiveContact> active;
};

struct Pending {
    SurfaceEventDesc event;
    std::uint64_t world = 0;
    std::uint32_t order = 0;
    float volume = 0;
};

struct State {
    std::vector<LoadedTable> tables;
    std::vector<std::unique_ptr<SurfaceWorld>> worlds;
    std::vector<Pending> pending;
    std::uint32_t raised = 0;
    std::deque<SurfaceEventRecord> recent;
    float moisture = 0;
    std::uint64_t raised_events = 0, events = 0, played = 0, budget_dropped = 0, contacts_missed = 0;
    std::vector<std::uint64_t> warned;
    std::unordered_map<std::uint64_t, std::string> group_by_asset;
    std::unordered_map<std::uint64_t, double> missing_groups;  // a stop's group that did not load: the director's time it was looked for
    ZoneFold fold;
    std::vector<std::string> keys;
    std::vector<std::size_t> picked;
};
State& state() {
    static auto* s = new State();
    return *s;
}

void warn_once(std::string_view what) {
    State& s = state();
    const std::uint64_t key = core::fnv1a64(what);
    if (std::find(s.warned.begin(), s.warned.end(), key) != s.warned.end()) return;
    s.warned.push_back(key);
    core::emit(core::Severity::Warning, "audio", std::string(what));
}

float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

bool number_in(const Value* v, double low, double high, float& out) {
    if (v == nullptr) return true;
    if (!v->is_number() || !std::isfinite(v->as_double()) || v->as_double() < low || v->as_double() > high) return false;
    out = static_cast<float>(v->as_double());
    return true;
}

bool stop_from(const Value& v, SurfaceStop& out, const std::string& where, std::string& error) {
    if (v.type() == core::json::Type::String) { out.group = v.as_string(); out.gain = 1; return true; }
    if (v.type() != core::json::Type::Object) { error = where + " is a sound group id or {group, gain}"; return false; }
    const Value* g = v.find("group");
    if (g != nullptr && g->type() != core::json::Type::String) { error = where + ".group is a sound group id"; return false; }
    out.group = g != nullptr ? g->as_string() : std::string();
    if (!number_in(v.find("gain"), 0, 16, out.gain)) { error = where + ".gain is a number from 0 to 16"; return false; }
    return true;
}

bool profile_from(const Value& v, SurfaceProfileDesc& out, const std::string& where, std::string& error) {
    if (v.type() == core::json::Type::String) {
        for (SurfaceStop& st : out.stops) st = SurfaceStop{v.as_string(), 1};
        return true;
    }
    if (v.type() != core::json::Type::Object) { error = where + " is a sound group id or {dry, damp, wet}"; return false; }
    for (const auto& [key, value] : v.as_object()) {
        const auto* it = std::find(std::begin(kStopNames), std::end(kStopNames), key);
        if (it == std::end(kStopNames)) { error = where + ": unknown moisture stop " + key + " (dry, damp, wet)"; return false; }
        if (!stop_from(value, out.stops[static_cast<std::size_t>(it - std::begin(kStopNames))], where + "." + key, error)) return false;
    }
    return true;
}

Value profile_value(const SurfaceProfileDesc& p) {
    Object o;
    for (std::size_t i = 0; i < 3; ++i) {
        if (p.stops[i].group.empty()) continue;
        Object st;
        st.emplace_back("group", p.stops[i].group);
        st.emplace_back("gain", static_cast<double>(p.stops[i].gain));
        o.emplace_back(std::string(kStopNames[i]), Value(std::move(st)));
    }
    return Value(std::move(o));
}

LoadedTable* table_of(std::uint64_t asset) {
    for (LoadedTable& t : state().tables) if (t.asset == asset) return &t;
    return nullptr;
}

bool hex16(std::string_view key) noexcept {
    if (key.size() != 16) return false;
    return std::all_of(key.begin(), key.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
}

// A sound group document under assets/, defined once; `key` remembers which engine group it became.
GroupId group_document(const std::string& relative, const std::string& folder, std::uint64_t key) {
    Engine& e = engine();
    State& s = state();
    if (const auto it = s.group_by_asset.find(key); it != s.group_by_asset.end())
        if (const GroupId g = e.find_group(it->second); g != 0) return g;
    const core::LoadWait held("audio sound group", relative);
    std::string error, path, text;
    Value doc;
    core::json::ParseError pe;
    SoundGroupDesc g;
    if (!project_asset_file(folder, relative, path, error) || !platform::read_text(path, text) || !core::json::parse(text, doc, pe) || !group_from_json(doc, folder, e.desc().clips, g, error)) {
        warn_once("surface table: sound group " + relative + ": " + (error.empty() ? std::string("its document did not load") : error));
        return 0;
    }
    s.group_by_asset[key] = g.id;
    return e.define_group(g);
}

GroupId load_group(const std::string& key, const std::string& folder) {
    Engine& e = engine();
    State& s = state();
    if (key.ends_with(".soundgroup.json")) return group_document(key, folder, core::fnv1a64(folder + "|" + key));
    const assets::AssetId id = assets::AssetId::parse(key);
    if (const auto it = s.group_by_asset.find(id.value); it != s.group_by_asset.end())
        if (const GroupId g = e.find_group(it->second); g != 0) return g;
    SoundGroupDesc prewarmed;
    if (find_prewarmed_group(folder, id.value, prewarmed)) {
        s.group_by_asset[id.value] = prewarmed.id;
        return e.define_group(prewarmed);
    }
    const core::LoadWait held("audio sound group", key);
    std::string error, manifest_path;
    assets::Manifest manifest;
    if (project_manifest_file(folder, manifest_path, error) && manifest.load(manifest_path))
        if (const assets::ManifestEntry* entry = manifest.find(id)) return group_document(entry->path, folder, id.value);
    warn_once("surface table: sound group " + key + ": no such asset in the project's manifest");
    return 0;
}

// A stop's group: an asset id or a path under assets/ loads its document once, any other text is an engine group's id.
GroupId resolve_group(const std::string& key, const std::string& project) {
    Engine& e = engine();
    if (!key.ends_with(".soundgroup.json") && !hex16(key)) return e.find_group(key);
    std::unordered_map<std::uint64_t, double>& missing = state().missing_groups;
    const std::string folder = project.empty() ? project_folder() : project;
    const std::uint64_t slot = core::fnv1a64(folder + "|" + key);
    if (const auto it = missing.find(slot); it != missing.end() && e.time() >= it->second && e.time() < it->second + kMissingRetry) return 0;
    const GroupId g = load_group(key, folder);
    if (g == 0) missing[slot] = e.time();
    else missing.erase(slot);
    return g;
}

// The stop keys of one event: a cue id is a key's index plus one, so a group two surfaces share plays once.
std::uint32_t cue_of(std::vector<std::string>& keys, const std::string& group) {
    if (group.empty()) return 0;
    const auto it = std::find(keys.begin(), keys.end(), group);
    if (it != keys.end()) return static_cast<std::uint32_t>(it - keys.begin()) + 1;
    keys.push_back(group);
    return static_cast<std::uint32_t>(keys.size());
}

// The layers of an event's contact for its kind, the zones' override applied; false when no surface has a profile.
bool layers_of(const LoadedTable& t, SurfaceKind kind, const SurfaceContact& contact, std::vector<std::string>& keys, std::array<SurfaceLayer, kMaxContactSurfaces>& layers, std::uint32_t& n) {
    keys.clear();
    n = 0;
    for (std::uint32_t i = 0; i < contact.count && i < kMaxContactSurfaces; ++i) {
        const std::string_view name = schema::intern_text(contact.surface[i]);
        const SurfaceProfileDesc* p = t.table.profile(name, kind);
        if (p == nullptr) {
            warn_once("surface table: surface " + std::string(name.empty() ? std::string_view("(default)") : name) + " and its default " + t.table.default_surface + " have no " + std::string(kKindNames[static_cast<std::size_t>(kind)]) + " profile");
            continue;
        }
        SurfaceLayer& l = layers[n++];
        l.weight = contact.weight[i];
        l.dry = SurfaceCue{cue_of(keys, p->stops[0].group), p->stops[0].gain};
        l.damp = SurfaceCue{cue_of(keys, p->stops[1].group), p->stops[1].gain};
        l.wet = SurfaceCue{cue_of(keys, p->stops[2].group), p->stops[2].gain};
    }
    return n > 0;
}

SurfaceContact default_contact() {
    SurfaceContact c;
    c.include(schema::StringId{}, 1);
    return c;
}

std::uint64_t contact_hash(const SurfaceContact& c) {
    std::uint64_t h = core::fnv1a64("surfaces");
    for (std::uint32_t i = 0; i < c.count; ++i) h = core::hash_combine(h, c.surface[i].hash);
    return h;
}

void remember(const SurfaceEventRecord& r) {
    State& s = state();
    s.recent.push_back(r);
    while (s.recent.size() > kRecentCap || (!s.recent.empty() && s.recent.front().time < r.time - kRecentSeconds)) s.recent.pop_front();
}

struct Played {
    SurfaceContact contact;
    SurfaceZoneEffect zone;
    bool overridden = false;
    float volume = 0;
};

// The zones at the event's position and the contact they leave; volume already holds the strength law.
Played prepare(const SurfaceEventDesc& d, float volume) {
    Engine::Impl& m = engine().impl();
    State& s = state();
    Played p;
    p.contact = d.contact.count == 0 ? default_contact() : d.contact;
    resolve_zones(m.zone_states, d.position, s.fold, m.zone_depth, m.zone_depth_user);
    p.zone = surface_zone_effect(s.fold, m.zone_states);
    if (!p.zone.override_surface.empty()) {
        p.contact = SurfaceContact{};
        p.contact.include(p.zone.override_surface, 1);
        p.overridden = true;
    }
    p.volume = volume * std::pow(10.0f, finite_or(p.zone.volume_db, 0) / 20.0f);
    return p;
}

std::uint32_t play_now(const SurfaceEventDesc& d, float volume) {
    State& s = state();
    LoadedTable* t = table_of(d.table);
    if (t == nullptr && d.table != 0) {
        std::string error;
        if (!load_surface_table(project_folder(), d.table, error)) warn_once("surface table " + assets::AssetId{d.table}.str() + ": " + error);
        t = table_of(d.table);
    }
    if (t == nullptr) t = table_of(0);
    if (t == nullptr) { warn_once("surface events: no surface table is loaded (assets/audio/main.surfacetable.json)"); return 0; }
    if (!(volume > 0)) return 0;
    ++s.events;
    const Played p = prepare(d, volume);
    std::array<SurfaceLayer, kMaxContactSurfaces> layers{};
    std::uint32_t n = 0;
    SurfaceEventRecord rec;
    rec.time = engine().time();
    rec.kind = d.kind;
    rec.contact = p.contact;
    rec.position = d.position;
    rec.volume = p.volume;
    rec.lowpass_hz = p.zone.lowpass_hz;
    rec.pitch = p.zone.pitch;
    rec.entity = d.entity;
    rec.overridden = p.overridden;
    if (layers_of(*t, d.kind, p.contact, s.keys, layers, n)) {
        const float moisture = d.moisture >= 0 && std::isfinite(d.moisture) ? std::min(d.moisture, 1.0f) : s.moisture;
        const SurfaceMix mix = mix_surface({layers.data(), n}, moisture);
        Engine& e = engine();
        for (std::uint32_t i = 0; i < mix.count; ++i) {
            const SurfaceCue cue = mix.voices[i];
            const float gain = cue.gain * p.volume;
            if (cue.id == 0 || cue.id > s.keys.size() || !std::isfinite(gain) || gain <= 0) continue;
            const GroupId g = resolve_group(s.keys[cue.id - 1], t->project);
            const SoundGroupDesc* desc = e.group(g);
            if (desc == nullptr || desc->params.loop) continue;
            PlayOptions o;
            o.position = d.position;
            o.volume_scale = gain;
            o.pitch_scale = p.zone.pitch;
            o.lowpass_hz = p.zone.lowpass_hz;
            if (e.play(g, o).valid()) ++rec.voices;
        }
    }
    s.played += rec.voices;
    remember(rec);
    return rec.voices;
}

SurfaceWorld& world_state(ecs::World& w) {
    State& s = state();
    for (auto& sw : s.worlds) if (sw->id == w.id()) return *sw;
    s.worlds.push_back(std::make_unique<SurfaceWorld>());
    s.worlds.back()->id = w.id();
    return *s.worlds.back();
}

void stop_slide(Slide& sl) {
    for (std::uint32_t i = 0; i < sl.count; ++i) engine().stop(sl.voices[i]);
    sl.count = 0;
}

void forget_world(ecs::World& w) {
    const std::lock_guard lock(director_mutex());
    State& s = state();
    for (auto it = s.worlds.begin(); it != s.worlds.end(); ++it) {
        if ((*it)->id != w.id()) continue;
        for (Slide& sl : (*it)->slides) stop_slide(sl);
        s.worlds.erase(it);
        break;
    }
    std::erase_if(s.pending, [&](const Pending& p) { return p.world == w.id(); });
}

SurfaceContact terrain_contact(ecs::World& world, Vec3 at) {
    const physics::TerrainMaterials tm = physics::terrain_materials(world, static_cast<double>(at.x), static_cast<double>(at.z));
    SurfaceContact c;
    for (std::uint32_t i = 0; i < tm.count && i < 4; ++i) c.include(physics::material_values(tm.material[i]).surface, tm.weight[i]);
    return c;
}

// A character's contact: the motor's ground material, the terrain's blend under it, or a ray down without a motor of its own state.
SurfaceContact contact_for(ecs::World& world, ecs::Entity entity, const physics::CharacterMotor* motor, bool followed, Vec3 at) {
    if (motor == nullptr || followed) return surface_contact_at(world, at, physics::caster_of(world, entity), physics::parts_of(world, entity));
    if (motor->ground_terrain) {
        SurfaceContact c = terrain_contact(world, at);
        if (c.count > 0) return c;
    }
    return surface_contact_of_material(motor->ground_material.id);
}

SurfaceContact pair_contact(std::uint64_t a, std::uint64_t b) {
    SurfaceContact c;
    c.include(physics::material_values(a).surface, 1);
    c.include(physics::material_values(b).surface, 1);
    return c;
}

void raise(SurfaceWorld& sw, SurfaceKind kind, const SurfaceContact& contact, Vec3 at, float strength, float volume, std::uint64_t entity, std::uint64_t step, std::uint64_t table) {
    SurfaceEventDesc d;
    d.kind = kind;
    d.contact = contact;
    d.position = at;
    d.strength = strength;
    d.volume = volume;
    d.entity = entity;
    d.step = step != 0 ? step : sw.step;
    d.table = table;
    State& s = state();
    s.pending.push_back(Pending{d, sw.id, s.raised++, 0});
}

// The slide loops of the fastest sliding pairs: started with a fade, followed, crossfaded when the surfaces change, stopped when gone.
void update_slides(ecs::World& world, SurfaceWorld& sw, const LoadedTable& t) {
    Engine& e = engine();
    const std::uint32_t pairs = std::min<std::uint32_t>(e.desc().sliding_pairs, 64);
    for (Slide& sl : sw.slides) sl.seen = false;
    std::uint32_t n = 0;
    if (pairs > 0) {
        const SurfaceKindRange& r = t.table.kinds[static_cast<std::size_t>(SurfaceKind::Slide)];
        sw.active.resize(pairs);
        n = std::min(physics::active_contacts(world, r.set ? r.speed_low : 0.05f, sw.active), pairs);
    }
    State& s = state();
    for (std::uint32_t i = 0; i < n; ++i) {
        const physics::ActiveContact& c = sw.active[i];
        std::uint64_t key = core::hash_combine(c.a.id(), c.b.id());
        key = core::hash_combine(key, core::hash_combine(c.stable_a, c.stable_b));
        key = core::hash_combine(key, (static_cast<std::uint64_t>(c.chunk_a) << 32) | c.chunk_b);
        // the zones at the pair every frame: an override is another surface, their volume, low-pass and pitch follow
        SurfaceEventDesc d;
        d.kind = SurfaceKind::Slide;
        d.contact = pair_contact(c.material_a, c.material_b);
        d.position = c.point;
        const Played p = prepare(d, t.table.volume(SurfaceKind::Slide, c.tangential_speed));
        const std::uint64_t surfaces = contact_hash(p.contact);
        auto it = std::find_if(sw.slides.begin(), sw.slides.end(), [&](const Slide& x) { return x.key == key; });
        if (it == sw.slides.end()) { sw.slides.push_back(Slide{}); it = sw.slides.end() - 1; it->key = key; }
        Slide& sl = *it;
        sl.seen = true;
        if (sl.count == 0 || sl.surfaces != surfaces) {
            // a new surface under the pair: the old loops fade out as the new ones fade in
            stop_slide(sl);
            sl.surfaces = surfaces;
            std::array<SurfaceLayer, kMaxContactSurfaces> layers{};
            std::uint32_t ln = 0;
            if (!layers_of(t, SurfaceKind::Slide, p.contact, s.keys, layers, ln)) continue;
            const SurfaceMix mix = mix_surface({layers.data(), ln}, s.moisture);
            for (std::uint32_t k = 0; k < mix.count && sl.count < kMaxSlideVoices; ++k) {
                const SurfaceCue cue = mix.voices[k];
                if (cue.id == 0 || cue.id > s.keys.size()) continue;
                const GroupId g = resolve_group(s.keys[cue.id - 1], t.project);
                PlayOptions o;
                o.position = c.point;
                o.loop = true;
                o.fade_in = true;
                o.volume_scale = cue.gain * p.volume;
                o.pitch_scale = p.zone.pitch;
                o.lowpass_hz = p.zone.lowpass_hz;
                const VoiceHandle v = e.play(g, o);
                if (!v.valid()) continue;
                sl.voices[sl.count] = v;
                sl.gains[sl.count++] = cue.gain;
            }
        } else {
            for (std::uint32_t k = 0; k < sl.count; ++k) {
                e.set_position(sl.voices[k], c.point);
                e.set_volume_scale(sl.voices[k], sl.gains[k] * p.volume);
                e.set_pitch_scale(sl.voices[k], p.zone.pitch);
                e.set_lowpass(sl.voices[k], p.zone.lowpass_hz);
            }
        }
    }
    for (Slide& sl : sw.slides) if (!sl.seen) stop_slide(sl);
    std::erase_if(sw.slides, [](const Slide& sl) { return !sl.seen; });
}

void read_impacts(ecs::World& world, SurfaceWorld& sw) {
    if (sw.records.empty()) sw.records.resize(256);
    const std::uint64_t taken = sw.last_step;
    State& s = state();
    for (int round = 0; round < 64; ++round) {
        std::uint32_t missed = 0;
        const std::uint32_t n = physics::read_contacts(world, sw.cursor, sw.records, &missed);
        s.contacts_missed += missed;
        for (std::uint32_t i = 0; i < n && i < sw.records.size(); ++i) {
            const physics::ContactRecord& r = sw.records[i];
            if (r.kind != physics::ContactEvent::Kind::CollisionEnter || r.step <= taken) continue;
            sw.last_step = std::max(sw.last_step, r.step);
            const std::uint64_t entity = r.a.valid() ? r.a.id() : r.stable_a;
            raise(sw, SurfaceKind::Impact, pair_contact(r.material_a, r.material_b), r.point, r.speed, 1, entity, r.step, 0);
        }
        if (n < sw.records.size()) break;
    }
}

}  // namespace

std::string_view surface_kind_name(SurfaceKind kind) noexcept {
    const auto i = static_cast<std::size_t>(kind);
    return i < kSurfaceKinds ? kKindNames[i] : std::string_view();
}

bool surface_kind_from_name(std::string_view name, SurfaceKind& out) noexcept {
    for (std::size_t i = 0; i < kSurfaceKinds; ++i)
        if (kKindNames[i] == name) { out = static_cast<SurfaceKind>(i); return true; }
    return false;
}

const SurfaceDesc* SurfaceTable::find(std::string_view id) const noexcept {
    for (const SurfaceDesc& s : surfaces) if (s.id == id) return &s;
    return nullptr;
}

float SurfaceTable::volume(SurfaceKind kind, float strength) const noexcept {
    const auto i = static_cast<std::size_t>(kind);
    if (i >= kSurfaceKinds || !std::isfinite(strength)) return 0;
    const SurfaceKindRange& r = kinds[i];
    if (!r.set) return std::clamp(strength, 0.0f, 4.0f);
    if (strength < r.speed_low) return 0;
    if (!(r.speed_high > r.speed_low)) return r.volume_high;
    const float t = std::min(1.0f, (strength - r.speed_low) / (r.speed_high - r.speed_low));
    return r.volume_low + (r.volume_high - r.volume_low) * t;
}

const SurfaceProfileDesc* SurfaceTable::profile(std::string_view surface, SurfaceKind kind) const noexcept {
    const auto i = static_cast<std::size_t>(kind);
    if (i >= kSurfaceKinds) return nullptr;
    if (const SurfaceDesc* s = find(surface); s != nullptr && !s->kinds[i].empty()) return &s->kinds[i];
    if (const SurfaceDesc* d = find(default_surface); d != nullptr && !d->kinds[i].empty()) return &d->kinds[i];
    return nullptr;
}

bool surface_table_from_json(const Value& doc, SurfaceTable& out, std::string& error) {
    out = SurfaceTable{};
    const Value* format = doc.type() == core::json::Type::Object ? doc.find("format") : nullptr;
    const Value* version = doc.type() == core::json::Type::Object ? doc.find("version") : nullptr;
    if (core::newer_format(doc, kSurfaceTableFormat, error)) return false;
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != kSurfaceTableFormat || version == nullptr || !version->is_number() || version->as_double() != 1) {
        error = "not a jage-audio-surfaces document of version 1";
        return false;
    }
    for (const auto& [key, value] : doc.as_object()) {
        if (key == "format" || key == "version") continue;
        if (key == "default") {
            if (value.type() != core::json::Type::String) { error = "default is a surface id"; return false; }
            out.default_surface = value.as_string();
        } else if (key == "kinds") {
            if (value.type() != core::json::Type::Object) { error = "kinds is an object of {speed: [low, high], volume: [low, high]} by kind"; return false; }
            for (const auto& [kind_name, range] : value.as_object()) {
                SurfaceKind kind{};
                if (!surface_kind_from_name(kind_name, kind)) { error = "kinds: unknown kind " + kind_name; return false; }
                SurfaceKindRange& r = out.kinds[static_cast<std::size_t>(kind)];
                const auto pair = [&](std::string_view field, float& lo, float& hi, double high) {
                    const Value* v = range.find(field);
                    if (v == nullptr) return true;
                    if (v->type() != core::json::Type::Array || v->as_array().size() != 2) return false;
                    return number_in(&v->as_array()[0], 0, high, lo) && number_in(&v->as_array()[1], 0, high, hi) && hi >= lo;
                };
                if (range.type() != core::json::Type::Object || !pair("speed", r.speed_low, r.speed_high, 1000) || !pair("volume", r.volume_low, r.volume_high, 4)) {
                    error = "kinds." + kind_name + ": speed and volume are [low, high] with low at most high, speeds 0 to 1000 m/s, volumes 0 to 4";
                    return false;
                }
                r.set = true;
            }
        } else if (key == "surfaces") {
            if (value.type() != core::json::Type::Array) { error = "surfaces is a list"; return false; }
            for (const Value& sv : value.as_array()) {
                const Value* id = sv.type() == core::json::Type::Object ? sv.find("id") : nullptr;
                if (id == nullptr || id->type() != core::json::Type::String || id->as_string().empty()) { error = "a surface needs id"; return false; }
                if (out.find(id->as_string()) != nullptr) { error = "surface " + id->as_string() + " appears twice"; return false; }
                SurfaceDesc s;
                s.id = id->as_string();
                for (const auto& [kind_name, prof] : sv.as_object()) {
                    if (kind_name == "id") continue;
                    SurfaceKind kind{};
                    if (!surface_kind_from_name(kind_name, kind)) { error = "surface " + s.id + ": unknown kind " + kind_name; return false; }
                    if (!profile_from(prof, s.kinds[static_cast<std::size_t>(kind)], "surface " + s.id + "." + kind_name, error)) return false;
                }
                out.surfaces.push_back(std::move(s));
            }
        } else {
            error = "unknown member " + key;
            return false;
        }
    }
    if (!out.default_surface.empty() && out.find(out.default_surface) == nullptr) { error = "default " + out.default_surface + " is not one of the surfaces"; return false; }
    return true;
}

Value surface_table_to_json(const SurfaceTable& t) {
    Object o;
    o.emplace_back("format", std::string(kSurfaceTableFormat));
    o.emplace_back("version", 1);
    o.emplace_back("default", t.default_surface);
    Object kinds;
    for (std::size_t i = 0; i < kSurfaceKinds; ++i) {
        const SurfaceKindRange& r = t.kinds[i];
        if (!r.set) continue;
        Object k;
        k.emplace_back("speed", Value(Array{Value(static_cast<double>(r.speed_low)), Value(static_cast<double>(r.speed_high))}));
        k.emplace_back("volume", Value(Array{Value(static_cast<double>(r.volume_low)), Value(static_cast<double>(r.volume_high))}));
        kinds.emplace_back(std::string(kKindNames[i]), Value(std::move(k)));
    }
    o.emplace_back("kinds", Value(std::move(kinds)));
    Array surfaces;
    for (const SurfaceDesc& s : t.surfaces) {
        Object x;
        x.emplace_back("id", s.id);
        for (std::size_t i = 0; i < kSurfaceKinds; ++i)
            if (!s.kinds[i].empty()) x.emplace_back(std::string(kKindNames[i]), profile_value(s.kinds[i]));
        surfaces.emplace_back(std::move(x));
    }
    o.emplace_back("surfaces", Value(std::move(surfaces)));
    return Value(std::move(o));
}

bool load_surface_table(std::string_view project, std::uint64_t asset, std::string& error) {
    std::string path;
    if (asset == 0) {
        if (!project_asset_file(project, kSurfaceTableDocument.substr(7), path, error)) return false;
    } else {
        std::string manifest_path;
        assets::Manifest manifest;
        if (!project_manifest_file(project, manifest_path, error) || !manifest.load(manifest_path)) { if (error.empty()) error = "the project's manifest does not load"; return false; }
        const assets::ManifestEntry* entry = manifest.find(assets::AssetId{asset});
        if (entry == nullptr) { error = "no asset " + assets::AssetId{asset}.str() + " in the manifest"; return false; }
        if (!project_asset_file(project, entry->path, path, error)) return false;
    }
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + path; return false; }
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = path + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    SurfaceTable t;
    if (!surface_table_from_json(doc, t, error)) { error = path + ": " + error; return false; }
    set_surface_table(t, asset, project);
    return true;
}

// Read on any thread; a group that does not load is left out, and set_surface_table says why.
void read_surface_groups(const SurfaceTable& table, std::string_view project, const ClipPolicy& policy, std::vector<std::pair<std::uint64_t, SoundGroupDesc>>& out) {
    const std::string folder(project);
    std::optional<assets::Manifest> manifest;
    std::vector<std::string> seen;
    for (const SurfaceDesc& sd : table.surfaces)
        for (const SurfaceProfileDesc& p : sd.kinds)
            for (const SurfaceStop& st : p.stops) {
                const bool file = st.group.ends_with(".soundgroup.json");
                if ((!file && !hex16(st.group)) || std::ranges::find(seen, st.group) != seen.end()) continue;
                seen.push_back(st.group);
                std::string error, relative = st.group, path, text;
                std::uint64_t key = core::fnv1a64(folder + "|" + st.group);
                if (!file) {
                    if (!manifest) {
                        manifest.emplace();
                        if (std::string at; !project_manifest_file(folder, at, error) || !manifest->load(at)) return;
                    }
                    const assets::ManifestEntry* entry = manifest->find(assets::AssetId::parse(st.group));
                    if (entry == nullptr) continue;
                    relative = entry->path;
                    key = entry->id.value;
                }
                Value doc;
                core::json::ParseError pe;
                SoundGroupDesc g;
                if (project_asset_file(folder, relative, path, error) && platform::read_text(path, text) && core::json::parse(text, doc, pe) && group_from_json(doc, folder, policy, g, error))
                    out.emplace_back(key, std::move(g));
            }
}

void define_surface_groups(const std::vector<std::pair<std::uint64_t, SoundGroupDesc>>& groups) {
    const std::lock_guard lock(director_mutex());
    for (const auto& [key, group] : groups) {
        state().group_by_asset[key] = group.id;
        (void)engine().define_group(group);
    }
}

void set_surface_table(const SurfaceTable& table, std::uint64_t asset, std::string_view project) {
    const std::lock_guard lock(director_mutex());
    LoadedTable* t = table_of(asset);
    if (t == nullptr) { state().tables.push_back(LoadedTable{}); t = &state().tables.back(); }
    state().missing_groups.clear();
    t->asset = asset;
    t->project = std::string(project);
    t->table = table;
    // every stop's group defined now, so a clip that derives on the worker is made before the first event asks for it
    for (const SurfaceDesc& sd : t->table.surfaces)
        for (const SurfaceProfileDesc& p : sd.kinds)
            for (const SurfaceStop& st : p.stops)
                if (!st.group.empty()) (void)resolve_group(st.group, t->project);
}

void clear_surface_tables() {
    const std::lock_guard lock(director_mutex());
    State& s = state();
    s.tables.clear();
    s.group_by_asset.clear();
    s.missing_groups.clear();
    s.warned.clear();
}

bool surface_table(std::uint64_t asset, SurfaceTable& out) {
    const std::lock_guard lock(director_mutex());
    const LoadedTable* t = table_of(asset);
    if (t == nullptr) return false;
    out = t->table;
    return true;
}

std::vector<SurfaceGroupCheck> check_surface_groups(std::uint64_t table) {
    const std::lock_guard lock(director_mutex());
    std::vector<SurfaceGroupCheck> out;
    const LoadedTable* t = table_of(table);
    if (t == nullptr) return out;
    for (const SurfaceDesc& sd : t->table.surfaces)
        for (std::size_t k = 0; k < kSurfaceKinds; ++k)
            for (std::uint32_t st = 0; st < 3; ++st) {
                const std::string& g = sd.kinds[k].stops[st].group;
                if (g.empty()) continue;
                out.push_back(SurfaceGroupCheck{sd.id, static_cast<SurfaceKind>(k), st, g, engine().group(resolve_group(g, t->project)) != nullptr});
            }
    return out;
}

void SurfaceContact::include(schema::StringId s, float w) noexcept {
    if (!std::isfinite(w) || w <= 0) return;
    for (std::uint32_t i = 0; i < count; ++i)
        if (surface[i] == s) { weight[i] += w; return; }
    if (count == kMaxContactSurfaces) return;
    surface[count] = s;
    weight[count++] = w;
}

SurfaceContact surface_contact_of_material(std::uint64_t material) {
    SurfaceContact c;
    c.include(physics::material_values(material).surface, 1);
    return c;
}

SurfaceContact surface_contact_at(ecs::World& world, Vec3 position, ecs::Entity ignore, ecs::Entity ignore_below) {
    physics::Hit hit;
    physics::QueryFilter f;
    f.ignore = ignore;
    f.ignore_below = ignore_below;
    if (!physics::raycast(world, {position.x, position.y + kRayAbove, position.z}, {0, -1, 0}, kRayLength, hit, f)) return {};
    const physics::MaterialAt at = physics::material_of(world, hit);
    if (!hit.entity.valid()) {
        // a static block: terrain answers with its blend when the quad's material is one of it
        const SurfaceContact blend = terrain_contact(world, hit.point);
        const physics::TerrainMaterials tm = physics::terrain_materials(world, static_cast<double>(hit.point.x), static_cast<double>(hit.point.z));
        for (std::uint32_t i = 0; i < tm.count && i < 4; ++i)
            if (tm.material[i] == at.material && blend.count > 0) return blend;
    }
    SurfaceContact c;
    c.include(at.values.surface, 1);
    return c;
}

void raise_surface_event(ecs::World& world, const SurfaceEventDesc& event) {
    const std::lock_guard lock(director_mutex());
    SurfaceWorld& sw = world_state(world);
    raise(sw, event.kind, event.contact, event.position, event.strength, event.volume, event.entity, event.step, event.table);
    state().pending.back().event.moisture = event.moisture;
}

std::uint32_t play_surface_event(const SurfaceEventDesc& event) {
    const std::lock_guard lock(director_mutex());
    if (!engine().running() && !engine().opening()) return 0;
    LoadedTable* t = table_of(event.table);
    if (t == nullptr) t = table_of(0);
    const float volume = t != nullptr ? t->table.volume(event.kind, event.strength) * std::max(0.0f, finite_or(event.volume, 0)) : 1.0f;
    return play_now(event, volume);
}

void set_surface_moisture(float moisture) {
    const std::lock_guard lock(director_mutex());
    state().moisture = std::isfinite(moisture) ? std::clamp(moisture, 0.0f, 1.0f) : 0.0f;
}

float surface_moisture() {
    const std::lock_guard lock(director_mutex());
    return state().moisture;
}

void queue_foot_event(ecs::World& world, std::uint64_t entity, std::uint32_t tick) {
    const std::lock_guard lock(director_mutex());
    EntityState& es = world_state(world).entities[entity];
    if (es.has_tick && tick <= es.foot_tick) return;
    es.has_tick = true;
    es.foot_tick = tick;
    ++es.foot_pending;
}

void report_foot_contacts(ecs::World& world, std::uint64_t entity, float left, float right) {
    const std::lock_guard lock(director_mutex());
    EntityState& es = world_state(world).entities[entity];
    const float now[2] = {finite_or(left, 0), finite_or(right, 0)};
    for (int side = 0; side < 2; ++side) {
        if (now[side] > 0.5f && es.contact[static_cast<std::size_t>(side)] <= 0.5f) ++es.rises;
        es.contact[static_cast<std::size_t>(side)] = now[side];
    }
}

void surfaces_frame(ecs::World& world, std::uint64_t step, double seconds) {
    const std::lock_guard lock(director_mutex());
    Engine& e = engine();
    State& s = state();
    if (!e.running() && !e.opening()) { std::erase_if(s.pending, [&](const Pending& p) { return p.world == world.id(); }); return; }
    JAGE_PROFILE_ZONE("audio.surfaces", "audio");
    SurfaceWorld& sw = world_state(world);
    if (step < sw.step) {
        // the world was restored to an earlier step: its steps are new ones
        sw.last_step = std::min(sw.last_step, step);
        for (auto& [id, es] : sw.entities) es.has_tick = false;
    }
    sw.step = step;
    ++sw.frame;
    const LoadedTable* project_table = table_of(0);
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<SurfaceFootsteps>()}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) {
            const auto feet = v.get_read<SurfaceFootsteps>();
            const auto entities = v.entities();
            const auto* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
            for (std::uint32_t i = 0; i < v.count; ++i) {
                if (!v.enabled(i)) continue;
                const SurfaceFootsteps& f = feet[i];
                const std::uint64_t id = entities[i].id();
                const Vec3 at = l2w != nullptr ? l2w[i].position() : Vec3{};
                EntityState& es = sw.entities[id];
                es.seen = sw.frame;
                const auto* motor = world.get_read<physics::CharacterMotor>(entities[i]);
                const CharacterMotion motion = es.follower.look(world, entities[i], motor, at, seconds);
                const SurfaceKind kind = motor != nullptr && motion.planar > motor->walk_speed ? SurfaceKind::FootstepRun : SurfaceKind::FootstepWalk;
                std::uint32_t steps = 0;
                if (f.source == FootstepSource::Stride) {
                    if (motion.grounded) {
                        const float stride = std::max(0.05f, kind == SurfaceKind::FootstepRun ? f.run_stride : f.walk_stride);
                        if (motion.moved <= stride) es.stride += motion.moved;
                        if (es.stride >= stride) { es.stride = std::fmod(es.stride, stride); steps = 1; }
                    }
                } else if (f.source == FootstepSource::Events) {
                    steps = es.foot_pending;
                } else {
                    steps = es.rises;
                }
                es.foot_pending = 0;
                es.rises = 0;
                // a rollback takes a predicted landing back: the count falls, and its confirmation is the landing already heard
                const double now = e.time();
                const bool landed = motion.motor && es.seen_landings && static_cast<std::int32_t>(motion.landings - es.landings) > 0 &&
                                    (static_cast<std::int32_t>(motion.landings - es.heard_landing) > 0 || now - es.heard_at > kSameLanding);
                if (landed) { es.heard_landing = motion.landings; es.heard_at = now; }
                const bool wet = (steps || landed) && water_steps(world, entities[i], steps);
                if (wet) steps = 0;
                SurfaceContact contact;
                bool have = false;
                for (std::uint32_t k = 0; k < steps; ++k) {
                    if (!have) { contact = contact_for(world, entities[i], motor, motion.followed, at); have = true; }
                    raise(sw, kind, contact, at, f.volume, 1, id, step, f.table.id);
                }
                if (motor != nullptr) {
                    if (landed && !wet) {
                        if (!have) { contact = contact_for(world, entities[i], motor, motion.followed, at); have = true; }
                        raise(sw, SurfaceKind::Land, contact, at, motion.land_speed, f.volume, id, step, f.table.id);
                    }
                    es.landings = motion.landings;
                    es.seen_landings = true;
                }
            }
        }
        std::erase_if(sw.entities, [&](const auto& kv) { return kv.second.seen != sw.frame && kv.second.foot_pending == 0 && kv.second.rises == 0 && kv.second.seen != 0; });
    }
    if (project_table != nullptr) {
        if (!sw.log_set && !physics::contact_log_chosen(world)) physics::set_contact_log(world, e.desc().contact_log);
        sw.log_set = true;
        read_impacts(world, sw);
        update_slides(world, sw, *project_table);
    }
    // the frame's events in a fixed order, the strongest within the budget
    std::vector<Pending> mine;
    for (auto it = s.pending.begin(); it != s.pending.end();) {
        if (it->world == world.id()) { mine.push_back(std::move(*it)); it = s.pending.erase(it); }
        else ++it;
    }
    s.raised_events += mine.size();
    std::sort(mine.begin(), mine.end(), [](const Pending& a, const Pending& b) {
        if (a.event.step != b.event.step) return a.event.step < b.event.step;
        if (a.event.entity != b.event.entity) return a.event.entity < b.event.entity;
        if (a.event.kind != b.event.kind) return a.event.kind < b.event.kind;
        return a.order < b.order;
    });
    for (Pending& p : mine) {
        const LoadedTable* t = table_of(p.event.table);
        if (t == nullptr) t = project_table;
        p.volume = t != nullptr ? t->table.volume(p.event.kind, p.event.strength) * std::max(0.0f, finite_or(p.event.volume, 0)) : 0.0f;
    }
    std::erase_if(mine, [](const Pending& p) { return !(p.volume > 0); });
    const std::size_t budget = e.desc().surface_events_per_frame;
    std::vector<std::size_t>& picked = s.picked;
    picked.clear();
    for (std::size_t i = 0; i < mine.size(); ++i) picked.push_back(i);
    if (mine.size() > budget) {
        std::stable_sort(picked.begin(), picked.end(), [&](std::size_t a, std::size_t b) { return mine[a].volume > mine[b].volume; });
        s.budget_dropped += mine.size() - budget;
        picked.resize(budget);
        std::sort(picked.begin(), picked.end());
    }
    core::counter("audio.surface_events", "audio", static_cast<std::int64_t>(picked.size()));
    for (const std::size_t i : picked) (void)play_now(mine[i].event, mine[i].volume);
}

std::vector<SurfaceEventRecord> recent_surface_events(double seconds) {
    const std::lock_guard lock(director_mutex());
    const double now = engine().time();
    std::vector<SurfaceEventRecord> out;
    for (const SurfaceEventRecord& r : state().recent) if (r.time >= now - seconds) out.push_back(r);
    return out;
}

Value surface_event_value(const SurfaceEventRecord& r) {
    Object o;
    o.emplace_back("time", r.time);
    o.emplace_back("kind", std::string(surface_kind_name(r.kind)));
    Array contact;
    for (std::uint32_t i = 0; i < r.contact.count; ++i) {
        Object c;
        c.emplace_back("surface", std::string(schema::intern_text(r.contact.surface[i])));
        c.emplace_back("weight", static_cast<double>(r.contact.weight[i]));
        contact.emplace_back(std::move(c));
    }
    o.emplace_back("contact", Value(std::move(contact)));
    o.emplace_back("position", Value(Array{Value(static_cast<double>(r.position.x)), Value(static_cast<double>(r.position.y)), Value(static_cast<double>(r.position.z))}));
    o.emplace_back("volume", static_cast<double>(r.volume));
    o.emplace_back("lowpass_hz", static_cast<double>(r.lowpass_hz));
    o.emplace_back("pitch", static_cast<double>(r.pitch));
    o.emplace_back("voices", static_cast<std::int64_t>(r.voices));
    o.emplace_back("overridden", r.overridden);
    return Value(std::move(o));
}

SurfaceZoneEffect surface_zone_effect(const ZoneFold& fold, std::span<const ZoneState> zones) noexcept {
    SurfaceZoneEffect out;
    float log_lp = 0, rest = 1, log_pitch = 0;
    for (std::size_t k = fold.zones.size(); k-- > 0;) {
        const ZoneWeight& zw = fold.zones[k];
        if (zw.zone >= zones.size()) continue;
        const ZoneState& z = zones[zw.zone];
        if ((z.behaviours & kZoneSurfaces) == 0) continue;
        if (out.override_surface.empty() && zw.weight >= 0.5f && !z.surface_override.empty()) out.override_surface = z.surface_override;
        const float e = zw.surfaces;
        out.volume_db += e * finite_or(z.surface_volume_db, 0);
        log_lp += e * std::log(z.surface_lowpass_hz > 0 ? std::min(z.surface_lowpass_hz, kLowpassOff) : kLowpassOff);
        log_pitch += e * std::log(std::clamp(finite_or(z.surface_pitch, 1), 0.25f, 4.0f));
        rest -= e;
    }
    const float lp = std::exp(log_lp + std::max(0.0f, rest) * std::log(kLowpassOff));
    out.lowpass_hz = lp >= kLowpassOff - 1 ? 0.0f : lp;
    out.pitch = std::exp(log_pitch);
    return out;
}

void surface_stats(Stats& s) {
    const std::lock_guard lock(director_mutex());
    const State& st = state();
    s.surface_raised = st.raised_events;
    s.surface_events = st.events;
    s.surface_played = st.played;
    s.surface_budget_dropped = st.budget_dropped;
    s.contacts_missed = st.contacts_missed;
}

bool surface_known(schema::StringId surface) {
    const std::lock_guard lock(director_mutex());
    const LoadedTable* t = table_of(0);
    return t == nullptr || t->table.find(schema::intern_text(surface)) != nullptr;
}

void link_surfaces() noexcept {}

namespace {
std::shared_ptr<void> attach_surfaces(sim::Simulation& simulation) {
    sim::System s = sim::declared("audio.surfaces");
    s.main = [](ecs::World& w, const sim::Tick& tick, void*) { surfaces_frame(w, tick.step, tick.dt); };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "audio", "audio.surfaces: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [](int* p) { delete p; });
}
const schema::Registration g_surface_hooks{[] {
    ecs::on_world_destroy(&forget_world);
    sim::register_world_systems(&attach_surfaces);
}};
}  // namespace

}  // namespace jage::audio

JAGE_SYSTEM("audio.surfaces", "audio") {
    s.group(jage::schema::SystemGroup::Presentation).order(600)
        .reads<jage::audio::SurfaceFootsteps, jage::audio::CharacterSoundProfile, jage::physics::CharacterMotor, jage::scene::LocalToWorld>()
        .reads<jage::scene::Transform, jage::water::Water, jage::water::LakeOutline, jage::water::Ocean, jage::weather::Weather, jage::weather::WeatherZone>()
        .doc("surface sounds once a frame: steps by stride, foot contact or animation event, landings, impacts from the contact log and slides of the active contacts, the strongest within surface_events_per_frame (manual 30)");
}
