#include "graph_places.hpp"
#include "jage/animation/animator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

#include "jage/animation/loop_time.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/scene/origin.hpp"

namespace jage::animation {
namespace {

constexpr std::int16_t kAnyBase = 1000;  // transition ids of any-state transitions

float param_of(std::span<const float> p, int i, float fallback = 0) { return i >= 0 && static_cast<std::size_t>(i) < p.size() ? p[static_cast<std::size_t>(i)] : fallback; }

// the layer whose machine a (synced) layer runs
const Layer& driving(const Graph& g, std::size_t layer) {
    const Layer& l = g.layers[layer];
    return l.synced_layer >= 0 && static_cast<std::size_t>(l.synced_layer) < g.layers.size() && l.synced_layer != static_cast<int>(layer) ? g.layers[static_cast<std::size_t>(l.synced_layer)] : l;
}
// The state under a number, null for none and for one past the end, as a state set from elsewhere can hold.
const State* state_at(const Graph& g, std::size_t layer, int state) {
    const Layer& l = driving(g, layer);
    return state >= 0 && static_cast<std::size_t>(state) < l.states.size() ? &l.states[static_cast<std::size_t>(state)] : nullptr;
}
int state_motion(const Graph& g, std::size_t layer, int state) {
    const Layer& l = g.layers[layer];
    if (state < 0) return -1;
    if (l.synced_layer >= 0) return static_cast<std::size_t>(state) < l.synced_motions.size() ? l.synced_motions[static_cast<std::size_t>(state)] : -1;
    return static_cast<std::size_t>(state) < l.states.size() ? l.states[static_cast<std::size_t>(state)].motion : -1;
}

// --- blend trees ----------------------------------------------------------------------------------
void weights_1d(const Motion& m, float p, std::vector<float>& w) {
    const std::size_t n = m.children.size();
    w.assign(n, 0.0f);
    if (n == 0) return;
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return m.children[a].threshold < m.children[b].threshold; });
    if (p <= m.children[order.front()].threshold) { w[order.front()] = 1; return; }
    if (p >= m.children[order.back()].threshold) { w[order.back()] = 1; return; }
    for (std::size_t k = 0; k + 1 < n; ++k) {
        const float a = m.children[order[k]].threshold, b = m.children[order[k + 1]].threshold;
        if (p < a || p > b) continue;
        const float u = b > a ? (p - a) / (b - a) : 0.0f;
        w[order[k]] = 1 - u;
        w[order[k + 1]] = u;
        return;
    }
}

float angle_of(float x, float y) { return static_cast<float>(core::detmath::atan2(static_cast<double>(y), static_cast<double>(x))); }

void weights_directional(const Motion& m, float px, float py, std::vector<float>& w) {
    const std::size_t n = m.children.size();
    w.assign(n, 0.0f);
    int centre = -1;
    std::vector<std::size_t> dirs;
    for (std::size_t i = 0; i < n; ++i) {
        const float* p = m.children[i].position;
        if (std::abs(p[0]) < 1e-5f && std::abs(p[1]) < 1e-5f) centre = static_cast<int>(i); else dirs.push_back(i);
    }
    const float len = std::sqrt(px * px + py * py);
    if (dirs.empty() || len < 1e-5f) { if (centre >= 0) w[static_cast<std::size_t>(centre)] = 1; else if (!dirs.empty()) w[dirs.front()] = 1; return; }
    std::stable_sort(dirs.begin(), dirs.end(), [&](std::size_t a, std::size_t b) { return angle_of(m.children[a].position[0], m.children[a].position[1]) < angle_of(m.children[b].position[0], m.children[b].position[1]); });
    const float ap = angle_of(px, py);
    // the two directions around the parameter's, then barycentric weights in the triangle with the centre
    std::size_t ia = dirs.back(), ib = dirs.front();
    for (std::size_t k = 0; k < dirs.size(); ++k) {
        const std::size_t a = dirs[k], b = dirs[(k + 1) % dirs.size()];
        const float aa = angle_of(m.children[a].position[0], m.children[a].position[1]);
        float ab = angle_of(m.children[b].position[0], m.children[b].position[1]);
        if (k + 1 == dirs.size()) ab += 6.2831853f;
        float x = ap;
        if (x < aa) x += 6.2831853f;
        if (x >= aa && x <= ab) { ia = a; ib = b; break; }
    }
    const float ax = m.children[ia].position[0], ay = m.children[ia].position[1], bx = m.children[ib].position[0], by = m.children[ib].position[1];
    const float det = ax * by - ay * bx;
    if (std::abs(det) < 1e-8f || ia == ib) {
        const float d = (ax * px + ay * py) / std::max(1e-8f, ax * ax + ay * ay);
        w[ia] = std::clamp(d, 0.0f, 1.0f);
        if (centre >= 0) w[static_cast<std::size_t>(centre)] = 1 - w[ia]; else w[ia] = 1;
        return;
    }
    float u = (px * by - py * bx) / det, v = (ax * py - ay * px) / det;
    u = std::max(0.0f, u); v = std::max(0.0f, v);
    float c = 1 - u - v;
    if (c < 0 || centre < 0) { const float s = u + v; u /= s; v /= s; c = 0; }
    w[ia] += u; w[ib] += v;
    if (centre >= 0) w[static_cast<std::size_t>(centre)] += c;
}

// gradient band interpolation (Johansen): Cartesian, or polar for the directional freeform tree
void weights_freeform(const Motion& m, float px, float py, bool polar, std::vector<float>& w) {
    const std::size_t n = m.children.size();
    w.assign(n, 0.0f);
    if (n == 0) return;
    if (n == 1) { w[0] = 1; return; }
    auto rel = [&](float ix, float iy, float jx, float jy, float& rx, float& ry) {
        if (!polar) { rx = jx - ix; ry = jy - iy; return; }
        const float li = std::sqrt(ix * ix + iy * iy), lj = std::sqrt(jx * jx + jy * jy);
        const float mean = (li + lj) * 0.5f;
        rx = mean > 1e-6f ? (lj - li) / mean : 0.0f;
        float da = (li > 1e-6f && lj > 1e-6f) ? angle_of(jx, jy) - angle_of(ix, iy) : 0.0f;
        while (da > 3.14159265f) da -= 6.2831853f;
        while (da < -3.14159265f) da += 6.2831853f;
        ry = da * 2.0f;
    };
    float total = 0;
    for (std::size_t i = 0; i < n; ++i) {
        float wi = 1;
        const float ix = m.children[i].position[0], iy = m.children[i].position[1];
        for (std::size_t j = 0; j < n && wi > 0; ++j) {
            if (i == j) continue;
            float ijx, ijy, ipx, ipy;
            rel(ix, iy, m.children[j].position[0], m.children[j].position[1], ijx, ijy);
            rel(ix, iy, px, py, ipx, ipy);
            const float d = ijx * ijx + ijy * ijy;
            if (d < 1e-10f) continue;
            wi = std::min(wi, std::clamp(1 - (ipx * ijx + ipy * ijy) / d, 0.0f, 1.0f));
        }
        w[i] = wi;
        total += wi;
    }
    if (total > 0) for (float& x : w) x /= total;
    else w[0] = 1;
}

void tree_weights(const Motion& m, std::span<const float> parameters, std::vector<float>& w) {
    const float px = param_of(parameters, m.param), py = param_of(parameters, m.param_y);
    switch (m.blend) {
        case BlendType::Simple1D: weights_1d(m, px, w); break;
        case BlendType::SimpleDirectional2D: weights_directional(m, px, py, w); break;
        case BlendType::FreeformDirectional2D: weights_freeform(m, px, py, true, w); break;
        case BlendType::FreeformCartesian2D: weights_freeform(m, px, py, false, w); break;
        case BlendType::Direct: {
            w.assign(m.children.size(), 0.0f);
            float sum = 0;
            for (std::size_t i = 0; i < m.children.size(); ++i) { w[i] = std::max(0.0f, param_of(parameters, m.children[i].direct_param)); sum += w[i]; }
            if (m.normalized_blend && sum > 1) for (float& x : w) x /= sum;
            break;
        }
    }
}

// the blend weights of every tree depth, reused between calls on a thread; a thread's start allocates nothing
constinit thread_local std::array<std::vector<float>, 17> t_tree_weights;

