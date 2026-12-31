// The animation functions of the script ABI (manual chapters 22 and 32): what Jage.Animation's Animator calls.
#include <algorithm>
#include <cstring>

#include "jage/animation/clip_solve.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::animation {
namespace {

using scripting::world_of;

struct Target {
    ecs::World* world = nullptr;
    ecs::Entity entity;
    std::shared_ptr<const Definition> def;
    AnimatorState* state = nullptr;
};
bool target(JageWorld* w, std::uint64_t entity, Target& t) {
    if (w == nullptr) return false;
    t.world = &world_of(w);
    t.entity = ecs::Entity::from_id(entity);
    if (!t.world->alive(t.entity) || !t.world->has<Animator>(t.entity)) return false;
    t.def = definition_of(*t.world, t.entity);
    if (!t.def) return false;
    t.state = state_of(*t.world, t.entity);
    if (t.state == nullptr) return false;
    if (t.state->graph != t.def->graph_id || t.state->layers.size() != t.def->graph.layers.size()) reset(*t.def, *t.state);
    return true;
}
std::string_view text(const char* s, std::uint32_t n) { return s != nullptr ? std::string_view(s, n) : std::string_view{}; }

std::int32_t anim_parameter(JageWorld* w, std::uint64_t e, const char* name, std::uint32_t length, std::uint32_t hash) {
    Target t;
    if (!target(w, e, t)) return -1;
    if (name != nullptr) return parameter_index(*t.def, text(name, length));
    for (std::size_t i = 0; i < t.def->graph.parameters.size(); ++i) if (string_to_hash(t.def->graph.parameters[i].name) == hash) return static_cast<std::int32_t>(i);
    return -1;
}
std::int32_t anim_set(JageWorld* w, std::uint64_t e, std::int32_t index, float value) {
    Target t;
    return target(w, e, t) && set_parameter(*t.def, *t.state, index, value) ? 1 : 0;
}
float anim_get(JageWorld* w, std::uint64_t e, std::int32_t index) {
    Target t;
    return target(w, e, t) ? parameter(*t.state, index) : 0.0f;
}
// the state a name or a hash means in a layer: its name, its full path ("Base Layer.Run") or its path inside the layer
std::string state_name(const Definition& d, int layer, const char* name, std::uint32_t length, std::uint32_t hash) {
    if (name != nullptr) return std::string(name, length);
    const Layer& l = d.graph.layers[static_cast<std::size_t>(layer)];
    for (const State& s : l.states) if (string_to_hash(s.name) == hash || string_to_hash(s.path) == hash) return s.path;
    return {};
}
std::int32_t anim_play(JageWorld* w, std::uint64_t e, const char* name, std::uint32_t length, std::uint32_t hash, std::int32_t layer, float time, float fade, std::int32_t fixed) {
    Target t;
    if (!target(w, e, t) || t.def->graph.layers.empty()) return 0;
    if (layer < 0 || static_cast<std::size_t>(layer) >= t.def->graph.layers.size()) layer = 0;
    const std::string state = state_name(*t.def, layer, name, length, hash);
    if (state.empty()) return 0;
    if (fade < 0) return play(*t.def, *t.state, layer, state, time) ? 1 : 0;
    return cross_fade(*t.def, *t.state, layer, state, fade, fixed != 0, time < 0 ? 0.0f : time) ? 1 : 0;
}
std::int32_t anim_state(JageWorld* w, std::uint64_t e, std::int32_t layer, std::int32_t next, std::uint32_t* hashes, float* values) {
    Target t;
    if (!target(w, e, t)) return 0;
    const std::span<const float> p(t.state->parameters.data(), t.state->parameters.size());
    const StateInfo i = next != 0 ? next_state(*t.def, *t.state, layer, p) : current_state(*t.def, *t.state, layer, p);
    if (hashes != nullptr) { hashes[0] = i.name_hash; hashes[1] = i.path_hash; hashes[2] = i.tag_hash; hashes[3] = i.loop ? 1u : 0u; }
    if (values != nullptr) { values[0] = static_cast<float>(i.normalized_time); values[1] = i.length; values[2] = i.speed; }
    return i.valid ? 1 : 0;
}
double anim_state_time(JageWorld* w, std::uint64_t e, std::int32_t layer, std::int32_t next) {
    Target t;
    if (!target(w, e, t)) return 0;
    if (layer < 0 || static_cast<std::size_t>(layer) >= t.state->layers.size()) return 0;
    const AnimatorLayerState& ls = t.state->layers[static_cast<std::size_t>(layer)];
    if (next != 0) return ls.next >= 0 ? normalized(ls.next_time) : 0;
    return ls.state >= 0 ? normalized(ls.time) : 0;
}
std::int32_t anim_layer(JageWorld* w, std::uint64_t e, const char* name, std::uint32_t length) {
    Target t;
    if (!target(w, e, t)) return -1;
    for (std::size_t i = 0; i < t.def->graph.layers.size(); ++i) if (t.def->graph.layers[i].name == text(name, length)) return static_cast<std::int32_t>(i);
    return -1;
}
float anim_layer_weight(JageWorld* w, std::uint64_t e, std::int32_t layer, float weight) {
    Target t;
    if (!target(w, e, t) || layer < 0 || static_cast<std::size_t>(layer) >= t.state->layers.size()) return 0;
    if (weight >= 0) set_layer(*t.state, layer, layer_on(*t.state, layer), weight);
    return layer_weight(*t.state, layer);
}
std::int32_t anim_layer_enabled(JageWorld* w, std::uint64_t e, std::int32_t layer, std::int32_t on) {
    Target t;
    if (!target(w, e, t) || layer < 0 || static_cast<std::size_t>(layer) >= t.state->layers.size()) return 0;
    if (on >= 0) set_layer(*t.state, layer, on != 0, layer_weight(*t.state, layer));
    return layer_on(*t.state, layer) ? 1 : 0;
}
std::int32_t anim_in_transition(JageWorld* w, std::uint64_t e, std::int32_t layer) {
    Target t;
    return target(w, e, t) && in_transition(*t.state, layer) ? 1 : 0;
}
std::uint32_t anim_hash(const char* s, std::uint32_t n) { return string_to_hash(text(s, n)); }
std::int32_t anim_bone(JageWorld* w, std::uint64_t e, const char* name, std::uint32_t length, float* out) {
    Target t;
    if (!target(w, e, t) || out == nullptr) return 0;
    const int bone = t.def->skeleton.find(text(name, length));
    const Pose local = last_pose(*t.world, t.entity);
    if (bone < 0 || local.size() != t.def->skeleton.size()) return 0;
    Pose model;
    t.def->skeleton.to_model(local, model);
    const Mat4 m = drawn_world(*t.world, t.entity) * matrix(model[static_cast<std::size_t>(bone)]);
    std::memcpy(out, m.m, sizeof m.m);
    return 1;
}
std::int32_t anim_counts(JageWorld* w, std::uint64_t e, std::uint32_t* counts) {
    Target t;
    if (!target(w, e, t) || counts == nullptr) return 0;
    std::uint32_t states = 0;
    for (const Layer& l : t.def->graph.layers) states += static_cast<std::uint32_t>(l.states.size());
    counts[0] = static_cast<std::uint32_t>(t.def->graph.parameters.size());
    counts[1] = static_cast<std::uint32_t>(t.def->graph.layers.size());
    counts[2] = states;
    return 1;
}
std::uint32_t anim_parameter_info(JageWorld* w, std::uint64_t e, std::int32_t index, char* out, std::uint32_t capacity, std::uint32_t* type) {
    Target t;
    if (!target(w, e, t) || index < 0 || static_cast<std::size_t>(index) >= t.def->graph.parameters.size()) return 0;
    const Parameter& p = t.def->graph.parameters[static_cast<std::size_t>(index)];
    if (type != nullptr) *type = static_cast<std::uint32_t>(p.type);
    return scripting::TextOutput{out, capacity, nullptr}.copy(p.name);
}
std::uint32_t anim_parameter_info_snapshot(JageWorld* w, std::uint64_t e, std::int32_t index, std::uint32_t* type, char** text) {
    if (text != nullptr) *text = nullptr;
    Target t;
    if (!target(w, e, t) || index < 0 || static_cast<std::size_t>(index) >= t.def->graph.parameters.size()) return 0;
    const Parameter& p = t.def->graph.parameters[static_cast<std::size_t>(index)];
    if (type != nullptr) *type = static_cast<std::uint32_t>(p.type);
    return scripting::TextOutput{nullptr, 0, text}.copy(p.name);
}
std::int32_t anim_reset(JageWorld* w, std::uint64_t e) {
    Target t;
    if (!target(w, e, t)) return 0;
    reset(*t.def, *t.state);
    return 1;
}
std::int32_t anim_step(JageWorld* w, std::uint64_t e, float dt) {
    Target t;
    if (!target(w, e, t)) return 0;
    return step_animator(*t.world, t.entity, static_cast<double>(dt)) ? 1 : 0;
}

std::uint32_t anim_layer_name(JageWorld* w, std::uint64_t e, std::int32_t layer, char* out, std::uint32_t capacity) {
    Target t;
    if (!target(w, e, t) || layer < 0 || static_cast<std::size_t>(layer) >= t.def->graph.layers.size()) return 0;
    const std::string& n = t.def->graph.layers[static_cast<std::size_t>(layer)].name;
    return scripting::TextOutput{out, capacity, nullptr}.copy(n);
}
std::uint32_t anim_layer_name_snapshot(JageWorld* w, std::uint64_t e, std::int32_t layer, char** text) {
    if (text != nullptr) *text = nullptr;
    Target t;
    if (!target(w, e, t) || layer < 0 || static_cast<std::size_t>(layer) >= t.def->graph.layers.size()) return 0;
    const std::string& n = t.def->graph.layers[static_cast<std::size_t>(layer)].name;
    return scripting::TextOutput{nullptr, 0, text}.copy(n);
}
std::int32_t anim_has_state(JageWorld* w, std::uint64_t e, std::int32_t layer, std::uint32_t hash) {
    Target t;
    if (!target(w, e, t) || layer < 0 || static_cast<std::size_t>(layer) >= t.def->graph.layers.size()) return 0;
    return state_name(*t.def, layer, nullptr, 0, hash).empty() ? 0 : 1;
}
std::uint64_t anim_bone_entity(JageWorld* w, std::uint64_t e, const char* slot, std::uint32_t length) {
    Target t;
    if (!target(w, e, t)) return 0;
    return bone_entity(*t.world, t.entity, text(slot, length)).id();
}

std::int32_t anim_traversal_find(JageWorld* w, std::uint64_t e, const float* forward, std::int32_t start, std::uint64_t* ids, float* values) {
    if (w == nullptr || forward == nullptr) return -1;
    ecs::World& world = world_of(w);
    const ecs::Entity entity = ecs::Entity::from_id(e);
    if (!world.alive(entity)) return -1;
    const Vec3 look{forward[0], forward[1], forward[2]};
    const TraversalFind f = start != 0 ? start_traversal(world, entity, look) : find_traversal(world, entity, look);
    if (ids != nullptr) {
        ids[0] = f.obstacle.id();
        ids[1] = f.body.id();
        ids[2] = f.stable_id;
        for (std::uint32_t i = 0; i < 4; ++i) ids[3 + i] = i < f.target_count ? f.targets[i].name.hash : 0;
    }
    if (values != nullptr) {
        float* v = values;
        for (const Vec3 x : {f.edge, f.top_normal, f.landing, f.face_point, f.face_normal, f.direction}) { *v++ = x.x; *v++ = x.y; *v++ = x.z; }
        for (const float x : {f.height, f.depth, f.clearance, f.face_distance, f.landing_found ? 1.0f : 0.0f, static_cast<float>(f.axis), f.asked, static_cast<float>(f.target_count)}) *v++ = x;
        for (std::uint32_t i = 0; i < 4; ++i) {
            const TraversalPoint p = i < f.target_count ? f.targets[i] : TraversalPoint{};
            for (const float x : {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w}) *v++ = x;
        }
    }
    return static_cast<std::int32_t>(f.action) | static_cast<std::int32_t>(f.refusal) << 8;
}
std::int32_t anim_traversal_cancel(JageWorld* w, std::uint64_t e) {
    if (w == nullptr) return 0;
    ecs::World& world = world_of(w);
    const ecs::Entity entity = ecs::Entity::from_id(e);
    return world.alive(entity) && cancel_traversal(world, entity) ? 1 : 0;
}
std::uint32_t anim_traversal_events(JageWorld* w, std::uint64_t e, std::uint32_t* out, std::uint32_t capacity) {
    if (w == nullptr) return 0;
    ecs::World& world = world_of(w);
    const ecs::Entity entity = ecs::Entity::from_id(e);
    const TraversalState* s = world.alive(entity) ? world.get_read<TraversalState>(entity) : nullptr;
    if (s == nullptr) return 0;
    const auto n = static_cast<std::uint32_t>(s->events.size());
    for (std::uint32_t i = 0; i < n && i < capacity && out != nullptr; ++i) {
        out[3 * i] = static_cast<std::uint32_t>(s->events[i].kind);
        out[3 * i + 1] = static_cast<std::uint32_t>(s->events[i].action);
        out[3 * i + 2] = static_cast<std::uint32_t>(s->events[i].refusal);
    }
    return n;
}

std::uint32_t anim_clip_contacts(const char* request, std::uint32_t length, char** text) {
    if (text != nullptr) *text = nullptr;
    core::json::Value asked;
    core::json::ParseError error;
    if (request != nullptr && !core::json::parse({request, length}, asked, error)) asked = {};
    return scripting::TextOutput{nullptr, 0, text}.copy(core::json::write(clip_request(asked)));
}
std::int32_t move_put(JageWorld* w, std::uint64_t e, std::uint64_t modifier, const float* values, std::uint32_t seed) {
    if (w == nullptr) return 0;
    PutOptions o;
    if (values != nullptr) o.strength = values[0], o.direction = values[1];
    o.seed = seed;
    return put_modifier(world_of(w), ecs::Entity::from_id(e), modifier, o) ? 1 : 0;
}
std::int32_t move_react(JageWorld* w, std::uint64_t e, std::uint64_t modifier, const float* values, std::int32_t from, std::uint32_t seed) {
    if (w == nullptr || values == nullptr) return 0;
    const Vec3 at{values[0], values[1], values[2]};
    const ReactOptions o{.strength = values[3], .seed = seed};
    const ecs::Entity figure = ecs::Entity::from_id(e);
    return (from != 0 ? react_from(world_of(w), figure, modifier, at, o) : react(world_of(w), figure, modifier, at, o)) ? 1 : 0;
}
std::int32_t move_break_off(JageWorld* w, std::uint64_t e) { return w != nullptr && break_off(world_of(w), ecs::Entity::from_id(e)) ? 1 : 0; }
std::int32_t move_strength(JageWorld* w, std::uint64_t e, std::uint64_t modifier, float strength) {
    return w != nullptr && set_modifier_strength(world_of(w), ecs::Entity::from_id(e), modifier, strength) ? 1 : 0;
}
std::int32_t move_take(JageWorld* w, std::uint64_t e, std::uint64_t modifier) {
    return w != nullptr && take_modifier(world_of(w), ecs::Entity::from_id(e), modifier) ? 1 : 0;
}
float move_share(JageWorld* w, std::uint64_t e, std::uint64_t modifier) {
    if (w == nullptr) return -1;
    const ecs::World& world = world_of(w);
    const ecs::Entity figure = ecs::Entity::from_id(e);
    const MoveModifiers* m = world.alive(figure) ? world.get_read<MoveModifiers>(figure) : nullptr;
    if (m == nullptr || std::none_of(m->active.begin(), m->active.end(), [&](const ActiveModifier& a) { return a.modifier.id == modifier; })) return -1;
    return modifier_strength(world, figure, modifier);
}
std::uint32_t move_signals(JageWorld* w, std::uint64_t* after, std::uint64_t* names, float* values, std::uint32_t capacity) {
    if (w == nullptr || after == nullptr) return 0;
    const std::vector<SignalShown> shown = signals_shown(world_of(w), *after);
    const auto count = static_cast<std::uint32_t>(shown.size());
    if (count == 0 || count > capacity || names == nullptr || values == nullptr) return count;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        names[2 * i] = shown[i].figure.id();
        names[2 * i + 1] = shown[i].name.hash;
        values[3 * i] = shown[i].value;
        values[3 * i + 1] = shown[i].weight;
        values[3 * i + 2] = shown[i].begins ? 1.0f : 0.0f;
    }
    *after = shown.back().number;
    return count;
}

