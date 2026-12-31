#include "jage/animation/graph.hpp"
#include "jage/animation/distance.hpp"

#include <algorithm>

#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"

namespace jage::animation {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string text(const Value* v, std::string_view d = {}) { return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(d); }
float num(const Value* v, float d) { return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : d; }
bool flag(const Value* v, bool d) { return v != nullptr && v->type() == Type::Bool ? v->as_bool() : d; }
const Array* arr(const Value& v, std::string_view key) { const Value* a = v.find(key); return a != nullptr && a->type() == Type::Array ? &a->as_array() : nullptr; }

ParameterType parameter_type(std::string_view s) { return s == "Int" ? ParameterType::Int : s == "Bool" ? ParameterType::Bool : s == "Trigger" ? ParameterType::Trigger : ParameterType::Float; }
std::string_view parameter_name(ParameterType t) { return t == ParameterType::Int ? "Int" : t == ParameterType::Bool ? "Bool" : t == ParameterType::Trigger ? "Trigger" : "Float"; }
ConditionMode condition_mode(std::string_view s) {
    if (s == "IfNot") return ConditionMode::IfNot;
    if (s == "Greater") return ConditionMode::Greater;
    if (s == "Less") return ConditionMode::Less;
    if (s == "Equals") return ConditionMode::Equals;
    if (s == "NotEqual") return ConditionMode::NotEqual;
    return ConditionMode::If;
}
std::string_view condition_name(ConditionMode m) {
    switch (m) {
        case ConditionMode::IfNot: return "IfNot"; case ConditionMode::Greater: return "Greater"; case ConditionMode::Less: return "Less";
        case ConditionMode::Equals: return "Equals"; case ConditionMode::NotEqual: return "NotEqual"; case ConditionMode::If: break;
    }
    return "If";
}
constexpr std::string_view kInterruptions[] = {"None", "Source", "Destination", "SourceThenDestination", "DestinationThenSource"};
constexpr std::string_view kBlends[] = {"Simple1D", "SimpleDirectional2D", "FreeformDirectional2D", "FreeformCartesian2D", "Direct"};

Transition read_transition(const Value& v) {
    Transition t;
    t.destination = text(v.find("destination"));
    t.exit = flag(v.find("exit"), false);
    if (const Array* cs = arr(v, "conditions")) for (const Value& c : *cs) t.conditions.push_back(Condition{condition_mode(text(c.find("mode"), "If")), text(c.find("parameter")), num(c.find("threshold"), 0), -1});
    t.has_exit_time = flag(v.find("has_exit_time"), false);
    t.exit_time = num(v.find("exit_time"), 0.75f);
    t.fixed_duration = flag(v.find("fixed_duration"), true);
    t.duration = num(v.find("duration"), 0.25f);
    t.offset = num(v.find("offset"), 0);
    const std::string in = text(v.find("interruption"), "None");
    for (std::size_t i = 0; i < std::size(kInterruptions); ++i) if (in == kInterruptions[i]) t.interruption = static_cast<Interruption>(i);
    t.ordered_interruption = flag(v.find("ordered_interruption"), true);
    t.can_transition_to_self = flag(v.find("can_transition_to_self"), true);
    t.mute = flag(v.find("mute"), false);
    t.solo = flag(v.find("solo"), false);
    return t;
}
Value write_transition_json(const Transition& t) {
    Object o;
    if (t.exit) o.emplace_back("exit", Value(true)); else o.emplace_back("destination", Value(t.destination));
    Array cs;
    for (const Condition& c : t.conditions) { Object co; co.emplace_back("mode", Value(std::string(condition_name(c.mode)))); co.emplace_back("parameter", Value(c.parameter)); if (c.mode != ConditionMode::If && c.mode != ConditionMode::IfNot) co.emplace_back("threshold", Value(static_cast<double>(c.threshold))); cs.emplace_back(std::move(co)); }
    o.emplace_back("conditions", Value(std::move(cs)));
    o.emplace_back("has_exit_time", Value(t.has_exit_time));
    o.emplace_back("exit_time", Value(static_cast<double>(t.exit_time)));
    o.emplace_back("fixed_duration", Value(t.fixed_duration));
    o.emplace_back("duration", Value(static_cast<double>(t.duration)));
    o.emplace_back("offset", Value(static_cast<double>(t.offset)));
    o.emplace_back("interruption", Value(std::string(kInterruptions[static_cast<std::size_t>(t.interruption)])));
    if (!t.ordered_interruption) o.emplace_back("ordered_interruption", Value(false));
    if (!t.can_transition_to_self) o.emplace_back("can_transition_to_self", Value(false));
    if (t.mute) o.emplace_back("mute", Value(true));
    if (t.solo) o.emplace_back("solo", Value(true));
    return Value(std::move(o));
}
std::vector<Transition> read_transitions(const Value& v, std::string_view key) {
    std::vector<Transition> out;
    if (const Array* a = arr(v, key)) for (const Value& t : *a) out.push_back(read_transition(t));
    return out;
}

void read_machine(const Value& v, Layer& layer, int parent, const std::string& prefix, std::vector<std::pair<int, std::string>>& defaults, std::vector<std::string>& issues) {
    Machine m;
    m.name = text(v.find("name"), parent < 0 ? layer.name : "Machine");
    m.path = parent < 0 ? prefix : prefix + "." + m.name;
    m.parent = parent;
    m.any_state = read_transitions(v, "any_state");
    m.entry = read_transitions(v, "entry");
    const int index = static_cast<int>(layer.machines.size());
    layer.machines.push_back(std::move(m));
    if (const Array* ss = arr(v, "states")) for (const Value& sv : *ss) {
        State s;
        s.name = text(sv.find("name"), "State");
        s.path = layer.machines[static_cast<std::size_t>(index)].path + "." + s.name;
        s.motion = static_cast<int>(num(sv.find("motion"), -1));
        s.speed = num(sv.find("speed"), 1);
        s.speed_parameter = text(sv.find("speed_parameter"));
        s.cycle_offset = num(sv.find("cycle_offset"), 0);
        s.cycle_offset_parameter = text(sv.find("cycle_offset_parameter"));
        s.mirror = flag(sv.find("mirror"), false);
        s.mirror_parameter = text(sv.find("mirror_parameter"));
        s.time_parameter = text(sv.find("time_parameter"));
        s.write_defaults = flag(sv.find("write_defaults"), true);
        s.root_motion = flag(sv.find("root_motion"), true);
        s.tag = text(sv.find("tag"));
        s.distance = text(sv.find("distance"));
        if (const Value* parts = sv.find("parts"); parts != nullptr) {
            std::vector<std::string> found;
            s.parts = parts_from_json(*parts, found, true);
            for (const std::string& i : found) issues.push_back(s.path + ": " + i);
        }
        s.transitions = read_transitions(sv, "transitions");
        s.machine = index;
        layer.machines[static_cast<std::size_t>(index)].states.push_back(static_cast<int>(layer.states.size()));
        layer.states.push_back(std::move(s));
    }
    defaults.emplace_back(index, text(v.find("default")));
    if (const Array* ms = arr(v, "machines")) for (const Value& mv : *ms) {
        const int child = static_cast<int>(layer.machines.size());
        layer.machines[static_cast<std::size_t>(index)].machines.push_back(child);
        read_machine(mv, layer, index, layer.machines[static_cast<std::size_t>(index)].path, defaults, issues);
    }
    if (const Array* xs = arr(v, "exits")) for (const Value& x : *xs) {
        const std::string from = text(x.find("machine"));
        for (const int c : layer.machines[static_cast<std::size_t>(index)].machines) if (layer.machines[static_cast<std::size_t>(c)].name == from) layer.machines[static_cast<std::size_t>(index)].machine_transitions.emplace_back(c, read_transitions(x, "transitions"));
    }
}

Value write_machine(const Layer& layer, int index) {
    const Machine& m = layer.machines[static_cast<std::size_t>(index)];
    Object o;
    o.emplace_back("name", Value(m.name));
    if (m.default_state >= 0) {
        const State& first = layer.states[static_cast<std::size_t>(m.default_state)];
        std::string name = first.path.substr(std::min(first.path.size(), m.path.size() + 1));
        // the default of a machine inside goes by that machine's name
        for (const int c : m.machines) if (first.machine != index && layer.machines[static_cast<std::size_t>(c)].default_state == m.default_state) name = layer.machines[static_cast<std::size_t>(c)].name;
        o.emplace_back("default", Value(std::move(name)));
    }
    Array states;
    for (const int si : m.states) {
        const State& s = layer.states[static_cast<std::size_t>(si)];
        Object so;
        so.emplace_back("name", Value(s.name));
        so.emplace_back("motion", Value(static_cast<std::int64_t>(s.motion)));
        if (s.speed != 1) so.emplace_back("speed", Value(static_cast<double>(s.speed)));
        if (!s.speed_parameter.empty()) so.emplace_back("speed_parameter", Value(s.speed_parameter));
        if (s.cycle_offset != 0) so.emplace_back("cycle_offset", Value(static_cast<double>(s.cycle_offset)));
        if (!s.cycle_offset_parameter.empty()) so.emplace_back("cycle_offset_parameter", Value(s.cycle_offset_parameter));
        if (s.mirror) so.emplace_back("mirror", Value(true));
        if (!s.mirror_parameter.empty()) so.emplace_back("mirror_parameter", Value(s.mirror_parameter));
        if (!s.time_parameter.empty()) so.emplace_back("time_parameter", Value(s.time_parameter));
        if (!s.write_defaults) so.emplace_back("write_defaults", Value(false));
        if (!s.root_motion) so.emplace_back("root_motion", Value(false));
        if (!s.tag.empty()) so.emplace_back("tag", Value(s.tag));
        if (!s.distance.empty()) so.emplace_back("distance", Value(s.distance));
        if (!s.parts.empty()) so.emplace_back("parts", parts_to_json(s.parts));
        Array ts;
        for (const Transition& t : s.transitions) ts.emplace_back(write_transition_json(t));
        so.emplace_back("transitions", Value(std::move(ts)));
        states.emplace_back(std::move(so));
    }
    o.emplace_back("states", Value(std::move(states)));
    Array any, entry, machines, exits;
    for (const Transition& t : m.any_state) any.emplace_back(write_transition_json(t));
    for (const Transition& t : m.entry) entry.emplace_back(write_transition_json(t));
    for (const int c : m.machines) machines.emplace_back(write_machine(layer, c));
    for (const auto& [c, ts] : m.machine_transitions) { Object x; x.emplace_back("machine", Value(layer.machines[static_cast<std::size_t>(c)].name)); Array a; for (const Transition& t : ts) a.emplace_back(write_transition_json(t)); x.emplace_back("transitions", Value(std::move(a))); exits.emplace_back(std::move(x)); }
    if (!any.empty()) o.emplace_back("any_state", Value(std::move(any)));
    if (!entry.empty()) o.emplace_back("entry", Value(std::move(entry)));
    if (!machines.empty()) o.emplace_back("machines", Value(std::move(machines)));
    if (!exits.empty()) o.emplace_back("exits", Value(std::move(exits)));
    return Value(std::move(o));
}

}  // namespace