void collect(const Definition& d, int motion, std::span<const float> parameters, float weight, float time_scale, float cycle_offset, bool mirror, std::vector<ClipWeight>& out, int depth) {
    if (motion < 0 || static_cast<std::size_t>(motion) >= d.graph.motions.size() || weight <= 0 || depth > 16) return;
    const Motion& m = d.graph.motions[static_cast<std::size_t>(motion)];
    if (!m.is_tree()) {
        const int clip = d.motion_clip[static_cast<std::size_t>(motion)];
        if (clip >= 0) out.push_back(ClipWeight{clip, weight, time_scale, cycle_offset, mirror});
        return;
    }
    std::vector<float>& w = t_tree_weights[static_cast<std::size_t>(depth)];
    tree_weights(m, parameters, w);
    for (std::size_t i = 0; i < m.children.size(); ++i) {
        if (w[i] <= 0) continue;
        const BlendChild& c = m.children[i];
        collect(d, static_cast<int>(c.motion), parameters, weight * w[i], time_scale * c.time_scale, cycle_offset + c.cycle_offset, mirror != c.mirror, out, depth + 1);
    }
}

bool condition_holds(const Condition& c, std::span<const float> p, const Graph& g) {
    if (c.param < 0) return false;
    const float v = param_of(p, c.param);
    const ParameterType t = g.parameters[static_cast<std::size_t>(c.param)].type;
    switch (c.mode) {
        case ConditionMode::If: return v != 0;
        case ConditionMode::IfNot: return v == 0;
        case ConditionMode::Greater: return v > c.threshold;
        case ConditionMode::Less: return v < c.threshold;
        case ConditionMode::Equals: return t == ParameterType::Int ? jage::core::saturate_cast<long>(std::round(v)) == jage::core::saturate_cast<long>(std::round(c.threshold)) : v == c.threshold;
        case ConditionMode::NotEqual: return t == ParameterType::Int ? jage::core::saturate_cast<long>(std::round(v)) != jage::core::saturate_cast<long>(std::round(c.threshold)) : v != c.threshold;
    }
    return false;
}

void consume_triggers(const Transition& t, std::span<float> p, const Graph& g) {
    for (const Condition& c : t.conditions)
        if (c.param >= 0 && g.parameters[static_cast<std::size_t>(c.param)].type == ParameterType::Trigger && static_cast<std::size_t>(c.param) < p.size()) p[static_cast<std::size_t>(c.param)] = 0;
}

float state_speed(const State& s, std::span<const float> p) { return s.speed * (s.speed_param >= 0 ? param_of(p, s.speed_param, 1) : 1.0f); }

float state_length(const Definition& d, std::size_t layer, int state, std::span<const float> p) {
    return d.motion_length(state_motion(d.graph, layer, state), p);
}
// the seconds a state lasts at its speed: what a normalised transition duration and StateInfo.length measure
float effective_length(const Definition& d, std::size_t layer, int state, std::span<const float> p) {
    const State* st = state_at(d.graph, layer, state);
    return st != nullptr ? state_length(d, layer, state, p) / std::max(1e-4f, std::abs(state_speed(*st, p))) : 1.0f;
}

// a state's time at the render alpha: an exact time plus the loops a frame interpolates ahead of it
struct StateTime { LoopTime at; double ahead = 0; };

// a clip's phase in loops: a looping clip wraps in double from the clamped local time, any other plays the whole normalised time
double clip_phase(const Clip& clip, StateTime time, float state_offset, float tree_offset) {
    const double offsets = static_cast<double>(state_offset) + static_cast<double>(tree_offset) + static_cast<double>(clip.settings.cycle_offset);
    if (!clip.settings.loop) return normalized(time.at) + time.ahead + offsets;
    const double u = local_time(time.at) + time.ahead + offsets;
    return u - std::floor(u);
}

constinit thread_local std::vector<ClipWeight> t_loop_weights, t_length_weights, t_tick_weights, t_state_weights;
constinit thread_local std::vector<const ClipEvent*> t_events;
constinit thread_local std::vector<Transition> t_solo;
constinit thread_local std::vector<int> t_chain;

bool loops(const Definition& d, std::size_t layer, int state, std::span<const float> p) {
    std::vector<ClipWeight>& cw = t_loop_weights;
    cw.clear();
    collect(d, state_motion(d.graph, layer, state), p, 1, 1, 0, false, cw, 0);
    for (const ClipWeight& c : cw) if (d.clips[static_cast<std::size_t>(c.clip)].settings.loop) return true;
    return false;
}

// a transition fires: exit time crossed (when it has one) and every condition holds; no condition and no exit time never fires
bool fires(const Transition& t, const Graph& g, std::span<const float> p, LoopTime from, LoopTime to, bool looping) {
    if (t.mute) return false;
    if (!t.has_exit_time && t.conditions.empty()) return false;
    for (const Condition& c : t.conditions) if (!condition_holds(c, p, g)) return false;
    if (!t.has_exit_time) return true;
    if (t.exit_time < 1 && looping) {
        // the fractional exit time in every loop, exactly: the span reaches the next k + exit_time after `from`
        if (!earlier(from, to)) return from == to && from == LoopTime{} && t.exit_time == 0;
        const LoopStep span = loop_span(to, from);
        const std::uint64_t ahead = loop_fraction(static_cast<double>(t.exit_time)) - from.fraction;
        return span.whole >= 1 || (ahead != 0 && span.fraction >= ahead);
    }
    const LoopTime exit = loop_time(static_cast<double>(t.exit_time));
    return earlier(from, exit) && !earlier(to, exit);
}

std::span<const Transition> soloed(const std::vector<Transition>& ts, std::vector<Transition>& scratch) {
    bool any = false;
    for (const Transition& t : ts) any = any || t.solo;
    if (!any) return ts;
    scratch.clear();
    for (const Transition& t : ts) if (t.solo) scratch.push_back(t);
    return scratch;
}

// the state a destination enters: a state, a machine's entry, or an exit up the machines
int enter(const Layer& l, const Graph& g, std::span<float> p, int target, int from_machine, int depth = 0) {
    if (depth > 32) return -1;
    if (target >= 0) return target;
    if (target <= -2) {
        const Machine& m = l.machines[static_cast<std::size_t>(-2 - target)];
        std::vector<Transition> scratch;  // entries are rare: a machine entered, not every tick
        for (const Transition& t : soloed(m.entry, scratch)) {
            if (t.mute) continue;
            bool ok = true;
            for (const Condition& c : t.conditions) ok = ok && condition_holds(c, p, g);
            if (!ok) continue;
            consume_triggers(t, p, g);
            return enter(l, g, p, t.target, -2 - target, depth + 1);
        }
        return m.default_state;
    }
    // exit: the parent machine's transitions from this machine, else the parent's entry
    const Machine& from = l.machines[static_cast<std::size_t>(std::max(0, from_machine))];
    if (from.parent < 0) return enter(l, g, p, -2, 0, depth + 1);
    const Machine& parent = l.machines[static_cast<std::size_t>(from.parent)];
    for (const auto& [c, ts] : parent.machine_transitions) {
        if (c != from_machine) continue;
        for (const Transition& t : ts) {
            if (t.mute) continue;
            bool ok = true;
            for (const Condition& cd : t.conditions) ok = ok && condition_holds(cd, p, g);
            if (!ok) continue;
            consume_triggers(t, p, g);
            return enter(l, g, p, t.target, from.parent, depth + 1);
        }
    }
    return enter(l, g, p, -2 - from.parent, from.parent, depth + 1);
}

LoopTime initial_time(const Definition& d, std::size_t layer, int state, std::span<const float> p, float fallback_offset) {
    if (state >= 0 && layer < d.graph.layers.size()) {
        const Layer& l = driving(d.graph, layer);
        if (static_cast<std::size_t>(state) < l.states.size()) {
            const State& st = l.states[static_cast<std::size_t>(state)];
            if (st.time_param >= 0) return loop_time(static_cast<double>(param_of(p, st.time_param)));
        }
    }
    return loop_time(static_cast<double>(fallback_offset));
}