void fill(JageApi& t) {
    t.anim_parameter = &anim_parameter;
    t.anim_set = &anim_set;
    t.anim_get = &anim_get;
    t.anim_play = &anim_play;
    t.anim_state = &anim_state;
    t.anim_layer = &anim_layer;
    t.anim_layer_weight = &anim_layer_weight;
    t.anim_layer_enabled = &anim_layer_enabled;
    t.anim_in_transition = &anim_in_transition;
    t.anim_hash = &anim_hash;
    t.anim_bone = &anim_bone;
    t.anim_counts = &anim_counts;
    t.anim_parameter_info = &anim_parameter_info;
    t.anim_parameter_info_snapshot = &anim_parameter_info_snapshot;
    t.anim_reset = &anim_reset;
    t.anim_step = &anim_step;
    t.anim_layer_name = &anim_layer_name;
    t.anim_layer_name_snapshot = &anim_layer_name_snapshot;
    t.anim_has_state = &anim_has_state;
    t.anim_bone_entity = &anim_bone_entity;
    t.anim_state_time = &anim_state_time;
    t.anim_traversal_find = &anim_traversal_find;
    t.anim_traversal_cancel = &anim_traversal_cancel;
    t.anim_traversal_events = &anim_traversal_events;
    t.anim_clip_contacts = &anim_clip_contacts;
    t.move_put = &move_put;
    t.move_strength = &move_strength;
    t.move_take = &move_take;
    t.move_share = &move_share;
    t.move_signals = &move_signals;
    t.move_react = &move_react;
    t.move_break_off = &move_break_off;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::animation