int Graph::parameter(std::string_view key) const noexcept {
    for (std::size_t i = 0; i < parameters.size(); ++i) if (parameters[i].name == key) return static_cast<int>(i);
    return -1;
}

int Graph::state(const Layer& layer, std::string_view key) const noexcept {
    for (std::size_t i = 0; i < layer.states.size(); ++i) if (layer.states[i].path == key) return static_cast<int>(i);
    for (std::size_t i = 0; i < layer.states.size(); ++i) if (layer.states[i].name == key) return static_cast<int>(i);
    // a path relative to the layer ("Locomotion.Run")
    for (std::size_t i = 0; i < layer.states.size(); ++i) {
        const std::string& p = layer.states[i].path;
        if (p.size() > key.size() && p.ends_with(key) && p[p.size() - key.size() - 1] == '.') return static_cast<int>(i);
    }
    return -1;
}

bool graph_from_json(const Value& v, Graph& g, std::vector<std::string>& issues) {
    if (v.type() != Type::Object || text(v.find("format")) != "jage-anim-graph") { issues.push_back("not a jage-anim-graph document"); return false; }
    if (std::string newer; core::newer_format(v, "jage-anim-graph", newer)) { issues.push_back(std::move(newer)); return false; }
    g = Graph{};
    g.name = text(v.find("name"));
    if (const Array* ps = arr(v, "parameters")) for (const Value& p : *ps) g.parameters.push_back(Parameter{text(p.find("name")), parameter_type(text(p.find("type"), "Float")), num(p.find("default"), 0)});
    if (const Array* ms = arr(v, "motions")) for (const Value& mv : *ms) {
        Motion m;
        m.name = text(mv.find("name"));
        m.clip = text(mv.find("clip"));
        const std::string b = text(mv.find("blend"), "Simple1D");
        for (std::size_t i = 0; i < std::size(kBlends); ++i) if (b == kBlends[i]) m.blend = static_cast<BlendType>(i);
        m.parameter = text(mv.find("parameter"));
        m.parameter_y = text(mv.find("parameter_y"));
        m.min_threshold = num(mv.find("min_threshold"), 0);
        m.max_threshold = num(mv.find("max_threshold"), 1);
        m.normalized_blend = flag(mv.find("normalized_blend"), true);
        m.tree = m.clip.empty() && arr(mv, "children") != nullptr;
        if (const Array* cs = arr(mv, "children")) for (const Value& cv : *cs) {
            BlendChild c;
            c.motion = static_cast<std::uint32_t>(std::max(0.0f, num(cv.find("motion"), 0)));
            c.threshold = num(cv.find("threshold"), 0);
            if (const Array* pos = arr(cv, "position"); pos != nullptr && pos->size() >= 2) { c.position[0] = static_cast<float>((*pos)[0].as_double()); c.position[1] = static_cast<float>((*pos)[1].as_double()); }
            c.time_scale = num(cv.find("time_scale"), 1);
            c.direct_parameter = text(cv.find("direct_parameter"));
            c.mirror = flag(cv.find("mirror"), false);
            c.cycle_offset = num(cv.find("cycle_offset"), 0);
            m.children.push_back(std::move(c));
        }
        g.motions.push_back(std::move(m));
    }
    if (const Array* ls = arr(v, "layers")) for (const Value& lv : *ls) {
        Layer l;
        l.name = text(lv.find("name"), "Base Layer");
        l.weight = num(lv.find("weight"), 1);
        l.enabled = flag(lv.find("enabled"), true);
        l.blending = text(lv.find("blending")) == "Additive" ? LayerBlending::Additive : LayerBlending::Override;
        l.mask = text(lv.find("mask"));
        if (const Array* parts = arr(lv, "body")) for (const Value& part : *parts) l.body.push_back(text(&part));
        l.synced_layer = static_cast<int>(num(lv.find("synced_layer"), -1));
        l.sync_timing = flag(lv.find("sync_timing"), false);
        l.ik_pass = flag(lv.find("ik_pass"), false);
        if (const Array* sm = arr(lv, "synced_motions")) for (const Value& x : *sm) l.synced_motions.push_back(x.is_number() ? core::saturate_cast<int>(x.as_double()) : -1);
        std::vector<std::pair<int, std::string>> defaults;
        if (const Value* mv = lv.find("machine"); mv != nullptr && mv->type() == Type::Object) read_machine(*mv, l, -1, l.name, defaults, issues);
        else { Machine root; root.name = l.name; root.path = l.name; l.machines.push_back(std::move(root)); }
        for (const auto& [mi, name] : defaults) {
            Machine& m = l.machines[static_cast<std::size_t>(mi)];
            if (!name.empty()) {
                for (const int si : m.states) if (l.states[static_cast<std::size_t>(si)].name == name) m.default_state = si;
                if (m.default_state < 0) for (const int c : m.machines) if (l.machines[static_cast<std::size_t>(c)].name == name) m.default_state = -2 - c;
                // of a machine inside, by its path below this one
                if (m.default_state == -1) for (std::size_t si = 0; si < l.states.size(); ++si) if (l.states[si].path == m.path + "." + name) m.default_state = static_cast<int>(si);
                if (m.default_state == -1) issues.push_back(l.name + ": machine " + m.path + " has no default " + name);
            } else if (!m.states.empty()) m.default_state = m.states.front();
        }
        // a default sub-machine resolves to its own default state
        for (Machine& m : l.machines) for (int guard = 0; m.default_state <= -2 && guard < 32; ++guard) m.default_state = l.machines[static_cast<std::size_t>(-2 - m.default_state)].default_state;
        g.layers.push_back(std::move(l));
    }
    // names to indices
    auto param = [&](const std::string& n, const std::string& where) { if (n.empty()) return -1; const int p = g.parameter(n); if (p < 0) issues.push_back(where + ": no parameter " + n); return p; };
    for (Motion& m : g.motions) {
        m.param = param(m.parameter, "motion " + m.name);
        m.param_y = param(m.parameter_y, "motion " + m.name);
        for (BlendChild& c : m.children) {
            c.direct_param = param(c.direct_parameter, "motion " + m.name);
            if (c.motion >= g.motions.size()) { issues.push_back("motion " + m.name + ": child motion out of range"); c.motion = 0; }
        }
    }
    for (std::size_t li = 0; li < g.layers.size(); ++li) {
        Layer& l = g.layers[li];
        auto resolve = [&](Transition& t, const std::string& where) {
            for (Condition& c : t.conditions) c.param = param(c.parameter, where);
            if (t.exit) return;
            t.target = g.state(l, t.destination);
            if (t.target < 0) for (std::size_t mi = 0; mi < l.machines.size() && t.target < 0; ++mi) if (l.machines[mi].path == t.destination || l.machines[mi].name == t.destination) t.target = -2 - static_cast<int>(mi);
            if (t.target == -1) issues.push_back(where + ": no destination " + t.destination);
        };
        for (State& s : l.states) {
            s.speed_param = param(s.speed_parameter, s.path);
            s.cycle_offset_param = param(s.cycle_offset_parameter, s.path);
            s.mirror_param = param(s.mirror_parameter, s.path);
            s.time_param = param(s.time_parameter, s.path);
            if (s.motion >= static_cast<int>(g.motions.size())) { issues.push_back(s.path + ": motion out of range"); s.motion = -1; }
            const auto issue = distance_issue(g, li, s);
            if (!issue.empty()) issues.push_back(s.path + ": " + issue);
            for (Transition& t : s.transitions) resolve(t, s.path);
        }
        for (Machine& m : l.machines) {
            for (Transition& t : m.any_state) resolve(t, m.path + " any state");
            for (Transition& t : m.entry) resolve(t, m.path + " entry");
            for (auto& [c, ts] : m.machine_transitions) for (Transition& t : ts) resolve(t, l.machines[static_cast<std::size_t>(c)].path + " exit");
        }
    }
    return true;
}