void start_transition(const Definition& d, std::size_t layer, AnimatorLayerState& ls, std::span<const float> p, const Transition& t, int destination, std::int16_t id) {
    const float src_len = std::max(1e-4f, effective_length(d, layer, ls.state, p));
    ls.duration = t.fixed_duration ? t.duration : t.duration * src_len;
    if (destination >= 0) ++ls.entries;
    if (ls.duration <= 1e-6f || destination < 0) {
        if (destination >= 0) { ls.state = static_cast<std::int16_t>(destination); ls.time = initial_time(d, layer, destination, p, t.offset); ls.previous_time = ls.time; ls.loops = 0; }
        ls.next = -1; ls.transition = -1; ls.progress = 0; ls.frozen = -1; ls.frozen_weight = 0;
        return;
    }
    ls.next = static_cast<std::int16_t>(destination);
    ls.next_time = initial_time(d, layer, destination, p, t.offset);
    ls.previous_next_time = ls.next_time;
    ls.progress = 0;
    ls.previous_progress = 0;
    ls.transition = id;
}

const Transition* transition_of(const Layer& l, const AnimatorLayerState& ls, int source_state) {
    if (ls.transition < 0) return nullptr;
    if (ls.transition >= kAnyBase) {
        // any-state transitions of the machines from the root down to the state
        int index = ls.transition - kAnyBase;
        std::vector<int> chain;
        for (int m = source_state >= 0 ? l.states[static_cast<std::size_t>(source_state)].machine : 0; m >= 0; m = l.machines[static_cast<std::size_t>(m)].parent) chain.push_back(m);
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const Machine& m = l.machines[static_cast<std::size_t>(*it)];
            if (index < static_cast<int>(m.any_state.size())) return &m.any_state[static_cast<std::size_t>(index)];
            index -= static_cast<int>(m.any_state.size());
        }
        return nullptr;
    }
    if (source_state < 0) return nullptr;
    const State& s = l.states[static_cast<std::size_t>(source_state)];
    return static_cast<std::size_t>(ls.transition) < s.transitions.size() ? &s.transitions[static_cast<std::size_t>(ls.transition)] : nullptr;
}

// finds the first transition that fires among the any-state and the state's own; out: its id and destination
bool find_transition(const Definition& d, std::size_t layer, int state, std::span<float> p, LoopTime before, LoopTime after, int limit, std::int16_t& id, int& destination, const Transition*& chosen) {
    const Layer& l = driving(d.graph, layer);
    const bool looping = loops(d, layer, state, p);
    std::vector<int>& chain = t_chain;
    chain.clear();
    for (int m = state >= 0 ? l.states[static_cast<std::size_t>(state)].machine : 0; m >= 0; m = l.machines[static_cast<std::size_t>(m)].parent) chain.push_back(m);
    int any_index = 0;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const Machine& m = l.machines[static_cast<std::size_t>(*it)];
        for (std::size_t k = 0; k < m.any_state.size(); ++k, ++any_index) {
            const Transition& t = m.any_state[k];
            if (t.target == state && !t.can_transition_to_self) continue;
            if (!fires(t, d.graph, p, before, after, looping)) continue;
            id = static_cast<std::int16_t>(kAnyBase + any_index);
            destination = t.target;
            chosen = &t;
            return true;
        }
    }
    if (state < 0) return false;
    const State& s = l.states[static_cast<std::size_t>(state)];
    bool any_solo = false;
    for (const Transition& t : s.transitions) any_solo = any_solo || t.solo;
    for (std::size_t k = 0; k < s.transitions.size(); ++k) {
        if (limit >= 0 && static_cast<int>(k) >= limit) break;
        const Transition& t = s.transitions[k];
        if ((any_solo && !t.solo) || !fires(t, d.graph, p, before, after, looping)) continue;
        id = static_cast<std::int16_t>(k);
        destination = t.target;
        chosen = &t;
        return true;
    }
    return false;
}

}  // namespace

float Definition::motion_length(int motion, std::span<const float> parameters) const {
    std::vector<ClipWeight>& cw = t_length_weights;
    cw.clear();
    collect(*this, motion, parameters, 1, 1, 0, false, cw, 0);
    float len = 0, total = 0;
    for (const ClipWeight& c : cw) {
        const Clip& clip = clips[static_cast<std::size_t>(c.clip)];
        const float speed = std::max(1e-4f, std::abs(clip.settings.speed * c.time_scale));
        len += c.weight * clip.duration / speed;
        total += c.weight;
    }
    return total > 0 ? len / total : 1.0f;
}

void blend_weights(const Motion& tree, std::span<const float> parameters, std::vector<float>& out) { tree_weights(tree, parameters, out); }

void motion_weights(const Definition& d, int motion, std::span<const float> parameters, float weight, std::vector<ClipWeight>& out) {
    collect(d, motion, parameters, weight, 1, 0, false, out, 0);
}

std::shared_ptr<Definition> build_definition(const Graph& graph, std::uint64_t graph_id, const Skeleton& skeleton, std::span<const Clip* const> motion_clips, std::span<const AvatarMask* const> layer_masks, std::span<const std::pair<std::string, std::string>> slots) {
    auto d = std::make_shared<Definition>();
    d->graph = graph;
    d->graph_id = graph_id;
    d->skeleton = skeleton;
    for (const auto& p : graph.parameters) if (p.name.starts_with(":BlendShapes.")) d->has_properties = true;
    d->motion_clip.assign(graph.motions.size(), -1);
    for (std::size_t m = 0; m < graph.motions.size(); ++m) {
        if (graph.motions[m].is_tree() || graph.motions[m].clip.empty()) continue;
        const Clip* c = m < motion_clips.size() ? motion_clips[m] : nullptr;
        if (c == nullptr) { d->issues.push_back("motion " + graph.motions[m].name + ": clip " + graph.motions[m].clip + " missing"); continue; }
        d->motion_clip[m] = static_cast<int>(d->clips.size());
        auto& clip = d->clips.emplace_back(*c);
        // Keep one contribution per shape per clip, including document and cached clips.
        std::set<std::string> shapes;
        std::erase_if(clip.properties, [&](const PropertyTrack& track) {
            return track.path.starts_with(":BlendShapes.") && !shapes.insert(track.path).second;
        });
        d->has_properties = d->has_properties || !c->properties.empty();
        d->bindings.push_back(bind_clip(*c, skeleton));
        Pose ref = skeleton.rest;
        sample(*c, d->bindings.back(), 0, ref);
        d->references.push_back(std::move(ref));
        std::size_t bound = 0;
        for (const int b : d->bindings.back().bones) if (b >= 0) ++bound;
        if (bound == 0 && !c->bones.empty()) d->issues.push_back("clip " + c->name + ": none of its " + std::to_string(c->bones.size()) + " bones (" + c->bones.front() + " ...) is on the skeleton: name the entities below the Animator after the bones (model.place builds them from the model) or give it an avatar");
    }
    for (std::size_t li = 0; li < graph.layers.size(); ++li) {
        const auto& states = graph.layers[li].states;
        for (std::size_t i = 0; i < states.size(); ++i) {
            const State& st = states[i];
            if (st.distance.empty()) continue;
            const auto motion = static_cast<std::size_t>(st.motion);
            const int ci = motion < d->motion_clip.size() ? d->motion_clip[motion] : -1;
            std::string error = distance_issue(graph, li, st);
            if (error.empty() && ci >= 0) {
                const auto& clip = d->clips[static_cast<std::size_t>(ci)];
                if (clip.settings.loop || clip.settings.cycle_offset != 0 || st.cycle_offset != 0 || st.cycle_offset_param >= 0 || st.time_param >= 0)
                    error = "needs a one-shot clip without cycle offsets or a time parameter";
                else {
                    if (d->distances.empty()) d->distances.resize(states.size());
                    d->distances[i] = distance_curve(clip, st.distance, error);
                }
            }
            if (!error.empty()) d->issues.push_back("state " + st.name + " distance " + st.distance + ": " + error);
        }
    }
    for (const Layer& layer : graph.layers) for (const State& st : layer.states) d->has_parts = d->has_parts || !st.parts.empty();
    d->masks.resize(graph.layers.size());
    for (std::size_t l = 0; l < graph.layers.size(); ++l) {
        const AvatarMask* m = l < layer_masks.size() ? layer_masks[l] : nullptr;
        if (m == nullptr) continue;
        std::vector<float>& w = d->masks[l];
        w.assign(skeleton.size(), m->default_weight);
        std::vector<std::string> names;
        for (const auto& [bone, weight] : m->bones) names.push_back(bone);
        const std::vector<int> bound = bind_names(skeleton, names);
        for (std::size_t i = 0; i < bound.size(); ++i) if (bound[i] >= 0) w[static_cast<std::size_t>(bound[i])] = m->bones[i].second;
        // profile slots through the avatar's mapping
        std::size_t unmapped = 0;
        for (const auto& [slot, weight] : m->slots) {
            int b = -1;
            for (const auto& [s, bone] : slots) if (s == slot) { b = skeleton.find(bone); break; }
            if (b >= 0) w[static_cast<std::size_t>(b)] = weight;
            else ++unmapped;
        }
        if (unmapped > 0 && !slots.empty()) d->issues.push_back("layer " + graph.layers[l].name + ": " + std::to_string(unmapped) + " mask slots the avatar does not map");
        if (!m->slots.empty() && slots.empty()) d->issues.push_back("layer " + graph.layers[l].name + ": a humanoid mask on an animator without an avatar; its slots stay at the default weight");
    }
    return d;
}

void reset(const Definition& d, AnimatorState& s) {
    s.graph = d.graph_id;
    s.parameters.clear();
    for (const Parameter& p : d.graph.parameters) s.parameters.push_back(p.default_value);
    s.layers.clear();
    std::span<float> p(s.parameters.data(), s.parameters.size());
    for (std::size_t l = 0; l < d.graph.layers.size(); ++l) {
        AnimatorLayerState ls;
        ls.weight = l == 0 ? 1.0f : d.graph.layers[l].enabled ? d.graph.layers[l].weight : -d.graph.layers[l].weight;
        const Layer& dl = driving(d.graph, l);
        if (!dl.machines.empty()) {
            ls.state = static_cast<std::int16_t>(enter(dl, d.graph, p, -2, 0));
            if (ls.state >= 0) { ls.time = initial_time(d, l, ls.state, p, 0.0f); ls.previous_time = ls.time; }
        }
        s.layers.push_back(ls);
    }
    s.tick = 0;
}

namespace {
struct MatchedStep { int state = -1; LoopTime time{}; bool destination = false; };

MatchedStep match_step(const Definition& d, AnimatorState& s, DistanceInput input) {
    if (input.match == nullptr) return {};
    auto& m = *input.match;
    const auto previous = m.state;
    const float sampled = m.sample_time;
    m.state = -1;
    m.sample_time = 0;
    m.clip_velocity = {};
    if (!m.enabled || s.layers.empty() || d.distances.empty()) return {};
    JAGE_PROFILE_ZONE("animation.distance_match", "animation");
    auto& layer = s.layers[0];
    const auto valid = [&](int i) { return i >= 0 && static_cast<std::size_t>(i) < d.distances.size() && !d.distances[static_cast<std::size_t>(i)].keys.empty(); };
    const bool destination = valid(layer.next);
    const int state = destination ? layer.next : layer.state;
    if (!valid(state)) return {};
    const auto& curve = d.distances[static_cast<std::size_t>(state)];
    const auto motion = static_cast<std::size_t>(d.graph.layers[0].states[static_cast<std::size_t>(state)].motion);
    const auto& clip = d.clips[static_cast<std::size_t>(d.motion_clip[motion])];
    LoopTime& from = destination ? layer.next_time : layer.time;
    const float start = static_cast<float>(normalized(from) * static_cast<double>(clip.duration));
    const bool entry = s.tick == 0 || previous != state || start != sampled || (destination && layer.progress == 0);
    if (entry) m.leaving = false;
    DistancePrediction prediction;
    if (!predict_distance(curve.mode, m, input.position, input.velocity, prediction, input.origin)) return {};
    // a drift before the brake is no reversal: the clip runs by its clock until the turn begins
    if (entry && prediction.leaving && prediction.metres > curve.keys.back().metres) return {};
    LoopTime to = loop_time(static_cast<double>(curve.sample(prediction.metres)) / static_cast<double>(clip.duration));
    if (entry) from = to;
    else if (earlier(to, from)) to = from;
    m.state = state;
    m.point = prediction.point;
    m.seconds = prediction.seconds;
    m.metres = prediction.metres;
    m.leaving = prediction.leaving;
    m.previous_position = input.origin != nullptr
        ? scene::to_world(*input.origin, input.position)
        : schema::Vec3d{static_cast<double>(input.position.x), static_cast<double>(input.position.y), static_cast<double>(input.position.z)};
    m.sample_time = static_cast<float>(normalized(to) * static_cast<double>(clip.duration));
    if (!entry && input.step > 0) {
        m.clip_velocity = mul(animation::root_motion(clip, start, m.sample_time).position, 1.0f / input.step);
    }
    return {state, to, destination};
}
}  // namespace