Value graph_to_json(const Graph& g) {
    Object o;
    o.emplace_back("format", Value("jage-anim-graph"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(g.name));
    Array ps;
    for (const Parameter& p : g.parameters) { Object po; po.emplace_back("name", Value(p.name)); po.emplace_back("type", Value(std::string(parameter_name(p.type)))); po.emplace_back("default", Value(static_cast<double>(p.default_value))); ps.emplace_back(std::move(po)); }
    o.emplace_back("parameters", Value(std::move(ps)));
    Array ms;
    for (const Motion& m : g.motions) {
        Object mo;
        mo.emplace_back("name", Value(m.name));
        if (!m.clip.empty()) mo.emplace_back("clip", Value(m.clip));
        if (m.is_tree() || !m.children.empty()) {
            mo.emplace_back("blend", Value(std::string(kBlends[static_cast<std::size_t>(m.blend)])));
            if (!m.parameter.empty()) mo.emplace_back("parameter", Value(m.parameter));
            if (!m.parameter_y.empty()) mo.emplace_back("parameter_y", Value(m.parameter_y));
            if (!m.normalized_blend) mo.emplace_back("normalized_blend", Value(false));
            Array cs;
            for (const BlendChild& c : m.children) {
                Object co;
                co.emplace_back("motion", Value(static_cast<std::int64_t>(c.motion)));
                if (m.blend == BlendType::Simple1D) co.emplace_back("threshold", Value(static_cast<double>(c.threshold)));
                else if (m.blend != BlendType::Direct) co.emplace_back("position", Value(Array{Value(static_cast<double>(c.position[0])), Value(static_cast<double>(c.position[1]))}));
                else co.emplace_back("direct_parameter", Value(c.direct_parameter));
                if (c.time_scale != 1) co.emplace_back("time_scale", Value(static_cast<double>(c.time_scale)));
                if (c.mirror) co.emplace_back("mirror", Value(true));
                if (c.cycle_offset != 0) co.emplace_back("cycle_offset", Value(static_cast<double>(c.cycle_offset)));
                cs.emplace_back(std::move(co));
            }
            mo.emplace_back("children", Value(std::move(cs)));
        }
        ms.emplace_back(std::move(mo));
    }
    o.emplace_back("motions", Value(std::move(ms)));
    Array ls;
    for (const Layer& l : g.layers) {
        Object lo;
        lo.emplace_back("name", Value(l.name));
        lo.emplace_back("weight", Value(static_cast<double>(l.weight)));
        if (!l.enabled) lo.emplace_back("enabled", Value(false));
        lo.emplace_back("blending", Value(l.blending == LayerBlending::Additive ? "Additive" : "Override"));
        if (!l.mask.empty()) lo.emplace_back("mask", Value(l.mask));
        if (!l.body.empty()) { Array parts; for (const std::string& part : l.body) parts.emplace_back(part); lo.emplace_back("body", Value(std::move(parts))); }
        if (l.synced_layer >= 0) { lo.emplace_back("synced_layer", Value(static_cast<std::int64_t>(l.synced_layer))); lo.emplace_back("sync_timing", Value(l.sync_timing)); Array sm; for (const int x : l.synced_motions) sm.emplace_back(static_cast<std::int64_t>(x)); lo.emplace_back("synced_motions", Value(std::move(sm))); }
        if (l.ik_pass) lo.emplace_back("ik_pass", Value(true));
        if (!l.machines.empty()) lo.emplace_back("machine", write_machine(l, 0));
        ls.emplace_back(std::move(lo));
    }
    o.emplace_back("layers", Value(std::move(ls)));
    return Value(std::move(o));
}

bool mask_from_json(const Value& v, AvatarMask& out, std::string& error) {
    if (v.type() != Type::Object || text(v.find("format")) != "jage-avatar-mask") { error = "not a jage-avatar-mask document"; return false; }
    if (core::newer_format(v, "jage-avatar-mask", error)) return false;
    out = AvatarMask{};
    out.default_weight = num(v.find("default_weight"), 0);
    if (const Array* bs = arr(v, "bones")) for (const Value& b : *bs) out.bones.emplace_back(text(b.find("bone")), num(b.find("weight"), 1));
    if (const Array* ss = arr(v, "slots")) for (const Value& s : *ss) out.slots.emplace_back(text(s.find("slot")), num(s.find("weight"), 1));
    return true;
}

Value mask_to_json(const AvatarMask& m) {
    Object o;
    o.emplace_back("format", Value("jage-avatar-mask"));
    o.emplace_back("version", Value(1));
    o.emplace_back("default_weight", Value(static_cast<double>(m.default_weight)));
    Array bs;
    for (const auto& [bone, w] : m.bones) { Object b; b.emplace_back("bone", Value(bone)); b.emplace_back("weight", Value(static_cast<double>(w))); bs.emplace_back(std::move(b)); }
    o.emplace_back("bones", Value(std::move(bs)));
    if (!m.slots.empty()) {
        Array ss;
        for (const auto& [slot, w] : m.slots) { Object so; so.emplace_back("slot", Value(slot)); so.emplace_back("weight", Value(static_cast<double>(w))); ss.emplace_back(std::move(so)); }
        o.emplace_back("slots", Value(std::move(ss)));
    }
    return Value(std::move(o));
}

Value transition_to_json(const Transition& t) { return write_transition_json(t); }

}  // namespace jage::animation