void tick(const Definition& d, AnimatorState& s, double dt, bool root_motion, TickResult& out, WarpInput* warp, bool shadow_base, DistanceInput distance, double base_rate) {
    if (warp != nullptr) warp->touched = 0;
    if (s.graph != d.graph_id || s.layers.size() != d.graph.layers.size() || s.parameters.size() != d.graph.parameters.size()) reset(d, s);
    std::span<float> p(s.parameters.data(), s.parameters.size());
    const MatchedStep matched = match_step(d, s, distance);
    if (matched.state >= 0) shadow_base = false;
    ++s.tick;
    std::vector<ClipWeight>& cw = t_tick_weights;
    for (std::size_t li = 0; li < d.graph.layers.size(); ++li) {
        AnimatorLayerState& ls = s.layers[li];
        const Layer& layer = d.graph.layers[li];
        // a transition that finished last tick has faded its source out by now
        if (ls.next < 0 && ls.frozen >= 0 && ls.frozen_next < 0) { ls.frozen = -1; ls.frozen_weight = 0; }
        RootDelta layer_root, landing;
        bool layer_moves = false, landed = false;
        const bool synced = layer.synced_layer >= 0 && static_cast<std::size_t>(layer.synced_layer) < li;
        if (synced) {
            // a synced layer follows its source's machine
            const AnimatorLayerState& src = s.layers[static_cast<std::size_t>(layer.synced_layer)];
            const float w = ls.weight;
            ls = src;
            ls.weight = w;
            continue;
        }
        if (li > 0 && std::signbit(ls.weight)) continue;
        const Layer& l = driving(d.graph, li);
        const auto past = [&l](std::int16_t state) { return state >= 0 && static_cast<std::size_t>(state) >= l.states.size(); };
        // a state set from elsewhere can be of another version of the graph: the layer begins anew
        if (past(ls.state) || past(ls.next) || past(ls.frozen) || past(ls.frozen_next)) {
            const AnimatorLayerState was = ls;
            ls = {};
            ls.weight = was.weight;
            ls.entries = static_cast<std::uint16_t>(was.entries + 1);
            ls.noted = was.noted;
        }
        if (ls.state < 0) { if (!l.machines.empty()) ls.state = static_cast<std::int16_t>(enter(l, d.graph, p, -2, 0)); if (ls.state < 0) continue; ls.time = initial_time(d, li, ls.state, p, 0.0f); ls.previous_time = ls.time; }
        ls.previous_time = ls.time;
        ls.previous_next_time = ls.next_time;
        ls.previous_progress = ls.progress;
        const State& cur = l.states[static_cast<std::size_t>(ls.state)];
        auto advance = [&](int state, LoopTime time, LoopTime& out_time, bool destination = false) {
            if (li == 0 && matched.state >= 0) {
                if (state == matched.state && destination == matched.destination) { out_time = matched.time; return; }
                if (!l.states[static_cast<std::size_t>(state)].distance.empty()) { out_time = time; return; }
            }
            const State& st = l.states[static_cast<std::size_t>(state)];
            if (st.time_param >= 0) { out_time = loop_time(static_cast<double>(param_of(p, st.time_param))); return; }
            const double len = static_cast<double>(std::max(1e-4f, state_length(d, li, state, p)));
            out_time = advanced(time, loop_step((li == 0 ? dt * base_rate : dt) * static_cast<double>(state_speed(st, p)) / len));
        };
        // the clips' own times before the step: events and root motion read them
        auto clip_span = [&](int state, LoopTime t0, LoopTime t1, float weight, bool leaving) {
            if (shadow_base && li == 0) return;
            if (state < 0 || weight <= 0) return;
            if (warp != nullptr) warp->leaving = leaving;
            cw.clear();
            collect(d, state_motion(d.graph, li, state), p, weight, 1, 0, false, cw, 0);
            const State& st = l.states[static_cast<std::size_t>(state)];
            const float offset = st.cycle_offset_param >= 0 ? param_of(p, st.cycle_offset_param) : st.cycle_offset;
            const double span = loop_difference(t1, t0);
            for (const ClipWeight& c : cw) {
                const Clip& clip = d.clips[static_cast<std::size_t>(c.clip)];
                const double u = clip_phase(clip, StateTime{t0, 0}, offset, c.cycle_offset);
                const float a = static_cast<float>(u * static_cast<double>(clip.duration)), b = static_cast<float>((u + span) * static_cast<double>(clip.duration));
                if (root_motion && st.root_motion && (li == 0 || layer.blending == LayerBlending::Override)) {
                    // the layer's delta: its clips by their weights (the state's share of a transition included)
                    const RootDelta r = warp != nullptr && !clip.warp.empty() ? warped_root_motion(clip, c.clip, a, b, *warp) : animation::root_motion(clip, a, b);
                    // a window that lands sets the layer's motion of the tick, whatever else the blend adds
                    if (warp != nullptr && !clip.warp.empty() && warp->landed) { landing = r; landed = true; }
                    layer_root.position = add(layer_root.position, mul(r.position, c.weight));
                    layer_root.rotation = qnlerp(layer_root.rotation, qmul(layer_root.rotation, r.rotation), c.weight);
                    layer_moves = true;
                }
                if (c.weight > 0) {
                    std::vector<const ClipEvent*>& evs = t_events;
                    evs.clear();
                    events_between(clip, a, b, evs, t0 == LoopTime{});
                    for (const ClipEvent* e : evs) out.events.push_back(FiredEvent{e, static_cast<std::uint16_t>(li), static_cast<std::int16_t>(state), e->time, c.weight});
                }
            }
        };
        // an override layer replaces the root motion below it by its weight, the base layer sets it
        auto finish_root = [&] {
            if (landed) layer_root = landing;
            if (!layer_moves) return;
            const float w = li == 0 ? 1.0f : std::clamp(ls.weight, 0.0f, 1.0f);
            out.root.position = add(mul(out.root.position, 1 - w), mul(layer_root.position, w));
            out.root.rotation = qnlerp(out.root.rotation, layer_root.rotation, w);
        };
        if (ls.next >= 0) {
            LoopTime t_src = ls.time, t_dst = ls.next_time;
            advance(ls.state, ls.time, t_src);
            advance(ls.next, ls.next_time, t_dst, true);
            const float step = ls.duration > 0 ? static_cast<float>(dt) / ls.duration : 1.0f;
            const float progress = std::min(1.0f, ls.progress + step);
            clip_span(ls.frozen_weight > 0 ? -1 : ls.state, ls.time, t_src, 1 - progress, true);
            clip_span(ls.next, ls.next_time, t_dst, progress, false);
            ls.time = t_src;
            ls.next_time = t_dst;
            ls.progress = progress;
            if (ls.progress >= 1) {
                // the source stays as a fading remainder for this tick, so the pose between the ticks ends the blend smoothly
                const float remainder = 1 - ls.previous_progress;
                ls.frozen = ls.frozen_weight > 0 ? -1 : ls.state; ls.frozen_time = ls.time; ls.frozen_next = -1; ls.frozen_next_time = LoopTime{};
                ls.frozen_blend = 0; ls.frozen_weight = ls.frozen >= 0 ? remainder : 0;
                ls.state = ls.next;
                ls.time = ls.next_time;
                ls.previous_time = ls.previous_next_time;
                ls.next = -1; ls.transition = -1; ls.progress = 0; ls.loops = 0;
                finish_root();
                continue;
            }
            // interruption by the source's or the destination's transitions, as the current transition allows
            const Transition* current = transition_of(l, ls, ls.state);
            const Interruption mode = current != nullptr ? current->interruption : Interruption::None;
            finish_root();
            if (mode == Interruption::None) continue;
            std::int16_t id = -1;
            int destination = -1;
            const Transition* chosen = nullptr;
            const int limit = current != nullptr && current->ordered_interruption && ls.transition < kAnyBase ? ls.transition : -1;
            bool found = false;
            auto try_source = [&] { return find_transition(d, li, ls.state, p, ls.previous_time, ls.time, limit, id, destination, chosen); };
            auto try_destination = [&] { return find_transition(d, li, ls.next, p, ls.previous_next_time, ls.next_time, -1, id, destination, chosen); };
            switch (mode) {
                case Interruption::Source: found = try_source(); break;
                case Interruption::Destination: found = try_destination(); break;
                case Interruption::SourceThenDestination: found = try_source() || try_destination(); break;
                case Interruption::DestinationThenSource: found = try_destination() || try_source(); break;
                case Interruption::None: break;
            }
            if (!found || chosen == nullptr || id == ls.transition) continue;
            consume_triggers(*chosen, p, d.graph);
            const int target = enter(l, d.graph, p, destination, l.states[static_cast<std::size_t>(ls.state)].machine);
            // the blend so far freezes and fades into the new destination
            ls.frozen = ls.state; ls.frozen_time = ls.time; ls.frozen_next = ls.next; ls.frozen_next_time = ls.next_time; ls.frozen_blend = ls.progress; ls.frozen_weight = 1;
            ls.state = ls.next; ls.time = ls.next_time;
            start_transition(d, li, ls, p, *chosen, target, id);
            continue;
        }
        LoopTime t1 = ls.time;
        advance(ls.state, ls.time, t1);
        std::int16_t id = -1;
        int destination = -1;
        const Transition* chosen = nullptr;
        if (find_transition(d, li, ls.state, p, ls.time, t1, -1, id, destination, chosen) && chosen != nullptr) {
            consume_triggers(*chosen, p, d.graph);
            const int target = enter(l, d.graph, p, chosen->exit ? -1 : destination, cur.machine);
            clip_span(ls.state, ls.time, t1, 1, false);
            finish_root();
            ls.time = t1;
            if (target >= 0) start_transition(d, li, ls, p, *chosen, target, id);
            continue;
        }
        clip_span(ls.state, ls.time, t1, 1, false);
        finish_root();
        if (t1.loops > ls.time.loops) {
            const std::uint64_t crossed = static_cast<std::uint64_t>(t1.loops) - static_cast<std::uint64_t>(ls.time.loops);
            ls.loops = ls.loops > std::numeric_limits<std::uint64_t>::max() - crossed ? std::numeric_limits<std::uint64_t>::max() : ls.loops + crossed;
        }
        ls.time = t1;
    }
    // a window whose clip stopped playing before its end leaves its target interrupted
    if (warp != nullptr && warp->warp != nullptr)
        for (std::size_t i = 0; i < warp->warp->targets.size(); ++i) {
            WarpTarget& t = warp->warp->targets[i];
            if (t.result == WarpResult::Warping && (i >= 64 || (warp->touched & (std::uint64_t{1} << i)) == 0)) t.result = WarpResult::Interrupted;
        }
}

namespace {
struct WeightedValue { const std::string* path; float value; float weight; };
struct Scratch { Pose layer, a, b, c, delta; std::vector<ClipWeight> cw; std::vector<WeightedValue> layer_props; };
constinit thread_local Scratch t_scratch;

// one state's motion at a normalised time into `out` (bones it does not animate keep `base`); `props` takes its property curves
void eval_state(const Definition& d, std::size_t layer, int state, StateTime time, std::span<const float> p, bool additive, bool strip, const Pose& base, Pose& out, Scratch& sc) {
    out = base;
    const State* const shown = state_at(d.graph, layer, state);
    if (shown == nullptr) return;
    const State& st = *shown;
    std::vector<ClipWeight>& cw = sc.cw;
    cw.clear();
    collect(d, state_motion(d.graph, layer, state), p, 1, 1, 0, false, cw, 0);
    if (cw.empty()) return;
    const float offset = st.cycle_offset_param >= 0 ? param_of(p, st.cycle_offset_param) : st.cycle_offset;
    float total = 0;
    if (additive) for (Bone& b : out) b = Bone{};
    for (const ClipWeight& c : cw) {
        const Clip& clip = d.clips[static_cast<std::size_t>(c.clip)];
        const float t = static_cast<float>(clip_phase(clip, time, offset, c.cycle_offset) * static_cast<double>(clip.duration));
        sc.c = base;
        sample(clip, d.bindings[static_cast<std::size_t>(c.clip)], t, sc.c);
        if (strip && st.root_motion) strip_root(clip, d.bindings[static_cast<std::size_t>(c.clip)], t, sc.c);
        total += c.weight;
        const float share = c.weight / total;
        if (additive) {
            make_delta(sc.delta, sc.c, d.references[static_cast<std::size_t>(c.clip)]);
            blend(out, out, sc.delta, share);
        } else if (total == c.weight) out = sc.c;
        else blend(out, out, sc.c, share);
    }
}

void state_properties(const Definition& d, std::size_t layer, int state, StateTime time, std::span<const float> p, float share_of_layer, Scratch& sc) {
    const State* const shown = state_at(d.graph, layer, state);
    if (shown == nullptr || share_of_layer <= 0) return;
    const State& st = *shown;
    sc.cw.clear();
    collect(d, state_motion(d.graph, layer, state), p, 1, 1, 0, false, sc.cw, 0);
    const float offset = st.cycle_offset_param >= 0 ? param_of(p, st.cycle_offset_param) : st.cycle_offset;
    for (const ClipWeight& c : sc.cw) {
        const Clip& clip = d.clips[static_cast<std::size_t>(c.clip)];
        const float t = static_cast<float>(clip_phase(clip, time, offset, c.cycle_offset) * static_cast<double>(clip.duration));
        for (std::size_t k = 0; k < clip.properties.size(); ++k) sc.layer_props.push_back(WeightedValue{&clip.properties[k].path, sample_property(clip, k, t), c.weight * share_of_layer});
    }
}
}  // namespace

void evaluate(const Definition& d, const AnimatorState& s, float alpha, bool strip_root_motion, Pose& out, std::size_t start_layer, std::size_t end_layer) {
    if (start_layer == 0) out = d.skeleton.rest;
    if (s.layers.size() != d.graph.layers.size()) return;
    Scratch& sc = t_scratch;
    std::span<const float> p(s.parameters.data(), s.parameters.size());
    auto interp = [alpha](float prev, float now) { return now < prev ? now : prev + (now - prev) * alpha; };
    auto interp_time = [alpha](LoopTime prev, LoopTime now) {
        const double step = loop_difference(now, prev);
        return step < 0 ? StateTime{now, 0} : StateTime{prev, step * static_cast<double>(alpha)};
    };
    const std::size_t limit = std::min(end_layer, d.graph.layers.size());
    for (std::size_t li = start_layer; li < limit; ++li) {
        const AnimatorLayerState& ls = s.layers[li];
        const Layer& layer = d.graph.layers[li];
        const float weight = li == 0 ? 1.0f : ls.weight;
        if (weight <= 0 || ls.state < 0) continue;
        const bool additive = layer.blending == LayerBlending::Additive && li > 0;
        const bool strip = (strip_root_motion && li == 0) || d.strip_layers;
        const Pose& base = additive ? d.skeleton.rest : out;
        const float progress = ls.next >= 0 ? interp(ls.previous_progress, ls.progress) : 0.0f;
        if (ls.frozen_weight > 0 && ls.frozen >= 0 && ls.next >= 0) {
            eval_state(d, li, ls.frozen, StateTime{ls.frozen_time, 0}, p, additive, strip, base, sc.a, sc);
            eval_state(d, li, ls.frozen_next, StateTime{ls.frozen_next_time, 0}, p, additive, strip, base, sc.b, sc);
            blend(sc.a, sc.a, sc.b, ls.frozen_blend);
        } else eval_state(d, li, ls.state, interp_time(ls.previous_time, ls.time), p, additive, strip, base, sc.a, sc);
        if (ls.next >= 0) {
            eval_state(d, li, ls.next, interp_time(ls.previous_next_time, ls.next_time), p, additive, strip, base, sc.b, sc);
            blend(sc.a, sc.a, sc.b, progress);
        } else if (ls.frozen_weight > 0 && ls.frozen >= 0) {
            // a transition that finished this tick: its source's remainder fades out between the ticks
            eval_state(d, li, ls.frozen, StateTime{ls.frozen_time, 0}, p, additive, strip, base, sc.b, sc);
            blend(sc.a, sc.b, sc.a, 1 - ls.frozen_weight * (1 - alpha));
        }
        const std::vector<float>& mask = d.masks[li];
        if (additive) add_delta(out, sc.a, weight, mask);
        else blend(out, out, sc.a, weight, mask);
    }
}

namespace {
constinit thread_local std::vector<ClipWeight> t_playing_weights;

void playing_state(const Definition& d, std::size_t layer, int state, StateTime time, std::span<const float> p, float share, std::vector<PlayingClip>& out) {
    const State* const plays = state_at(d.graph, layer, state);
    if (plays == nullptr || share <= 0) return;
    const State& st = *plays;
    std::vector<ClipWeight>& cw = t_playing_weights;
    cw.clear();
    collect(d, state_motion(d.graph, layer, state), p, 1, 1, 0, false, cw, 0);
    float total = 0;
    for (const ClipWeight& c : cw) total += c.weight;
    if (total <= 0) return;
    const float offset = st.cycle_offset_param >= 0 ? param_of(p, st.cycle_offset_param) : st.cycle_offset;
    const float loops_per_second = st.time_param >= 0 ? 0.0f : state_speed(st, p) / std::max(1e-4f, state_length(d, layer, state, p));
    for (const ClipWeight& c : cw) {
        const Clip& clip = d.clips[static_cast<std::size_t>(c.clip)];
        const float t = static_cast<float>(clip_phase(clip, time, offset, c.cycle_offset) * static_cast<double>(clip.duration));
        out.push_back(PlayingClip{c.clip, share * c.weight / total, t, clip.duration * loops_per_second, state, st.time_param >= 0});
    }
}
}  // namespace

void playing_clips(const Definition& d, const AnimatorState& s, float alpha, std::vector<PlayingClip>& out, std::size_t layer) {
    out.clear();
    if (layer >= s.layers.size() || s.layers.size() != d.graph.layers.size()) return;
    const AnimatorLayerState& ls = s.layers[layer];
    if (ls.state < 0) return;
    std::span<const float> p(s.parameters.data(), s.parameters.size());
    auto interp_time = [alpha](LoopTime prev, LoopTime now) {
        const double step = loop_difference(now, prev);
        return step < 0 ? StateTime{now, 0} : StateTime{prev, step * static_cast<double>(alpha)};
    };
    const float progress = ls.next >= 0 ? (ls.progress < ls.previous_progress ? ls.progress : ls.previous_progress + (ls.progress - ls.previous_progress) * alpha) : 0.0f;
    const float source = 1 - progress;
    if (ls.frozen_weight > 0 && ls.frozen >= 0 && ls.next >= 0) {
        playing_state(d, layer, ls.frozen, StateTime{ls.frozen_time, 0}, p, source * (1 - ls.frozen_blend), out);
        playing_state(d, layer, ls.frozen_next, StateTime{ls.frozen_next_time, 0}, p, source * ls.frozen_blend, out);
    } else playing_state(d, layer, ls.state, interp_time(ls.previous_time, ls.time), p, source, out);
    if (ls.next >= 0) playing_state(d, layer, ls.next, interp_time(ls.previous_next_time, ls.next_time), p, progress, out);
    else if (ls.frozen_weight > 0 && ls.frozen >= 0) {
        // a transition that finished this tick: its source's remainder fades out between the ticks, as the pose does
        const float rest = std::clamp(ls.frozen_weight * (1 - alpha), 0.0f, 1.0f);
        for (PlayingClip& pc : out) pc.weight *= 1 - rest;
        playing_state(d, layer, ls.frozen, StateTime{ls.frozen_time, 0}, p, rest, out);
    }
}

Vec3 clip_travel_velocity(const Clip& clip, float time, float rate) {
    if (clip.motion.empty() || clip.duration <= 0) return {};
    if (!clip.settings.loop && (time >= clip.duration || time < 0)) return {};
    const RootDelta loop = root_motion(clip, 0, clip.duration);
    return mul(loop.position, rate / clip.duration);
}

float clip_marker_contact(const Clip& clip, float time, std::string_view plant, std::string_view lift, bool& has_markers) {
    has_markers = false;
    const float t = clip_time(clip, time);
    const ClipMarker* before = nullptr;
    const ClipMarker* last = nullptr;
    for (const ClipMarker& m : clip.markers) {
        if (m.name != plant && m.name != lift) continue;
        has_markers = true;
        if (m.time <= t && (before == nullptr || m.time >= before->time)) before = &m;
        if (last == nullptr || m.time >= last->time) last = &m;
    }
    const ClipMarker* at = before != nullptr ? before : clip.settings.loop ? last : nullptr;
    return (at != nullptr && at->name == plant) ? 1.0f : 0.0f;
}

Vec3 travel_velocity(const Definition& d, std::span<const PlayingClip> playing) {
    Vec3 v{};
    for (const PlayingClip& pc : playing) {
        const Clip& clip = d.clips[static_cast<std::size_t>(pc.clip)];
        if (clip.motion.empty() || clip.duration <= 0) continue;
        if (!clip.settings.loop && (pc.time >= clip.duration || pc.time < 0)) continue;
        const RootDelta loop = root_motion(clip, 0, clip.duration);
        v = add(v, mul(loop.position, pc.weight * pc.rate / clip.duration));
    }
    return v;
}

float marker_contact(const Definition& d, std::span<const PlayingClip> playing, std::string_view plant, std::string_view lift) {
    float share = 0;
    for (const PlayingClip& pc : playing) {
        const Clip& clip = d.clips[static_cast<std::size_t>(pc.clip)];
        const float t = clip_time(clip, pc.time);
        // the last of the two markers at or before the time; before the first one a looping clip takes its last
        const ClipMarker* before = nullptr;
        const ClipMarker* last = nullptr;
        for (const ClipMarker& m : clip.markers) {
            if (m.name != plant && m.name != lift) continue;
            if (m.time <= t && (before == nullptr || m.time >= before->time)) before = &m;
            if (last == nullptr || m.time >= last->time) last = &m;
        }
        const ClipMarker* at = before != nullptr ? before : clip.settings.loop ? last : nullptr;
        if (at != nullptr && at->name == plant) share += pc.weight;
    }
    return share;
}

void evaluate_properties(const Definition& d, const AnimatorState& s, std::vector<PropertyValue>& properties, std::size_t start_layer) {
    properties.clear();
    if (!d.has_properties || s.layers.size() != d.graph.layers.size()) return;
    Scratch& sc = t_scratch;
    std::span<const float> p(s.parameters.data(), s.parameters.size());
    for (std::size_t li = start_layer; li < d.graph.layers.size(); ++li) {
        const AnimatorLayerState& ls = s.layers[li];
        const float weight = li == 0 ? 1.0f : ls.weight;
        if (weight <= 0 || ls.state < 0) continue;
        const bool additive = d.graph.layers[li].blending == LayerBlending::Additive && li > 0;
        sc.layer_props.clear();
        const float progress = ls.next >= 0 ? ls.progress : 0.0f;
        if (ls.frozen_weight > 0 && ls.frozen >= 0 && ls.next >= 0) {
            state_properties(d, li, ls.frozen, StateTime{ls.frozen_time, 0}, p, (1 - ls.frozen_blend) * (1 - progress), sc);
            state_properties(d, li, ls.frozen_next, StateTime{ls.frozen_next_time, 0}, p, ls.frozen_blend * (1 - progress), sc);
        } else state_properties(d, li, ls.state, StateTime{ls.time, 0}, p, 1 - progress, sc);
        if (ls.next >= 0) state_properties(d, li, ls.next, StateTime{ls.next_time, 0}, p, progress, sc);
        // the layer's properties: a weighted mean per path, then over the layers below by the layer's weight
        std::vector<WeightedValue>& lp = sc.layer_props;
        std::stable_sort(lp.begin(), lp.end(), [](const WeightedValue& x, const WeightedValue& y) { return *x.path < *y.path; });
        for (std::size_t i = 0; i < lp.size();) {
            std::size_t j = i;
            float sum = 0, total = 0;
            for (; j < lp.size() && *lp[j].path == *lp[i].path; ++j) { sum += lp[j].value * lp[j].weight; total += lp[j].weight; }
            if (total > 0) {
                const bool shape = lp[i].path->starts_with(":BlendShapes.");
                const float v = shape ? sum : sum / total;
                auto it = std::find_if(properties.begin(), properties.end(), [&](const PropertyValue& pv) { return *pv.path == *lp[i].path; });
                if (it == properties.end()) properties.push_back(PropertyValue{lp[i].path, shape ? v * weight : v});
                else it->value = additive ? it->value + v * weight : it->value + (v - it->value) * weight;
            }
            i = j;
        }
    }
}

float state_seconds(const Definition& d, std::size_t layer, int state, std::span<const float> p) { return layer < d.graph.layers.size() ? effective_length(d, layer, state, p) : 0.0f; }

int parameter_index(const Definition& d, std::string_view name) noexcept { return d.graph.parameter(name); }

bool set_parameter(const Definition& d, AnimatorState& s, int index, float value) {
    if (index < 0 || static_cast<std::size_t>(index) >= d.graph.parameters.size()) return false;
    if (s.parameters.size() != d.graph.parameters.size()) reset(d, s);
    const ParameterType t = d.graph.parameters[static_cast<std::size_t>(index)].type;
    s.parameters[static_cast<std::size_t>(index)] = t == ParameterType::Bool || t == ParameterType::Trigger ? (value != 0 ? 1.0f : 0.0f) : t == ParameterType::Int ? static_cast<float>(jage::core::saturate_cast<long>(std::round(value))) : value;
    return true;
}

bool set_trigger(const Definition& d, AnimatorState& s, int index, bool on) { return set_parameter(d, s, index, on ? 1.0f : 0.0f); }

float parameter(const AnimatorState& s, int index) noexcept { return index >= 0 && static_cast<std::size_t>(index) < s.parameters.size() ? s.parameters[static_cast<std::size_t>(index)] : 0.0f; }

bool play(const Definition& d, AnimatorState& s, int layer, std::string_view name, float normalized_time) {
    if (s.layers.size() != d.graph.layers.size()) reset(d, s);
    if (layer < 0) layer = 0;
    if (static_cast<std::size_t>(layer) >= d.graph.layers.size()) return false;
    const int state = d.graph.state(driving(d.graph, static_cast<std::size_t>(layer)), name);
    if (state < 0) return false;
    AnimatorLayerState& ls = s.layers[static_cast<std::size_t>(layer)];
    const bool same = ls.state == state;
    if (!same || normalized_time >= 0) ++ls.entries;
    ls.state = static_cast<std::int16_t>(state);
    std::span<const float> p(s.parameters.data(), s.parameters.size());
    ls.time = normalized_time >= 0 ? initial_time(d, static_cast<std::size_t>(layer), state, p, normalized_time)
                                   : (same ? ls.time : initial_time(d, static_cast<std::size_t>(layer), state, p, 0.0f));
    ls.previous_time = ls.time;
    ls.next = -1; ls.transition = -1; ls.progress = 0; ls.frozen = -1; ls.frozen_weight = 0; ls.loops = 0;
    return true;
}

bool cross_fade(const Definition& d, AnimatorState& s, int layer, std::string_view name, float duration, bool fixed, float offset) {
    if (s.layers.size() != d.graph.layers.size()) reset(d, s);
    if (layer < 0) layer = 0;
    if (static_cast<std::size_t>(layer) >= d.graph.layers.size()) return false;
    const int state = d.graph.state(driving(d.graph, static_cast<std::size_t>(layer)), name);
    if (state < 0) return false;
    AnimatorLayerState& ls = s.layers[static_cast<std::size_t>(layer)];
    std::span<const float> p(s.parameters.data(), s.parameters.size());
    if (ls.next >= 0) { ls.frozen = ls.state; ls.frozen_time = ls.time; ls.frozen_next = ls.next; ls.frozen_next_time = ls.next_time; ls.frozen_blend = ls.progress; ls.frozen_weight = 1; ls.state = ls.next; ls.time = ls.next_time; }
    Transition t;
    t.fixed_duration = fixed;
    t.duration = duration;
    t.offset = offset;
    start_transition(d, static_cast<std::size_t>(layer), ls, p, t, state, -1);
    return true;
}

std::uint32_t string_to_hash(std::string_view text) noexcept {
    std::uint32_t c = 0xFFFFFFFFu;
    for (const char ch : text) {
        c ^= static_cast<std::uint8_t>(ch);
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

namespace {
StateInfo info_of(const Definition& d, std::size_t layer, int state, LoopTime time, std::span<const float> p) {
    StateInfo i;
    const State* const now = layer < d.graph.layers.size() ? state_at(d.graph, layer, state) : nullptr;
    if (now == nullptr) return i;
    const Layer& l = driving(d.graph, layer);
    const State& s = *now;
    i.valid = true;
    i.name = s.name;
    i.path = d.graph.layers[layer].name + s.path.substr(std::min(s.path.size(), l.name.size()));
    i.tag = s.tag;
    i.name_hash = string_to_hash(i.name);
    i.path_hash = string_to_hash(i.path);
    i.tag_hash = string_to_hash(i.tag);
    i.normalized_time = normalized(time);
    i.length = effective_length(d, layer, state, p);
    i.speed = state_speed(s, p);
    i.loop = loops(d, layer, state, p);
    return i;
}
}  // namespace

StateInfo current_state(const Definition& d, const AnimatorState& s, int layer, std::span<const float> p) {
    if (layer < 0 || static_cast<std::size_t>(layer) >= s.layers.size()) return {};
    const AnimatorLayerState& ls = s.layers[static_cast<std::size_t>(layer)];
    return info_of(d, static_cast<std::size_t>(layer), ls.state, ls.time, p);
}

StateInfo next_state(const Definition& d, const AnimatorState& s, int layer, std::span<const float> p) {
    if (layer < 0 || static_cast<std::size_t>(layer) >= s.layers.size()) return {};
    const AnimatorLayerState& ls = s.layers[static_cast<std::size_t>(layer)];
    return info_of(d, static_cast<std::size_t>(layer), ls.next, ls.next_time, p);
}

bool layer_on(const AnimatorState& s, int layer) noexcept {
    return layer == 0 || (layer > 0 && static_cast<std::size_t>(layer) < s.layers.size() && !std::signbit(s.layers[static_cast<std::size_t>(layer)].weight));
}
float layer_weight(const AnimatorState& s, int layer) noexcept {
    if (layer == 0) return 1;
    return layer > 0 && static_cast<std::size_t>(layer) < s.layers.size() ? std::fabs(s.layers[static_cast<std::size_t>(layer)].weight) : 0.0f;
}
void set_layer(AnimatorState& s, int layer, bool on, float weight) noexcept {
    if (layer <= 0 || static_cast<std::size_t>(layer) >= s.layers.size()) return;
    s.layers[static_cast<std::size_t>(layer)].weight = std::copysign(weight, on ? 1.0f : -1.0f);
}

namespace detail {
GraphPlaces places_in(const Graph& from, const Graph& to) {
    GraphPlaces out;
    std::vector<bool> taken(to.layers.size());
    out.layers.assign(from.layers.size(), -1);
    pair_up(out.layers, taken, [&](std::size_t i, std::size_t k) { return from.layers[i].name == to.layers[k].name; });
    if (from.layers.size() == to.layers.size()) pair_up(out.layers, taken, [](std::size_t i, std::size_t k) { return i == k; });
    for (std::size_t li = 0; li < from.layers.size(); ++li) {
        const Layer& a = driving(from, li);
        std::vector<int>& places = out.states.emplace_back(a.states.size(), -1);
        std::vector<PartPlaces>& parts = out.parts.emplace_back(a.states.size());
        if (out.layers[li] < 0) continue;
        const Layer& b = driving(to, static_cast<std::size_t>(out.layers[li]));
        // a path begins with the name of its layer, which an edit may have changed
        const auto below = [](const Layer& l, std::size_t i) { return std::string_view(l.states[i].path).substr(std::min(l.states[i].path.size(), l.name.size())); };
        const auto clip = [](const Graph& g, const State& st) { return st.motion >= 0 && static_cast<std::size_t>(st.motion) < g.motions.size() ? std::string_view(g.motions[static_cast<std::size_t>(st.motion)].clip) : std::string_view(); };
        taken.assign(b.states.size(), false);
        pair_up(places, taken, [&](std::size_t i, std::size_t k) { return below(a, i) == below(b, k); });
        pair_up(places, taken, [&](std::size_t i, std::size_t k) { return a.states[i].name == b.states[k].name; });
        if (a.states.size() == b.states.size()) pair_up(places, taken, [&](std::size_t i, std::size_t k) { return i == k && clip(from, a.states[i]) == clip(to, b.states[k]); });
        for (std::size_t i = 0; i < places.size(); ++i) if (places[i] >= 0) parts[i] = part_places(a.states[i].parts, b.states[static_cast<std::size_t>(places[i])].parts);
    }
    return out;
}

bool move_states(AnimatorLayerState& ls, std::span<const int> states) {
    const auto moved = [&](std::int16_t state) { return state < 0 || static_cast<std::size_t>(state) >= states.size() ? std::int16_t{-1} : static_cast<std::int16_t>(states[static_cast<std::size_t>(state)]); };
    const std::int16_t state = moved(ls.state), next = moved(ls.next);
    if (state < 0) return false;
    ls.state = state;
    if (next < 0) { ls.transition = -1; ls.progress = ls.previous_progress = 0; }
    ls.next = next;
    ls.frozen = moved(ls.frozen);
    ls.frozen_next = moved(ls.frozen_next);
    if (ls.frozen < 0) ls.frozen_weight = 0;
    return true;
}

void carry_state(const Graph& from, const Definition& to, const GraphPlaces& places, AnimatorState& s) {
    const Graph& g = to.graph;
    const AnimatorState was = s;
    reset(to, s);
    if (was.layers.size() != from.layers.size() || was.parameters.size() != from.parameters.size()) return;
    s.tick = was.tick;
    for (std::size_t i = 0; i < g.parameters.size(); ++i) {
        const int old = from.parameter(g.parameters[i].name);
        if (old >= 0 && from.parameters[static_cast<std::size_t>(old)].type == g.parameters[i].type) s.parameters[i] = was.parameters[static_cast<std::size_t>(old)];
    }
    for (std::size_t old = 0; old < from.layers.size(); ++old) {
        if (places.layers[old] < 0) continue;
        const auto li = static_cast<std::size_t>(places.layers[old]);
        AnimatorLayerState ls = was.layers[old];
        // a switch or a weight the new graph sets otherwise counts, else the figure keeps what it had
        if (from.layers[old].weight != g.layers[li].weight || from.layers[old].enabled != g.layers[li].enabled) ls.weight = s.layers[li].weight;
        if (move_states(ls, places.states[old])) s.layers[li] = ls;
        else s.layers[li].weight = ls.weight;
    }
}
}  // namespace detail

void carry_state(const Graph& from, const Definition& to, AnimatorState& s) { detail::carry_state(from, to, detail::places_in(from, to.graph), s); }
bool same_places(const Graph& from, const Graph& to) {
    if (from.layers.size() != to.layers.size()) return false;
    const detail::GraphPlaces places = detail::places_in(from, to);
    const auto stay = [](const std::vector<int>& all) {
        for (std::size_t i = 0; i < all.size(); ++i) if (all[i] != static_cast<int>(i)) return false;
        return true;
    };
    return stay(places.layers) && std::ranges::all_of(places.states, stay);
}

bool in_transition(const AnimatorState& s, int layer) noexcept { return layer >= 0 && static_cast<std::size_t>(layer) < s.layers.size() && s.layers[static_cast<std::size_t>(layer)].next >= 0; }

}  // namespace jage::animation
