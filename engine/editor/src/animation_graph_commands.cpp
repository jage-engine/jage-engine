// The commands anim.graph.* (manual 32, "Editor"): each edit reads the document, changes the typed graph and writes it back as one
// undo step, or with live=true changes the graph the running game plays, which anim.graph.keep writes.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>

#include "animation_docs.hpp"
#include "animation_graph.hpp"
#include "animation_preview.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/distance.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/image.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using namespace anim_docs;
using core::json::Array;
using core::json::Object;
using core::json::Type;
namespace an = animation;

// --- a graph's lists -----------------------------------------------------------------------------

template <typename T> T& at(std::vector<T>& v, int i) { return v[static_cast<std::size_t>(i)]; }
template <typename T> const T& at(const std::vector<T>& v, int i) { return v[static_cast<std::size_t>(i)]; }
template <typename T> bool holds(const std::vector<T>& v, int i) { return i >= 0 && static_cast<std::size_t>(i) < v.size(); }

// the layer whose machines layer `li` runs: its own, or the one it is synced to
int machines_of(const an::Graph& g, int li) {
    const int source = at(g.layers, li).synced_layer;
    return source != li && holds(g.layers, source) ? source : li;
}
// where layer `li` keeps the motion of state `si`
int& motion_slot(an::Graph& g, int li, int si) {
    const int source = machines_of(g, li);
    if (source == li) return at(at(g.layers, li).states, si).motion;
    std::vector<int>& own = at(g.layers, li).synced_motions;
    if (own.size() < at(g.layers, source).states.size()) own.resize(at(g.layers, source).states.size(), -1);
    return at(own, si);
}
int motion_at(const an::Graph& g, int li, int si) {
    const int source = machines_of(g, li);
    if (source == li) return at(at(g.layers, li).states, si).motion;
    const std::vector<int>& own = at(g.layers, li).synced_motions;
    return holds(own, si) ? at(own, si) : -1;
}

int machine_of(const an::Layer& l, std::string_view key) {
    if (key.empty()) return 0;
    for (std::size_t i = 0; i < l.machines.size(); ++i) if (l.machines[i].path == key) return static_cast<int>(i);
    for (std::size_t i = 0; i < l.machines.size(); ++i) if (l.machines[i].name == key) return static_cast<int>(i);
    for (std::size_t i = 0; i < l.machines.size(); ++i) {
        const std::string& p = l.machines[i].path;
        if (p.size() > key.size() && p.ends_with(key) && p[p.size() - key.size() - 1] == '.') return static_cast<int>(i);
    }
    return -1;
}
// what a destination's text names: a state, -2 - machine, or -1
int target_of(const an::Graph& g, const an::Layer& l, std::string_view text) {
    if (const int s = g.state(l, text); s >= 0) return s;
    for (std::size_t i = 0; i < l.machines.size(); ++i) if (l.machines[i].path == text || l.machines[i].name == text) return -2 - static_cast<int>(i);
    return -1;
}
void count_motion(const an::Graph& g, int motion, std::vector<int>& uses, int depth = 0) {
    if (!holds(g.motions, motion) || depth > 16) return;
    if (at(uses, motion)++ > 0) return;
    for (const an::BlendChild& c : at(g.motions, motion).children) count_motion(g, static_cast<int>(c.motion), uses, depth + 1);
}
std::vector<int> motion_uses(const an::Graph& g) {
    std::vector<int> uses(g.motions.size(), 0);
    for (const an::Layer& l : g.layers) {
        for (const an::State& s : l.states) count_motion(g, s.motion, uses);
        for (const int m : l.synced_motions) count_motion(g, m, uses);
    }
    return uses;
}

// Per layer and machine the machine inside it that gives it its default state, -1 for a default of its own.
using DefaultFrom = std::vector<std::vector<int>>;
DefaultFrom defaults_from(const an::Graph& g) {
    DefaultFrom out;
    for (const an::Layer& l : g.layers) {
        std::vector<int>& of = out.emplace_back(l.machines.size(), -1);
        for (std::size_t m = 0; m < l.machines.size(); ++m) {
            const int first = l.machines[m].default_state;
            if (first < 0 || at(l.states, first).machine == static_cast<int>(m)) continue;
            for (const int c : l.machines[m].machines) if (at(l.machines, c).default_state == first) of[m] = c;
        }
    }
    return out;
}

template <typename F> void each_transition(an::Layer& l, F&& f) {
    for (an::State& s : l.states) f(s.transitions);
    for (an::Machine& m : l.machines) {
        f(m.any_state);
        f(m.entry);
        for (auto& [c, ts] : m.machine_transitions) f(ts);
    }
}

// An edit leaves lists of machines and states and the targets of the transitions. This puts both lists in the order a file is read in,
// drops what no machine holds any more, and gives every path, destination and synced motion its place.
void settle_layer(an::Graph& g, int li, const std::vector<int>& default_from) {
    an::Layer& l = at(g.layers, li);
    const auto first_of = [&](int m) {
        for (std::size_t depth = 0; depth < l.machines.size() && holds(default_from, m) && holds(l.machines, at(default_from, m)); ++depth) m = at(default_from, m);
        return at(l.machines, m).default_state;
    };
    for (std::size_t m = 0; m < default_from.size() && m < l.machines.size(); ++m) l.machines[m].default_state = first_of(static_cast<int>(m));
    std::vector<int> machines, states;
    const std::function<void(int, int)> walk = [&](int m, int parent) {
        an::Machine& machine = at(l.machines, m);
        machine.parent = parent;
        machine.path = parent < 0 ? l.name : at(l.machines, parent).path + "." + machine.name;
        machines.push_back(m);
        for (const int s : machine.states) {
            states.push_back(s);
            at(l.states, s).machine = m;
            at(l.states, s).path = machine.path + "." + at(l.states, s).name;
        }
        for (const int c : machine.machines) walk(c, m);
    };
    walk(0, -1);
    std::vector<int> machine_now(l.machines.size(), -1), state_now(l.states.size(), -1);
    for (std::size_t i = 0; i < machines.size(); ++i) at(machine_now, machines[i]) = static_cast<int>(i);
    for (std::size_t i = 0; i < states.size(); ++i) at(state_now, states[i]) = static_cast<int>(i);
    std::vector<an::Machine> ms;
    std::vector<an::State> ss;
    for (const int m : machines) ms.push_back(std::move(at(l.machines, m)));
    for (const int s : states) ss.push_back(std::move(at(l.states, s)));
    l.machines = std::move(ms);
    l.states = std::move(ss);
    for (an::State& s : l.states) s.machine = at(machine_now, s.machine);
    for (an::Machine& m : l.machines) {
        for (int& s : m.states) s = at(state_now, s);
        for (int& c : m.machines) c = at(machine_now, c);
        if (m.parent >= 0) m.parent = at(machine_now, m.parent);
        m.default_state = m.default_state >= 0 ? at(state_now, m.default_state) : -1;
        std::erase_if(m.machine_transitions, [&](const auto& exit) { return at(machine_now, exit.first) < 0; });
        for (auto& [c, ts] : m.machine_transitions) c = at(machine_now, c);
        std::erase_if(m.machine_transitions, [&](const auto& exit) { return std::ranges::find(m.machines, exit.first) == m.machines.end(); });
    }
    // a machine whose first state went starts in what is left, a machine inside before nothing
    for (std::size_t i = l.machines.size(); i-- > 0;) {
        an::Machine& m = l.machines[i];
        if (m.default_state >= 0) continue;
        if (!m.states.empty()) m.default_state = m.states.front();
        else for (const int c : m.machines) if (m.default_state < 0) m.default_state = at(l.machines, c).default_state;
    }
    each_transition(l, [&](std::vector<an::Transition>& ts) {
        std::erase_if(ts, [&](const an::Transition& t) { return t.target >= 0 ? at(state_now, t.target) < 0 : t.target <= -2 && at(machine_now, -2 - t.target) < 0; });
        for (an::Transition& t : ts) {
            if (t.exit || t.target == -1) continue;
            t.target = t.target >= 0 ? at(state_now, t.target) : -2 - at(machine_now, -2 - t.target);
            if (target_of(g, l, t.destination) == t.target) continue;
            const std::string& path = t.target >= 0 ? at(l.states, t.target).path : at(l.machines, -2 - t.target).path;
            const std::string below = t.target >= 0 ? path.substr(l.name.size() + 1) : at(l.machines, -2 - t.target).name;
            t.destination = target_of(g, l, below) == t.target ? below : path;
        }
    });
    for (std::size_t other = 0; other < g.layers.size(); ++other) {
        an::Layer& synced = g.layers[other];
        if (synced.synced_layer != li || static_cast<int>(other) == li || synced.synced_motions.empty()) continue;
        std::vector<int> own(l.states.size(), -1);
        for (std::size_t s = 0; s < synced.synced_motions.size() && s < state_now.size(); ++s) if (state_now[s] >= 0) at(own, state_now[s]) = synced.synced_motions[s];
        synced.synced_motions = std::move(own);
    }
}
void settle(an::Graph& g, const std::vector<int>& used_before, const DefaultFrom& default_from) {
    for (std::size_t li = 0; li < g.layers.size(); ++li) settle_layer(g, static_cast<int>(li), li < default_from.size() ? default_from[li] : std::vector<int>{});
    // a clip or a blend tree the edit let go; one no state used before stays as it was
    const std::vector<int> uses = motion_uses(g);
    std::vector<int> now(g.motions.size(), -1);
    std::vector<an::Motion> kept;
    for (std::size_t m = 0; m < g.motions.size(); ++m) {
        if (uses[m] == 0 && m < used_before.size() && used_before[m] > 0) continue;
        now[m] = static_cast<int>(kept.size());
        kept.push_back(std::move(g.motions[m]));
    }
    g.motions = std::move(kept);
    const auto moved = [&](int m) { return holds(now, m) ? at(now, m) : -1; };
    for (an::Motion& m : g.motions) for (an::BlendChild& c : m.children) c.motion = static_cast<std::uint32_t>(std::max(0, moved(static_cast<int>(c.motion))));
    for (an::Layer& l : g.layers) {
        for (an::State& s : l.states) s.motion = moved(s.motion);
        for (int& m : l.synced_motions) m = moved(m);
    }
}

// --- the graph a running game plays ----------------------------------------------------------------

struct LiveGraph {
    std::uint64_t id = 0;
    std::string before;                        // the file's text the edits began from
    std::optional<core::ContentHash> read_as;
    an::Graph graph;
    std::vector<an::Graph> undo, redo;
    std::string last;                          // what the last edit changed, which one with merge=true joins
};
struct LiveGraphs : CommandState { std::map<std::string, LiveGraph> by_path; };

std::map<std::string, LiveGraph>& live_graphs(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("anim.graph.live");
    if (slot == nullptr) slot = std::make_unique<LiveGraphs>();
    return static_cast<LiveGraphs&>(*slot).by_path;
}

bool parse_graph(const Value& v, an::Graph& g, std::string& error) {
    std::vector<std::string> issues;
    if (an::graph_from_json(v, g, issues)) return true;
    error = issues.empty() ? "graph unreadable" : issues.front();
    return false;
}
bool graph_path(Session& s, const CommandArgs& a, std::string& path, std::string& error) {
    path = a.str("path");
    if (below_assets(s, path, ".animgraph.json")) return true;
    error = "path must name a .animgraph.json below the assets folder";
    return false;
}
void show_live(Session& s, const std::string& path, LiveGraph& live, an::Graph next) {
    // names to indices, as a file of it is read
    std::string error;
    if (parse_graph(an::graph_to_json(next), live.graph, error) && s.world() != nullptr) an::change_graph(*s.world(), live.id, live.graph);
    (void)path;
    s.touch("animation");
}

// One edit: `op` changes the typed graph, then it is written with the text before on the undo history, or given to the running game.
template <typename F> CommandResult edit_graph(Session& s, const CommandArgs& a, F&& op) {
    std::string path, error;
    if (!graph_path(s, a, path, error)) return CommandResult::fail(error);
    const bool live = a.flag("live");
    if (live && s.world() == nullptr) return CommandResult::fail("not playing: live changes the graph a running game plays");
    LiveGraph* running = nullptr;
    LiveGraph fresh;
    if (live) if (const auto it = live_graphs(s).find(path); it != live_graphs(s).end()) running = &it->second;
    an::Graph g;
    if (running != nullptr) g = running->graph;
    else {
        Value v;
        if (!read_doc(s, path, v, error, &fresh.before, &fresh.read_as) || !parse_graph(v, g, error)) return CommandResult::fail(error);
        if (live) {
            const auto record = record_at(s, "graph", path, error);
            if (record == nullptr) return CommandResult::fail(error);
            fresh.id = record->id.value;
            fresh.graph = g;
        }
    }
    const an::Graph was = live ? g : an::Graph{};
    const std::vector<int> used = motion_uses(g);
    DefaultFrom default_from = defaults_from(g);
    Value result = Value(Object{});
    if (!op(g, default_from, error, result)) return CommandResult::fail(error);
    settle(g, used, default_from);
    if (!live) return write_doc(s, path, an::graph_to_json(g), fresh.before, fresh.read_as, std::move(result));
    if (running == nullptr) running = &(live_graphs(s)[path] = std::move(fresh));
    const std::string what = std::string(a.command) + "|" + a.str("layer") + "|" + a.str("state") + "|" + a.str("node") + "|" + std::to_string(a.num("index", -1));
    if (!a.flag("merge") || running->last != what || running->undo.empty()) {
        running->undo.push_back(was);
        if (running->undo.size() > Session::kUndoStepsKept) running->undo.erase(running->undo.begin());
    }
    running->last = what;
    running->redo.clear();
    show_live(s, path, *running, std::move(g));
    result.set("path", Value(path));
    result.set("live", Value(true));
    return CommandResult::success(std::move(result));
}

// --- names in a call ---------------------------------------------------------------------------------

int layer_of(const an::Graph& g, const CommandArgs& a, std::string& error, const char* key = "layer") {
    const Value* l = a.get(key);
    if (g.layers.empty()) { error = "the graph has no layer"; return -1; }
    if (l == nullptr) return 0;
    std::string name = l->type() == Type::String ? l->as_string() : std::string();
    for (std::size_t i = 0; i < g.layers.size(); ++i) if (l->type() == Type::String && g.layers[i].name == name) return static_cast<int>(i);
    // a number, also as the text a command line gives
    const bool digits = !name.empty() && std::ranges::all_of(name, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }) && name.size() < 6;
    const int i = l->is_number() ? static_cast<int>(l->as_double()) : digits ? std::stoi(name) : -1;
    if (holds(g.layers, i)) return i;
    error = "no layer " + (l->type() == Type::String ? name : std::to_string(i));
    return -1;
}
int state_of(const an::Graph& g, const an::Layer& l, const CommandArgs& a, std::string& error, const char* key = "state") {
    const int s = g.state(l, a.str(key));
    if (s < 0) error = "no state " + a.str(key);
    return s;
}
bool free_name(const an::Layer& l, int machine, const std::string& name, std::string& error, int but_state = -1, int but_machine = -1) {
    if (name.empty()) { error = "it needs a name"; return false; }
    for (const int s : at(l.machines, machine).states) if (s != but_state && at(l.states, s).name == name) { error = "state " + name + " exists"; return false; }
    for (const int m : at(l.machines, machine).machines) if (m != but_machine && at(l.machines, m).name == name) { error = "sub-state machine " + name + " exists"; return false; }
    return true;
}
constexpr std::pair<std::string_view, an::ParameterType> kTypes[] = {{"float", an::ParameterType::Float}, {"int", an::ParameterType::Int}, {"bool", an::ParameterType::Bool}, {"trigger", an::ParameterType::Trigger}};
constexpr std::pair<std::string_view, an::ConditionMode> kModes[] = {{"if", an::ConditionMode::If}, {"if_not", an::ConditionMode::IfNot}, {"greater", an::ConditionMode::Greater},
                                                                    {"less", an::ConditionMode::Less}, {"equals", an::ConditionMode::Equals}, {"not_equal", an::ConditionMode::NotEqual}};
constexpr std::pair<std::string_view, an::BlendType> kBlends[] = {{"1d", an::BlendType::Simple1D}, {"2d_directional", an::BlendType::SimpleDirectional2D}, {"2d_freeform_directional", an::BlendType::FreeformDirectional2D},
                                                                 {"2d_freeform_cartesian", an::BlendType::FreeformCartesian2D}, {"direct", an::BlendType::Direct}};
constexpr std::pair<std::string_view, an::Interruption> kInterruptions[] = {{"none", an::Interruption::None}, {"source", an::Interruption::Source}, {"destination", an::Interruption::Destination},
                                                                           {"source_then_destination", an::Interruption::SourceThenDestination}, {"destination_then_source", an::Interruption::DestinationThenSource}};
template <typename T, std::size_t N> bool named(const std::pair<std::string_view, T> (&table)[N], const std::string& text, std::string_view what, T& out, std::string& error) {
    std::string all;
    for (const auto& [name, value] : table) {
        if (name == text) { out = value; return true; }
        all += (all.empty() ? "" : ", ") + std::string(name);
    }
    error = std::string(what) + " must be one of " + all;
    return false;
}
template <typename T, std::size_t N> std::string name_of(const std::pair<std::string_view, T> (&table)[N], T value) {
    for (const auto& [name, v] : table) if (v == value) return std::string(name);
    return {};
}
void put(const CommandArgs& a, std::string_view key, float& out) { if (a.get(key) != nullptr) out = static_cast<float>(a.num(key)); }
void put(const CommandArgs& a, std::string_view key, bool& out) { if (a.get(key) != nullptr) out = a.flag(key); }
bool put_parameter(const an::Graph& g, const CommandArgs& a, std::string_view key, std::string& out, std::string& error) {
    if (a.get(key) == nullptr) return true;
    const std::string name = a.str(key);
    if (!name.empty() && g.parameter(name) < 0) { error = "no parameter " + name; return false; }
    out = name;
    return true;
}
void each_parameter_name(an::Graph& g, const std::function<void(std::string&)>& f) {
    for (an::Motion& m : g.motions) { f(m.parameter); f(m.parameter_y); for (an::BlendChild& c : m.children) f(c.direct_parameter); }
    for (an::Layer& l : g.layers) {
        for (an::State& s : l.states) for (std::string* p : {&s.speed_parameter, &s.cycle_offset_parameter, &s.mirror_parameter, &s.time_parameter}) f(*p);
        each_transition(l, [&](std::vector<an::Transition>& ts) { for (an::Transition& t : ts) for (an::Condition& c : t.conditions) f(c.parameter); });
    }
}

// --- motions -------------------------------------------------------------------------------------------

// a motion for a clip id (16 hex digits), reused when the graph has one
int motion_for(an::Graph& g, const std::string& clip, const std::string& name) {
    for (std::size_t i = 0; i < g.motions.size(); ++i) if (g.motions[i].clip == clip) return static_cast<int>(i);
    an::Motion m;
    m.clip = clip;
    m.name = name.empty() ? clip : name;
    g.motions.push_back(std::move(m));
    return static_cast<int>(g.motions.size() - 1);
}
// the motion clip= (a path or an asset id) and clip_name= name, -1 for no clip
bool motion_of(Session& s, an::Graph& g, const CommandArgs& a, const std::string& name, int& motion, std::string& error) {
    const std::string clip = a.str("clip"), take = a.str("clip_name");
    motion = -1;
    if (clip.empty()) {
        if (take.empty()) return true;
        error = "clip_name needs clip";
        return false;
    }
    std::string id;
    if (!clip_id_of(s, clip, take, id, error)) return false;
    motion = motion_for(g, id, name);
    return true;
}
// what a clip is called when the call gives no name: the take, or the file
std::string clip_title(const CommandArgs& a) {
    if (!a.str("clip_name").empty()) return a.str("clip_name");
    const std::string file(platform::file_name(a.str("clip")));
    return file.substr(0, file.find('.'));
}
// a blend tree other states or trees play too is copied before an edit
int own_motion(an::Graph& g, int motion) {
    int uses = 0;
    for (const an::Layer& l : g.layers) {
        for (const an::State& s : l.states) uses += s.motion == motion ? 1 : 0;
        for (const int m : l.synced_motions) uses += m == motion ? 1 : 0;
    }
    for (const an::Motion& m : g.motions) for (const an::BlendChild& c : m.children) uses += static_cast<int>(c.motion) == motion ? 1 : 0;
    if (uses < 2) return motion;
    g.motions.push_back(an::Motion(at(g.motions, motion)));
    return static_cast<int>(g.motions.size() - 1);
}
// The blend tree of a state, or the one inside it that node= names by child indices ("1/0"); -1 with the error.
int tree_at(an::Graph& g, int li, int si, const std::string& node, std::string& error) {
    int motion = motion_at(g, li, si);
    if (!holds(g.motions, motion) || !at(g.motions, motion).is_tree()) { error = "the state plays no blend tree (anim.graph.set_blend makes one)"; return -1; }
    motion = motion_slot(g, li, si) = own_motion(g, motion);
    for (std::size_t from = 0; from < node.size();) {
        const std::size_t end = std::min(node.find('/', from), node.size());
        const std::string part = node.substr(from, end - from);
        const bool digits = !part.empty() && part.size() < 6 && std::ranges::all_of(part, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
        const int child = digits ? std::stoi(part) : -1;
        if (!holds(at(g.motions, motion).children, child)) { error = "no child " + part + " in the blend tree"; return -1; }
        const int below = static_cast<int>(at(at(g.motions, motion).children, child).motion);
        if (!holds(g.motions, below) || !at(g.motions, below).is_tree()) { error = "child " + node.substr(0, end) + " is a clip, no blend tree"; return -1; }
        const int own = own_motion(g, below);
        at(at(g.motions, motion).children, child).motion = static_cast<std::uint32_t>(own);
        motion = own;
        from = end + 1;
    }
    return motion;
}
bool read_child(const an::Graph& g, const CommandArgs& a, an::BlendChild& c, std::string& error) {
    put(a, "threshold", c.threshold);
    put(a, "time_scale", c.time_scale);
    put(a, "cycle_offset", c.cycle_offset);
    put(a, "mirror", c.mirror);
    if (const Value* p = a.get("position"); p != nullptr) {
        if (p->type() != Type::Array || p->as_array().size() != 2 || !p->as_array()[0].is_number() || !p->as_array()[1].is_number()) { error = "position is [x, y]"; return false; }
        c.position[0] = static_cast<float>(p->as_array()[0].as_double());
        c.position[1] = static_cast<float>(p->as_array()[1].as_double());
    }
    return put_parameter(g, a, "parameter", c.direct_parameter, error);
}
Value child_json(const an::Graph& g, const an::Motion& tree, const an::BlendChild& c);
Value motion_json(const an::Graph& g, int motion, int depth = 0) {
    if (!holds(g.motions, motion) || depth > 16) return Value();
    const an::Motion& m = at(g.motions, motion);
    Value v = obj({{"name", Value(m.name)}});
    if (!m.is_tree()) { v.set("clip", Value(m.clip)); return v; }
    v.set("blend", Value(name_of(kBlends, m.blend)));
    v.set("parameter", Value(m.parameter));
    if (!m.parameter_y.empty()) v.set("parameter_y", Value(m.parameter_y));
    if (m.blend == an::BlendType::Direct) v.set("normalized", Value(m.normalized_blend));
    Array children;
    for (const an::BlendChild& c : m.children) {
        Value child = child_json(g, m, c);
        child.set("motion", motion_json(g, static_cast<int>(c.motion), depth + 1));
        children.push_back(std::move(child));
    }
    v.set("children", Value(std::move(children)));
    return v;
}
Value child_json(const an::Graph&, const an::Motion& tree, const an::BlendChild& c) {
    Value v = Value(Object{});
    if (tree.blend == an::BlendType::Simple1D) v.set("threshold", num(static_cast<double>(c.threshold)));
    else if (tree.blend == an::BlendType::Direct) v.set("parameter", Value(c.direct_parameter));
    else v.set("position", Value(Array{num(static_cast<double>(c.position[0])), num(static_cast<double>(c.position[1]))}));
    if (c.time_scale != 1) v.set("time_scale", num(static_cast<double>(c.time_scale)));
    if (c.mirror) v.set("mirror", Value(true));
    if (c.cycle_offset != 0) v.set("cycle_offset", num(static_cast<double>(c.cycle_offset)));
    return v;
}

// --- the commands --------------------------------------------------------------------------------------

constexpr CommandParam kLive{"live", "bool", "while playing: change the graph the game plays and leave the file, until anim.graph.keep writes it", false};
constexpr CommandParam kMerge{"merge", "bool", "with live: join the undo step of the same edit before, as a slider's", false};
constexpr CommandParam kGraph{"path", "string", "the .animgraph.json below the assets folder", true};
constexpr CommandParam kAnyLayer{"layer", "string", "name or index (default 0)", false};
constexpr CommandParam kThisState{"state", "string", "the state's name or path", true};
constexpr CommandParam kNode{"node", "string", "a blend tree inside the state's, by child indices (\"1\" or \"1/0\"; default the state's own)", false};
constexpr CommandParam kClipRef{"clip", "string", "a .clip.json or a model below the assets folder, or a clip asset id (16 hex digits); the graph stores the id", false};
constexpr CommandParam kClipName{"clip_name", "string", "the clip of a model named in clip", false};

constexpr CommandParam kNew[] = {{"path", "string", "the new .animgraph.json below the assets folder", true}, {"name", "string", "the graph's name (default: the file name)", false}};
constexpr CommandParam kGet[] = {kGraph, {"live", "bool", "while playing: the graph as the game plays it, with the edits that wait for anim.graph.keep", false}};
constexpr CommandParam kAddParameter[] = {kGraph, {"name", "string", "the parameter", true}, {"type", "string", "float, int, bool or trigger", false}, {"default", "number", "its default value", false}, kLive};
constexpr CommandParam kSetParameter[] = {kGraph, {"name", "string", "the parameter", true}, {"new_name", "string", "its new name, also in every condition, state and blend tree", false}, {"type", "string", "float, int, bool or trigger", false},
                                          {"default", "number", "its default value", false}, kLive};
constexpr CommandParam kRemoveParameter[] = {kGraph, {"name", "string", "the parameter", true}, kLive};
constexpr CommandParam kLayerWeight{"weight", "number", "0..1", false};
constexpr CommandParam kLayerBlending{"blending", "string", "override or additive", false};
constexpr CommandParam kLayerMask{"mask", "string", "an avatar mask: an .avatarmask.json below the assets folder or its asset id (empty: every bone); the layer stores the id", false};
constexpr CommandParam kLayerBody{"body", "array", "the parts of the body it shows on: hips, spine, head, left_arm, right_arm, left_fingers, right_fingers, left_leg, right_leg (empty: the whole body)", false};
constexpr CommandParam kLayerOn{"enabled", "bool", "off: the layer stands still and shows nothing, its weight stays", false};
constexpr CommandParam kAddLayer[] = {kGraph, {"name", "string", "the layer", true}, kLayerBlending, kLayerWeight, kLayerMask, kLayerBody, kLayerOn, kLive};
constexpr CommandParam kSetLayer[] = {kGraph, {"layer", "string", "name or index", true}, {"name", "string", "its new name", false}, kLayerBlending, kLayerWeight, kLayerMask, kLayerBody, kLayerOn,
                                      {"synced_layer", "string", "a layer below it whose state machine it runs with motions of its own (empty: its own machine)", false}, {"sync_timing", "bool", "a synced layer's lengths count in the timing", false}, kLive, kMerge};
constexpr CommandParam kMoveLayer[] = {kGraph, {"layer", "string", "name or index", true}, {"to", "number", "its new index; 1 is right above the base layer, which stays first", true}, kLive};
constexpr CommandParam kRemoveLayer[] = {kGraph, {"layer", "string", "name or index", true}, kLive};
constexpr CommandParam kTakeStates{"states", "array", "states that move into it, by name or path; their transitions stay", false};
constexpr CommandParam kTakeMachines{"machines", "array", "sub-state machines that move into it, by name or path", false};
constexpr CommandParam kAddMachine[] = {kGraph, kAnyLayer, {"name", "string", "the sub-state machine", true}, {"machine", "string", "the machine it goes into, by name or path (default the layer's root)", false}, kTakeStates, kTakeMachines, kLive};
constexpr CommandParam kSetMachine[] = {kGraph, kAnyLayer, {"machine", "string", "the sub-state machine's name or path (the layer's name: its root, which takes states and machines only)", true}, {"name", "string", "its new name", false},
                                        {"into", "string", "the machine to move it into (empty: the layer's root)", false}, kTakeStates, kTakeMachines, {"default", "bool", "the machine around it starts in it", false}, kLive};
constexpr CommandParam kRemoveMachine[] = {kGraph, kAnyLayer, {"machine", "string", "the sub-state machine's name or path; its states go with it", true}, kLive};
constexpr CommandParam kSpeed{"speed", "number", "playback speed", false};
constexpr CommandParam kTag{"tag", "string", "a tag game code reads", false};
constexpr CommandParam kDistance{"distance", "string", "base clip distance marker: start, stop, pivot, landing or empty for timed playback", false};
constexpr CommandParam kDefault{"default", "bool", "its machine starts in this state", false};
constexpr CommandParam kAddState[] = {kGraph, kAnyLayer, {"name", "string", "the state, unique in its machine", true}, {"machine", "string", "the sub-state machine it goes into, by name or path (default the layer's root)", false},
                                      kClipRef, kClipName, kSpeed, kTag, kDistance, kDefault, kLive};
constexpr CommandParam kSetState[] = {kGraph, kAnyLayer, kThisState, {"name", "string", "its new name", false}, {"machine", "string", "the machine to move it into (empty: the layer's root)", false}, kClipRef, kClipName, kSpeed,
                                      {"speed_parameter", "string", "a parameter that multiplies the speed (empty: none)", false}, {"time_parameter", "string", "a parameter that is the state's normalised time (empty: none)", false},
                                      {"cycle_offset", "number", "where in the clip the state starts, 0..1", false}, {"cycle_offset_parameter", "string", "a parameter in its place (empty: none)", false},
                                      {"mirror", "bool", "left and right swapped", false}, {"mirror_parameter", "string", "a parameter in its place (empty: none)", false}, {"write_defaults", "bool", "properties no clip of the state drives go back to their start values", false},
                                      kTag, {"root_motion", "bool", "the state moves the character when the animator applies root motion", false}, kDistance, kDefault, kLive};
constexpr CommandParam kPartIndex{"index", "number", "the part, from 0", true};
constexpr CommandParam kPartTake{"clip_name", "string", "the take of a model the part's clip names by its path", false};
constexpr CommandParam kAddPart[] = {kGraph, kAnyLayer, kThisState, {"part", "object", "the part: its kind (anim.modifier.kinds lists them), that kind's fields, and enabled; an asset by its id or its path", true},
                                     {"at", "number", "the place it takes, from 0 (default: the end)", false}, kPartTake, kLive};
constexpr CommandParam kSetPart[] = {kGraph, kAnyLayer, kThisState, kPartIndex, {"part", "object", "the fields to change; null takes one back to its default, enabled false switches the part off", true}, kPartTake, kLive, kMerge};
constexpr CommandParam kMovePart[] = {kGraph, kAnyLayer, kThisState, kPartIndex, {"to", "number", "its new place in the state, from 0", false}, {"to_state", "string", "another state of the layer that takes it", false}, kLive};
constexpr CommandParam kRemovePart[] = {kGraph, kAnyLayer, kThisState, kPartIndex, kLive};
constexpr CommandParam kRemoveState[] = {kGraph, kAnyLayer, kThisState, kLive};
constexpr CommandParam kFrom{"from", "string", "a state, a sub-state machine (from its exit), \"any\" or \"entry\"", true};
constexpr CommandParam kInMachine{"machine", "string", "for any and entry: the machine they belong to (default the layer's root)", false};
constexpr CommandParam kConditions{"conditions", "array", "[{parameter, mode (if, if_not, greater, less, equals, not_equal), threshold}]", false};
constexpr CommandParam kDuration{"duration", "number", "seconds (fixed) or a share of the source state", false};
constexpr CommandParam kFixed{"fixed_duration", "bool", "duration in seconds (default true)", false};
constexpr CommandParam kHasExit{"has_exit_time", "bool", "waits for exit_time", false};
constexpr CommandParam kExit{"exit_time", "number", "normalised time of the source", false};
constexpr CommandParam kOffset{"offset", "number", "normalised start of the destination", false};
constexpr CommandParam kInterrupt{"interruption", "string", "who may break it off: none, source, destination, source_then_destination, destination_then_source", false};
constexpr CommandParam kOrdered{"ordered_interruption", "bool", "only a transition above it in the source's list breaks it off (default true)", false};
constexpr CommandParam kToSelf{"can_transition_to_self", "bool", "from any: also while its destination plays (default true)", false};
constexpr CommandParam kMute{"mute", "bool", "it never fires", false};
constexpr CommandParam kSolo{"solo", "bool", "of its source only the solo ones fire", false};
constexpr CommandParam kIndex{"index", "number", "the transition's index in the source's list", true};
constexpr CommandParam kAddTransition[] = {kGraph, kAnyLayer, kFrom, {"to", "string", "the destination state or sub-state machine, or \"exit\"", true}, kInMachine, kConditions, kDuration, kFixed, kHasExit, kExit, kOffset, kInterrupt, kOrdered, kToSelf, kMute, kSolo, kLive};
constexpr CommandParam kSetTransition[] = {kGraph, kAnyLayer, kFrom, kIndex, {"to", "string", "the new destination state or sub-state machine, or \"exit\"", false}, {"to_index", "number", "its new place in the source's list; the first that fires wins", false},
                                           kInMachine, kConditions, kDuration, kFixed, kHasExit, kExit, kOffset, kInterrupt, kOrdered, kToSelf, kMute, kSolo, kLive, kMerge};
constexpr CommandParam kRemoveTransition[] = {kGraph, kAnyLayer, kFrom, kIndex, kInMachine, kLive};
constexpr CommandParam kSetBlend[] = {kGraph, kAnyLayer, kThisState, kNode, {"type", "string", "1d, 2d_directional, 2d_freeform_directional, 2d_freeform_cartesian or direct (default 1d)", false},
                                      {"parameter", "string", "the float parameter it blends by (default for a new tree: the graph's first float, else a new one named Blend)", false}, {"parameter_y", "string", "the second one of a 2D tree", false},
                                      {"normalized", "bool", "direct: shares over 1 in all are scaled to 1 (default true)", false}, kLive};
constexpr CommandParam kThreshold{"threshold", "number", "1D: the parameter's value at which it plays alone", false};
constexpr CommandParam kPosition{"position", "array", "2D: [x, y], the values of both parameters at which it plays alone", false};
constexpr CommandParam kChildParameter{"parameter", "string", "direct: the parameter that is its share", false};
constexpr CommandParam kTimeScale{"time_scale", "number", "its speed in the blend (default 1)", false};
constexpr CommandParam kChildMirror{"mirror", "bool", "left and right swapped", false};
constexpr CommandParam kChildOffset{"cycle_offset", "number", "where in the clip it starts, 0..1", false};
constexpr CommandParam kAddBlendClip[] = {kGraph, kAnyLayer, kThisState, kNode, kClipRef, kClipName, {"tree", "bool", "a blend tree in place of a clip", false}, kThreshold, kPosition, kChildParameter, kTimeScale, kChildMirror, kChildOffset, kLive};
constexpr CommandParam kChildIndex{"index", "number", "the clip's index in the blend tree", true};
constexpr CommandParam kSetBlendClip[] = {kGraph, kAnyLayer, kThisState, kNode, kChildIndex, kClipRef, kClipName, kThreshold, kPosition, kChildParameter, kTimeScale, kChildMirror, kChildOffset, kLive, kMerge};
constexpr CommandParam kRemoveBlendClip[] = {kGraph, kAnyLayer, kThisState, kNode, kChildIndex, kLive};
constexpr CommandParam kBlend[] = {kGraph, kAnyLayer, kThisState, kNode, {"values", "object", "parameter values by name (default: each parameter's own default)", false}, {"live", "bool", "while playing: of the graph as the game plays it", false}};
constexpr CommandParam kPreview[] = {kGraph, kAnyLayer, {"state", "string", "the state to play, by name or path (default: the one the layer starts in)", false}, {"from", "string", "play a transition in place of a state: the state or sub-state machine it leaves, any or entry", false},
                                     {"machine", "string", "with from=any or entry: the machine it stands in", false}, {"index", "number", "which transition of from, from 0", false}, {"clip", "string", "play one clip alone: its path or asset id", false}, kClipName,
                                     {"time", "number", "seconds from the start (default 0)", false}, {"values", "object", "parameter values by name (default: each parameter's own default)", false}, {"figure", "string", "a model below the assets folder to play it on (default: the scene's character with this graph, or the clips' own model)", false},
                                     {"size", "number", "the picture's width and height in pixels (default 320)", false}, {"yaw", "number", "degrees the figure is seen from, 0 its front", false}, {"out", "string", "a PNG of the figure to write", false},
                                     {"live", "bool", "while playing: of the graph as the game plays it", false}};
constexpr CommandParam kPathOnly[] = {kGraph};

CommandResult cmd_new(Session& s, const CommandArgs& a) {
    std::string path, error;
    if (!graph_path(s, a, path, error)) return CommandResult::fail(error);
    if (platform::exists(file_of(s, path))) return CommandResult::fail(path + " exists");
    an::Graph g;
    g.name = a.str("name", std::string(platform::file_name(path)).substr(0, platform::file_name(path).size() - 15));
    an::Layer base;
    base.name = "Base Layer";
    an::Machine root;
    root.name = base.name;
    root.path = base.name;
    base.machines.push_back(std::move(root));
    g.layers.push_back(std::move(base));
    return write_doc(s, path, an::graph_to_json(g), "", std::nullopt, obj({{"name", Value(g.name)}}));
}

Value transition_json(const an::Layer& l, const an::Transition& t) {
    Value v = an::transition_to_json(t);
    if (holds(l.states, t.target)) v.set("to", Value(at(l.states, t.target).name));
    else if (t.target <= -2) v.set("to", Value(at(l.machines, -2 - t.target).name));
    return v;
}
Array transitions_json(const an::Layer& l, const std::vector<an::Transition>& ts) {
    Array out;
    for (const an::Transition& t : ts) out.emplace_back(transition_json(l, t));
    return out;
}

CommandResult cmd_get(Session& s, const CommandArgs& a) {
    std::string path, error;
    if (!graph_path(s, a, path, error)) return CommandResult::fail(error);
    an::Graph g;
    std::vector<std::string> issues;
    const auto running = live_graphs(s).find(path);
    if (a.flag("live") && running != live_graphs(s).end()) g = running->second.graph;
    else {
        Value v;
        if (!read_doc(s, path, v, error)) return CommandResult::fail(error);
        if (!an::graph_from_json(v, g, issues)) return CommandResult::fail(issues.empty() ? "graph unreadable" : issues.front());
    }
    Array params, layers, motions, iss;
    for (const an::Parameter& p : g.parameters) params.emplace_back(obj({{"name", Value(p.name)}, {"type", Value(name_of(kTypes, p.type))}, {"default", num(static_cast<double>(p.default_value))}}));
    for (const an::Motion& m : g.motions) motions.emplace_back(obj({{"name", Value(m.name)}, {"clip", Value(m.clip)}, {"tree", Value(m.is_tree())}, {"children", num(static_cast<double>(m.children.size()))}}));
    for (std::size_t li = 0; li < g.layers.size(); ++li) {
        const an::Layer& l = g.layers[li];
        const an::Layer& run = at(g.layers, machines_of(g, static_cast<int>(li)));
        Array states, machines, body;
        for (std::size_t si = 0; si < run.states.size(); ++si) {
            const an::State& st = run.states[si];
            const int motion = motion_at(g, static_cast<int>(li), static_cast<int>(si));
            Value row = obj({{"name", Value(st.name)}, {"path", Value(st.path)}, {"machine", Value(at(run.machines, st.machine).path)}, {"motion", holds(g.motions, motion) ? Value(at(g.motions, motion).name) : Value()},
                             {"speed", num(static_cast<double>(st.speed))}, {"tag", Value(st.tag)}, {"distance", Value(st.distance)}, {"transitions", Value(transitions_json(run, st.transitions))}});
            if (holds(g.motions, motion)) row.set("plays", motion_json(g, motion));
            for (const auto& [key, name] : {std::pair<const char*, const std::string*>{"speed_parameter", &st.speed_parameter}, {"time_parameter", &st.time_parameter}, {"cycle_offset_parameter", &st.cycle_offset_parameter}, {"mirror_parameter", &st.mirror_parameter}})
                if (!name->empty()) row.set(key, Value(*name));
            if (st.cycle_offset != 0) row.set("cycle_offset", num(static_cast<double>(st.cycle_offset)));
            if (st.mirror) row.set("mirror", Value(true));
            if (!st.write_defaults) row.set("write_defaults", Value(false));
            if (!st.root_motion) row.set("root_motion", Value(false));
            if (!st.parts.empty()) row.set("parts", an::parts_to_json(st.parts));
            states.push_back(std::move(row));
        }
        for (const an::Machine& m : run.machines) {
            Array exits;
            for (const auto& [c, ts] : m.machine_transitions) exits.emplace_back(obj({{"machine", Value(at(run.machines, c).name)}, {"transitions", Value(transitions_json(run, ts))}}));
            machines.emplace_back(obj({{"name", Value(m.name)}, {"path", Value(m.path)}, {"in", m.parent >= 0 ? Value(at(run.machines, m.parent).path) : Value()}, {"default", holds(run.states, m.default_state) ? Value(at(run.states, m.default_state).name) : Value()},
                                       {"any_state", Value(transitions_json(run, m.any_state))}, {"entry", Value(transitions_json(run, m.entry))}, {"exits", Value(std::move(exits))}}));
        }
        for (const std::string& part : l.body) body.emplace_back(part);
        const int def = run.machines.empty() ? -1 : run.machines[0].default_state;
        Value row = obj({{"name", Value(l.name)}, {"enabled", Value(l.enabled)}, {"weight", num(static_cast<double>(l.weight))}, {"blending", Value(l.blending == an::LayerBlending::Additive ? "additive" : "override")}, {"mask", Value(l.mask)}, {"body", Value(std::move(body))},
                         {"default", holds(run.states, def) ? Value(at(run.states, def).name) : Value()}, {"states", Value(std::move(states))}, {"any_state", Value(run.machines.empty() ? Array{} : transitions_json(run, run.machines[0].any_state))},
                         {"machines", Value(std::move(machines))}});
        if (l.synced_layer >= 0 && holds(g.layers, l.synced_layer)) row.set("synced_layer", Value(at(g.layers, l.synced_layer).name));
        layers.push_back(std::move(row));
    }
    for (const std::string& i : issues) iss.emplace_back(i);
    Value out = obj({{"path", Value(path)}, {"name", Value(g.name)}, {"parameters", Value(std::move(params))}, {"layers", Value(std::move(layers))}, {"motions", Value(std::move(motions))}, {"issues", Value(std::move(iss))}});
    if (running != live_graphs(s).end()) out.set("waits_for_keep", Value(true));
    return CommandResult::success(std::move(out));
}

CommandResult cmd_add_parameter(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        an::Parameter p;
        p.name = a.str("name");
        if (p.name.empty()) { error = "a parameter needs a name"; return false; }
        if (g.parameter(p.name) >= 0) { error = "parameter " + p.name + " exists"; return false; }
        if (!named(kTypes, a.str("type", "float"), "type", p.type, error)) return false;
        p.default_value = static_cast<float>(a.num("default", 0));
        g.parameters.push_back(std::move(p));
        return true;
    });
}
CommandResult cmd_set_parameter(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        const int i = g.parameter(a.str("name"));
        if (i < 0) { error = "no parameter " + a.str("name"); return false; }
        an::Parameter& p = at(g.parameters, i);
        if (a.get("type") != nullptr && !named(kTypes, a.str("type"), "type", p.type, error)) return false;
        put(a, "default", p.default_value);
        const std::string next = a.str("new_name", p.name), was = p.name;
        if (next == was) return true;
        if (next.empty()) { error = "a parameter needs a name"; return false; }
        if (g.parameter(next) >= 0) { error = "parameter " + next + " exists"; return false; }
        p.name = next;
        each_parameter_name(g, [&](std::string& name) { if (name == was) name = next; });
        return true;
    });
}
CommandResult cmd_remove_parameter(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        const int i = g.parameter(a.str("name"));
        if (i < 0) { error = "no parameter " + a.str("name"); return false; }
        g.parameters.erase(g.parameters.begin() + i);
        return true;
    });
}

bool read_layer(Session& s, const CommandArgs& a, an::Layer& l, std::string& error) {
    if (a.get("weight") != nullptr) l.weight = std::clamp(static_cast<float>(a.num("weight")), 0.0f, 1.0f);
    if (const std::string b = a.str("blending"); a.get("blending") != nullptr) {
        if (b != "additive" && b != "override") { error = "blending must be override or additive"; return false; }
        l.blending = b == "additive" ? an::LayerBlending::Additive : an::LayerBlending::Override;
    }
    put(a, "enabled", l.enabled);
    if (const Value* body = a.get("body"); body != nullptr) {
        if (body->type() != Type::Array) { error = "body is a list of parts"; return false; }
        std::vector<std::string> parts;
        // in the order of the table, so the same parts write the same bytes
        for (const std::string_view part : an::body_parts())
            if (std::ranges::any_of(body->as_array(), [&](const Value& v) { return v.type() == Type::String && v.as_string() == part; })) parts.emplace_back(part);
        for (const Value& v : body->as_array()) if (v.type() != Type::String || std::ranges::find(parts, v.as_string()) == parts.end()) {
            std::string all;
            for (const std::string_view part : an::body_parts()) all += (all.empty() ? "" : ", ") + std::string(part);
            error = "body takes " + all;
            return false;
        }
        l.body = parts.size() == an::body_parts().size() ? std::vector<std::string>{} : std::move(parts);
    }
    return a.get("mask") == nullptr || mask_id_of(s, a.str("mask"), l.mask, error);
}
CommandResult cmd_add_layer(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        an::Layer l;
        l.name = a.str("name");
        if (l.name.empty()) { error = "a layer needs a name"; return false; }
        if (std::ranges::find(g.layers, l.name, &an::Layer::name) != g.layers.end()) { error = "layer " + l.name + " exists"; return false; }
        if (!read_layer(s, a, l, error)) return false;
        an::Machine root;
        root.name = l.name;
        l.machines.push_back(std::move(root));
        g.layers.push_back(std::move(l));
        result.set("layer", num(static_cast<double>(g.layers.size() - 1)));
        return true;
    });
}
CommandResult cmd_set_layer(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        const int li = layer_of(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        if (li == 0 && ((a.get("enabled") != nullptr && !a.flag("enabled")) || (a.get("weight") != nullptr && a.num("weight") < 1))) { error = "the base layer always plays at full weight"; return false; }
        if (!read_layer(s, a, l, error)) return false;
        put(a, "sync_timing", l.sync_timing);
        if (a.get("synced_layer") != nullptr) {
            const int source = a.str("synced_layer").empty() ? -1 : layer_of(g, a, error, "synced_layer");
            if (!error.empty()) return false;
            if (source >= li || (source >= 0 && at(g.layers, source).synced_layer >= 0)) { error = "a layer follows one below it that runs its own machine"; return false; }
            l.synced_layer = source;
            l.synced_motions.assign(source >= 0 ? at(g.layers, source).states.size() : 0, -1);
        }
        if (const std::string name = a.str("name", l.name); name != l.name) {
            if (name.empty()) { error = "a layer needs a name"; return false; }
            if (std::ranges::find(g.layers, name, &an::Layer::name) != g.layers.end()) { error = "layer " + name + " exists"; return false; }
            if (l.machines[0].name == l.name) l.machines[0].name = name;
            l.name = name;
        }
        return true;
    });
}
// Layers that follow another by index follow it to its new place; -1 at the end: the layer goes.
void place_layer(an::Graph& g, DefaultFrom& default_from, int from, int to) {
    std::vector<int> order(g.layers.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<int>(i);
    order.erase(order.begin() + from);
    if (to >= 0) order.insert(order.begin() + to, from);
    std::vector<int> now(g.layers.size(), -1);
    std::vector<an::Layer> layers;
    DefaultFrom defaults;
    for (const int i : order) { at(now, i) = static_cast<int>(layers.size()); layers.push_back(std::move(at(g.layers, i))); defaults.push_back(std::move(at(default_from, i))); }
    for (an::Layer& l : layers) if (l.synced_layer >= 0 && holds(now, l.synced_layer)) l.synced_layer = at(now, l.synced_layer);
    g.layers = std::move(layers);
    default_from = std::move(defaults);
}
// the index a command names, a whole number below `count`
bool index_at(const CommandArgs& a, const char* key, std::size_t count, const char* what, int& i, std::string& error) {
    std::uint64_t n = 0;
    if (a.get(key) == nullptr) { error = std::string(key) + " names the " + what; return false; }
    if (!a.whole(key, 0, 0, 1u << 24, n, error)) return false;
    if (n >= count) { error = std::string(key) + ": no " + what + " " + std::to_string(n); return false; }
    i = static_cast<int>(n);
    return true;
}
CommandResult cmd_move_layer(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value& result) {
        const int li = layer_of(g, a, error);
        if (li < 0) return false;
        int to = 0;
        if (!index_at(a, "to", g.layers.size(), "layer", to, error)) return false;
        if (li == 0 || to == 0) { error = "the base layer stays first"; return false; }
        place_layer(g, default_from, li, to);
        for (std::size_t i = 0; i < g.layers.size(); ++i) if (g.layers[i].synced_layer >= static_cast<int>(i)) {
            error = "layer " + g.layers[i].name + " follows " + at(g.layers, g.layers[i].synced_layer).name + " and has to stay above it";
            return false;
        }
        result.set("layer", num(to));
        return true;
    });
}
CommandResult cmd_remove_layer(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value&) {
        const int li = layer_of(g, a, error);
        if (li < 0) return false;
        if (li == 0) { error = "the base layer stays"; return false; }
        for (const an::Layer& l : g.layers) if (l.synced_layer == li) { error = "layer " + l.name + " follows it; let that one go first"; return false; }
        place_layer(g, default_from, li, -1);
        return true;
    });
}

// The layer a call names, with machines of its own to edit.
int machine_layer(const an::Graph& g, const CommandArgs& a, std::string& error) {
    const int li = layer_of(g, a, error);
    if (li < 0) return -1;
    if (machines_of(g, li) != li) { error = "layer " + at(g.layers, li).name + " runs the machine of " + at(g.layers, machines_of(g, li)).name + "; edit that one"; return -1; }
    return li;
}
int machine_named(const an::Layer& l, const CommandArgs& a, const char* key, std::string& error) {
    const int m = machine_of(l, a.str(key));
    if (m < 0) error = "no sub-state machine " + a.str(key);
    return m;
}
// Puts machine `m` below `into`; the one it leaves starts elsewhere when it started in it.
bool put_machine(an::Layer& l, std::vector<int>& default_from, int m, int into, const std::string& name, std::string& error) {
    for (int up = into; up >= 0; up = at(l.machines, up).parent) if (up == m) { error = "a machine does not go into itself"; return false; }
    if (!free_name(l, into, name, error, -1, m)) return false;
    at(l.machines, m).name = name;
    const int from = at(l.machines, m).parent;
    if (from == into) return true;
    std::erase(at(l.machines, from).machines, m);
    if (holds(default_from, from) && at(default_from, from) == m) { at(default_from, from) = -1; at(l.machines, from).default_state = -1; }
    at(l.machines, into).machines.push_back(m);
    at(l.machines, m).parent = into;
    return true;
}
// The states and machines a call names move into machine `m`; a machine that started in one of them starts in `m` when it holds it.
bool take_into(const an::Graph& g, an::Layer& l, std::vector<int>& default_from, int m, const CommandArgs& a, std::string& error) {
    const auto each = [&](const char* key, const std::function<bool(const std::string&)>& take) {
        const Value* list = a.get(key);
        if (list == nullptr) return true;
        if (list->type() != Type::Array) { error = std::string(key) + " is a list of names"; return false; }
        return std::ranges::all_of(list->as_array(), [&](const Value& v) { return v.type() == Type::String && take(v.as_string()); });
    };
    const auto default_goes = [&](int from) {
        if (!holds(default_from, from)) return;
        at(default_from, from) = at(l.machines, m).parent == from ? m : -1;
        if (at(default_from, from) < 0) at(l.machines, from).default_state = -1;
    };
    return each("states", [&](const std::string& name) {
        const int si = g.state(l, name);
        if (si < 0) { error = "no state " + name; return false; }
        an::State& st = at(l.states, si);
        if (st.machine == m) return true;
        if (!free_name(l, m, st.name, error)) return false;
        an::Machine& from = at(l.machines, st.machine);
        std::erase(from.states, si);
        const bool first = from.default_state == si && (!holds(default_from, st.machine) || at(default_from, st.machine) < 0);
        at(l.machines, m).states.push_back(si);
        if (at(l.machines, m).default_state < 0 || first) at(l.machines, m).default_state = si;
        if (first) default_goes(st.machine);
        st.machine = m;
        return true;
    }) && each("machines", [&](const std::string& name) {
        const int moved = machine_of(l, name);
        if (moved <= 0) { error = "no sub-state machine " + name; return false; }
        const int from = at(l.machines, moved).parent;
        const bool first = holds(default_from, from) && at(default_from, from) == moved;
        if (!put_machine(l, default_from, moved, m, at(l.machines, moved).name, error)) return false;
        if (first && at(l.machines, m).parent == from) { if (at(l.machines, m).default_state < 0) at(l.machines, m).default_state = at(l.machines, moved).default_state; at(default_from, from) = m; }
        return true;
    });
}
CommandResult cmd_add_machine(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value& result) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        const int into = machine_named(l, a, "machine", error);
        const std::string name = a.str("name");
        if (into < 0 || !free_name(l, into, name, error)) return false;
        if (name.find('.') != std::string::npos) { error = "a sub-state machine's name has no dot, which parts the names of a path"; return false; }
        an::Machine m;
        m.name = name;
        m.parent = into;
        const int mi = static_cast<int>(l.machines.size());
        at(l.machines, into).machines.push_back(mi);
        result.set("machine", Value(at(l.machines, into).path + "." + name));
        l.machines.push_back(std::move(m));
        return take_into(g, l, at(default_from, li), mi, a, error);
    });
}
CommandResult cmd_set_machine(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value& result) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        const int m = machine_named(l, a, "machine", error);
        if (m < 0) return false;
        if (!take_into(g, l, at(default_from, li), m, a, error)) return false;
        if (m == 0) {
            if (a.get("name") == nullptr && a.get("into") == nullptr && !a.flag("default")) return true;
            error = "the layer's root is named by its layer and stays where it is";
            return false;
        }
        const std::string name = a.str("name", at(l.machines, m).name);
        if (name.find('.') != std::string::npos) { error = "a sub-state machine's name has no dot, which parts the names of a path"; return false; }
        int into = at(l.machines, m).parent;
        if (a.get("into") != nullptr) {
            into = machine_named(l, a, "into", error);
            if (into < 0) return false;
        }
        if (!put_machine(l, at(default_from, li), m, into, name, error)) return false;
        if (a.flag("default")) {
            if (at(l.machines, m).default_state < 0) { error = name + " has no state to start in"; return false; }
            at(at(default_from, li), into) = m;
        }
        result.set("machine", Value(at(l.machines, into).path + "." + name));
        return true;
    });
}
CommandResult cmd_remove_machine(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value&) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        const int m = machine_named(l, a, "machine", error);
        if (m < 0) return false;
        if (m == 0) { error = "the layer's root stays; remove its states or the layer"; return false; }
        const int parent = at(l.machines, m).parent;
        std::erase(at(l.machines, parent).machines, m);
        if (at(at(default_from, li), parent) == m) at(at(default_from, li), parent) = -1;
        return true;
    });
}

CommandResult cmd_add_state(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value& result) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        const int m = machine_named(l, a, "machine", error);
        an::State st;
        st.name = a.str("name");
        if (m < 0 || !free_name(l, m, st.name, error) || !motion_of(s, g, a, st.name, st.motion, error)) return false;
        st.machine = m;
        put(a, "speed", st.speed);
        st.tag = a.str("tag");
        st.distance = a.str("distance");
        error = an::distance_issue(g, static_cast<std::size_t>(li), st);
        if (!error.empty()) return false;
        const int si = static_cast<int>(l.states.size());
        at(l.machines, m).states.push_back(si);
        if (at(l.machines, m).default_state < 0 || a.flag("default")) { at(l.machines, m).default_state = si; if (holds(at(default_from, li), m)) at(at(default_from, li), m) = -1; }
        result.set("state", Value(st.name));
        l.states.push_back(std::move(st));
        return true;
    });
}
CommandResult cmd_remove_state(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        const int si = state_of(g, l, a, error);
        if (si < 0) return false;
        std::erase(at(l.machines, at(l.states, si).machine).states, si);
        return true;
    });
}
CommandResult cmd_set_state(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom& default_from, std::string& error, Value& result) {
        const int li = layer_of(g, a, error);
        if (li < 0) return false;
        const int source = machines_of(g, li);
        const int si = state_of(g, at(g.layers, source), a, error);
        if (si < 0) return false;
        if ((a.get("clip") != nullptr || a.get("clip_name") != nullptr)) {
            int motion = -1;
            if (!motion_of(s, g, a, at(at(g.layers, source).states, si).name, motion, error)) return false;
            motion_slot(g, li, si) = motion;
        }
        // a synced layer has its own motions, every other thing is its source's
        if (source != li) {
            for (const auto& [key, value] : a.params.as_object()) if (key != "path" && key != "layer" && key != "state" && key != "clip" && key != "clip_name" && key != "live") {
                error = key + " belongs to layer " + at(g.layers, source).name + ", whose machine this one runs";
                return false;
            }
            return true;
        }
        an::Layer& l = at(g.layers, li);
        an::State& st = at(l.states, si);
        put(a, "speed", st.speed);
        put(a, "cycle_offset", st.cycle_offset);
        put(a, "mirror", st.mirror);
        put(a, "write_defaults", st.write_defaults);
        put(a, "root_motion", st.root_motion);
        if (a.get("tag") != nullptr) st.tag = a.str("tag");
        if (!put_parameter(g, a, "speed_parameter", st.speed_parameter, error) || !put_parameter(g, a, "time_parameter", st.time_parameter, error)
            || !put_parameter(g, a, "cycle_offset_parameter", st.cycle_offset_parameter, error) || !put_parameter(g, a, "mirror_parameter", st.mirror_parameter, error)) return false;
        if (a.get("distance") != nullptr) st.distance = a.str("distance");
        error = an::distance_issue(g, static_cast<std::size_t>(li), st);
        if (!error.empty()) return false;
        const int into = a.get("machine") != nullptr ? machine_named(l, a, "machine", error) : st.machine;
        const std::string name = a.str("name", st.name);
        if (into < 0 || ((name != st.name || into != st.machine) && !free_name(l, into, name, error, si))) return false;
        st.name = name;
        if (into != st.machine) {
            an::Machine& from = at(l.machines, st.machine);
            std::erase(from.states, si);
            if (from.default_state == si) from.default_state = -1;
            at(l.machines, into).states.push_back(si);
            if (at(l.machines, into).default_state < 0) at(l.machines, into).default_state = si;
            st.machine = into;
        }
        if (a.flag("default")) { at(l.machines, into).default_state = si; at(at(default_from, li), into) = -1; }
        result.set("state", Value(name));
        return true;
    });
}

// --- the parts of a state ---

// Asset references by path as well as by id: a clip's take is clip_name=.
bool part_ids(Session& s, const schema::Type& t, const CommandArgs& a, Value& v, std::string& error) {
    if (v.type() != Type::Object) return true;
    for (auto& [key, value] : v.as_object()) {
        const auto f = std::ranges::find(t.fields, key, &schema::Field::name);
        if (f == t.fields.end()) continue;
        const bool buffer = f->kind == schema::Kind::Buffer;
        const schema::Kind kind = buffer ? f->element : f->kind;
        const schema::Type* inner = kind == schema::Kind::Struct ? schema::find_type(f->type) : nullptr;
        const auto each = [&](Value& one) {
            if (inner != nullptr) return part_ids(s, *inner, a, one, error);
            if (kind != schema::Kind::AssetRef || one.type() != Type::String || one.as_string().empty() || is_asset_id(one.as_string())) return true;
            std::string id;
            if (f->type == core::fnv1a64(an::ClipAssetTag::name)) { if (!clip_id_of(s, one.as_string(), a.str("clip_name"), id, error)) return false; }
            else {
                const auto r = record_at(s, key, one.as_string(), error);
                if (r == nullptr) return false;
                id = r->id.str();
            }
            one = Value(id);
            return true;
        };
        if (buffer && value.type() == Type::Array) { for (Value& e : value.as_array()) if (!each(e)) return false; }
        else if (!each(value)) return false;
    }
    return true;
}
bool read_part(Session& s, const CommandArgs& a, Value v, an::MovePart& out, std::string& error) {
    const Value* kind = v.find("kind");
    const an::MovePartKind* k = kind != nullptr && kind->type() == Type::String ? an::find_move_part(kind->as_string()) : nullptr;
    const schema::Type* fields = k != nullptr ? schema::find_type(k->fields) : nullptr;
    if (fields != nullptr && !part_ids(s, *fields, a, v, error)) return false;
    std::vector<std::string> hints;
    if (!an::part_from_json(v, out, error, &hints)) { error = "part: " + error; return false; }
    if (!hints.empty()) { error = "part: " + hints.front(); return false; }
    if (!an::fits_state(out, error)) { error = "part: " + error; return false; }
    return true;
}
// The parts of the state a call names; null with the error.
std::vector<an::MovePart>* parts_of(an::Graph& g, const CommandArgs& a, std::string& error) {
    const int li = layer_of(g, a, error);
    if (li < 0) return nullptr;
    if (const int source = machines_of(g, li); source != li) { error = "parts belong to layer " + at(g.layers, source).name + ", whose machine this one runs"; return nullptr; }
    const int si = state_of(g, at(g.layers, li), a, error);
    return si < 0 ? nullptr : &at(at(g.layers, li).states, si).parts;
}
bool part_at(const std::vector<an::MovePart>& parts, const CommandArgs& a, const char* key, std::size_t& i, std::string& error) {
    std::uint64_t n = 0;
    if (!a.whole(key, 0, 0, an::kMostParts, n, error)) return false;
    if (a.get(key) == nullptr || n >= parts.size()) { error = std::string(key) + ": the state has " + std::to_string(parts.size()) + " parts, counted from 0"; return false; }
    i = static_cast<std::size_t>(n);
    return true;
}
Value told_parts(const std::vector<an::MovePart>& parts) { return an::parts_to_json(parts); }

CommandResult cmd_add_part(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        std::vector<an::MovePart>* parts = parts_of(g, a, error);
        if (parts == nullptr) return false;
        if (parts->size() >= an::kMostParts) { error = "a state holds at most " + std::to_string(an::kMostParts) + " parts"; return false; }
        an::MovePart part;
        std::size_t place = parts->size();
        if (a.get("part") == nullptr) { error = "part: missing"; return false; }
        if (!read_part(s, a, *a.get("part"), part, error) || (a.get("at") != nullptr && !part_at(*parts, a, "at", place, error))) return false;
        parts->insert(parts->begin() + static_cast<std::ptrdiff_t>(place), std::move(part));
        result.set("index", num(static_cast<double>(place)));
        result.set("parts", told_parts(*parts));
        return true;
    });
}
CommandResult cmd_set_part(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        std::vector<an::MovePart>* parts = parts_of(g, a, error);
        std::size_t i = 0;
        if (parts == nullptr || !part_at(*parts, a, "index", i, error)) return false;
        const Value* given = a.get("part");
        if (given == nullptr || given->type() != Type::Object) { error = "part: the fields to change; null takes one back to its default"; return false; }
        Value merged(Object{});
        const Value old = an::part_to_json((*parts)[i]);
        const Value *kind = given->find("kind"), *had = old.find("kind");
        // a part of another kind has none of the old one's fields
        if (kind == nullptr || (had != nullptr && core::json::write(*kind) == core::json::write(*had)))
            for (const auto& [key, v] : old.as_object()) if (given->find(key) == nullptr) merged.set(key, v);
        for (const auto& [key, v] : given->as_object()) if (v.type() != Type::Null) merged.set(key, v);
        an::MovePart part;
        if (!read_part(s, a, std::move(merged), part, error)) return false;
        (*parts)[i] = std::move(part);
        result.set("parts", told_parts(*parts));
        return true;
    });
}
CommandResult cmd_move_part(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        std::vector<an::MovePart>* parts = parts_of(g, a, error);
        std::size_t from = 0, to = 0;
        if (parts == nullptr || !part_at(*parts, a, "index", from, error)) return false;
        // onto another state: the part goes to the end there
        if (a.get("to_state") != nullptr) {
            const an::Layer& l = at(g.layers, layer_of(g, a, error));
            const int si = state_of(g, l, a, error, "to_state");
            if (si < 0) return false;
            std::vector<an::MovePart>& there = at(at(g.layers, layer_of(g, a, error)).states, si).parts;
            if (&there != parts && there.size() >= an::kMostParts) { error = "a state holds at most " + std::to_string(an::kMostParts) + " parts"; return false; }
            an::MovePart part = std::move((*parts)[from]);
            parts->erase(parts->begin() + static_cast<std::ptrdiff_t>(from));
            there.push_back(std::move(part));
            result.set("index", num(static_cast<double>(there.size() - 1)));
            result.set("parts", told_parts(there));
            return true;
        }
        if (!part_at(*parts, a, "to", to, error)) return false;
        const auto first = parts->begin();
        const auto f = static_cast<std::ptrdiff_t>(from), t = static_cast<std::ptrdiff_t>(to);
        if (f < t) std::rotate(first + f, first + f + 1, first + t + 1);
        else std::rotate(first + t, first + f, first + f + 1);
        result.set("parts", told_parts(*parts));
        return true;
    });
}
CommandResult cmd_remove_part(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        std::vector<an::MovePart>* parts = parts_of(g, a, error);
        std::size_t i = 0;
        if (parts == nullptr || !part_at(*parts, a, "index", i, error)) return false;
        parts->erase(parts->begin() + static_cast<std::ptrdiff_t>(i));
        result.set("parts", told_parts(*parts));
        return true;
    });
}

// The list a transition stands in, by from= and machine=; null with the error. `create`: a sub-state machine's exits come into being.
std::vector<an::Transition>* transition_list(an::Graph& g, an::Layer& l, const CommandArgs& a, bool create, std::string& error) {
    const std::string from = a.str("from");
    if (const int si = g.state(l, from); si >= 0) return &at(l.states, si).transitions;
    if (from == "any" || from == "entry") {
        const int m = machine_named(l, a, "machine", error);
        return m < 0 ? nullptr : from == "any" ? &at(l.machines, m).any_state : &at(l.machines, m).entry;
    }
    const int m = from.empty() ? -1 : machine_of(l, from);
    if (m <= 0) { error = "no state " + from; return nullptr; }
    auto& exits = at(l.machines, at(l.machines, m).parent).machine_transitions;
    for (auto& [c, ts] : exits) if (c == m) return &ts;
    if (!create) { error = from + " has no transition from its exit"; return nullptr; }
    return &exits.emplace_back(m, std::vector<an::Transition>{}).second;
}
bool read_transition(const an::Graph& g, const an::Layer& l, const CommandArgs& a, an::Transition& t, std::string& error) {
    if (a.get("to") != nullptr) {
        const std::string to = a.str("to");
        t.target = target_of(g, l, to);
        if (t.target == -1) if (const int m = machine_of(l, to); m > 0) t.target = -2 - m;
        t.exit = t.target == -1 && to == "exit";
        if (t.target == -1 && !t.exit) { error = "no state " + to; return false; }
        t.destination = t.exit ? std::string() : to;
        // the shortest text that names it, whatever the call used
        if (t.target >= 0) t.destination = at(l.states, t.target).path.substr(l.name.size() + 1);
        else if (!t.exit) t.destination = at(l.machines, -2 - t.target).name;
    }
    put(a, "duration", t.duration);
    put(a, "fixed_duration", t.fixed_duration);
    put(a, "has_exit_time", t.has_exit_time);
    put(a, "exit_time", t.exit_time);
    put(a, "offset", t.offset);
    put(a, "ordered_interruption", t.ordered_interruption);
    put(a, "can_transition_to_self", t.can_transition_to_self);
    put(a, "mute", t.mute);
    put(a, "solo", t.solo);
    if (a.get("interruption") != nullptr && !named(kInterruptions, a.str("interruption"), "interruption", t.interruption, error)) return false;
    if (const Value* cs = a.get("conditions"); cs != nullptr && cs->type() == Type::Array) {
        t.conditions.clear();
        for (const Value& c : cs->as_array()) {
            an::Condition cond;
            const Value* p = c.find("parameter");
            const Value* m = c.find("mode");
            const Value* th = c.find("threshold");
            cond.parameter = p != nullptr && p->type() == Type::String ? p->as_string() : std::string();
            cond.param = g.parameter(cond.parameter);
            if (cond.param < 0) { error = "no parameter " + cond.parameter; return false; }
            if (m != nullptr && !named(kModes, m->type() == Type::String ? m->as_string() : std::string(), "mode", cond.mode, error)) return false;
            cond.threshold = th != nullptr ? static_cast<float>(th->as_double()) : 0.0f;
            t.conditions.push_back(std::move(cond));
        }
    }
    const std::string from = a.str("from");
    const bool from_state = g.state(l, from) >= 0;
    if (t.conditions.empty() && !t.has_exit_time && (from_state || from == "any")) { error = "a transition needs a condition or an exit time"; return false; }
    if (t.conditions.empty() && !from_state && from == "entry") { error = "a transition from the entry needs a condition; without one the default state is entered"; return false; }
    return true;
}
CommandResult cmd_add_transition(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        an::Transition t;
        if (a.str("to").empty()) { error = "to names the destination"; return false; }
        if (!read_transition(g, l, a, t, error)) return false;
        std::vector<an::Transition>* list = transition_list(g, l, a, true, error);
        if (list == nullptr) return false;
        list->push_back(std::move(t));
        result.set("index", num(static_cast<double>(list->size() - 1)));
        return true;
    });
}
CommandResult cmd_set_transition(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        an::Layer& l = at(g.layers, li);
        std::vector<an::Transition>* list = transition_list(g, l, a, false, error);
        if (list == nullptr) return false;
        int i = 0;
        if (!index_at(a, "index", list->size(), "transition", i, error)) return false;
        an::Transition t = at(*list, i);
        if (!read_transition(g, l, a, t, error)) return false;
        int to = i;
        if (a.get("to_index") != nullptr && !index_at(a, "to_index", list->size(), "transition", to, error)) return false;
        list->erase(list->begin() + i);
        list->insert(list->begin() + to, std::move(t));
        result.set("index", num(to));
        return true;
    });
}
CommandResult cmd_remove_transition(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        const int li = machine_layer(g, a, error);
        if (li < 0) return false;
        std::vector<an::Transition>* list = transition_list(g, at(g.layers, li), a, false, error);
        if (list == nullptr) return false;
        int i = 0;
        if (!index_at(a, "index", list->size(), "transition", i, error)) return false;
        list->erase(list->begin() + i);
        return true;
    });
}

// The state of a blend command, in a layer that may be synced.
bool blend_state(const an::Graph& g, const CommandArgs& a, int& li, int& si, std::string& error) {
    li = layer_of(g, a, error);
    if (li < 0) return false;
    si = state_of(g, at(g.layers, machines_of(g, li)), a, error);
    return si >= 0;
}
std::string blend_parameter(an::Graph& g) {
    for (const an::Parameter& p : g.parameters) if (p.type == an::ParameterType::Float) return p.name;
    std::string name = "Blend";
    for (int n = 2; g.parameter(name) >= 0; ++n) name = "Blend " + std::to_string(n);
    g.parameters.push_back(an::Parameter{name, an::ParameterType::Float, 0});
    return name;
}
CommandResult cmd_set_blend(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        int li = 0, si = 0;
        if (!blend_state(g, a, li, si, error)) return false;
        const std::string node = a.str("node");
        const int was = motion_at(g, li, si);
        const bool fresh = !holds(g.motions, was) || !at(g.motions, was).is_tree();
        if (fresh) {
            if (!node.empty()) { error = "the state plays no blend tree"; return false; }
            an::Motion tree;
            tree.tree = true;
            tree.name = at(at(g.layers, machines_of(g, li)).states, si).name;
            // the clip the state played is the tree's first
            if (holds(g.motions, was)) { an::BlendChild first; first.motion = static_cast<std::uint32_t>(was); tree.children.push_back(first); }
            g.motions.push_back(std::move(tree));
            motion_slot(g, li, si) = static_cast<int>(g.motions.size() - 1);
        }
        const int m = tree_at(g, li, si, node, error);
        if (m < 0) return false;
        an::BlendType type = at(g.motions, m).blend;
        if (a.get("type") != nullptr && !named(kBlends, a.str("type"), "type", type, error)) return false;
        std::string x = at(g.motions, m).parameter, y = at(g.motions, m).parameter_y;
        if (!put_parameter(g, a, "parameter", x, error) || !put_parameter(g, a, "parameter_y", y, error)) return false;
        const bool two = type != an::BlendType::Simple1D && type != an::BlendType::Direct;
        if (x.empty() && type != an::BlendType::Direct) x = blend_parameter(g);
        if (y.empty() && two) y = x;
        an::Motion& tree = at(g.motions, m);
        const bool was_two = tree.blend != an::BlendType::Simple1D && tree.blend != an::BlendType::Direct;
        // the places go along: a threshold is the first of two coordinates
        for (an::BlendChild& c : tree.children) {
            if (two && !was_two) { c.position[0] = c.threshold; c.position[1] = 0; }
            if (!two && was_two) c.threshold = c.position[0];
        }
        tree.blend = type;
        tree.parameter = x;
        tree.parameter_y = two ? y : std::string();
        put(a, "normalized", tree.normalized_blend);
        result.set("parameter", Value(x));
        return true;
    });
}
CommandResult cmd_add_blend_clip(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value& result) {
        int li = 0, si = 0;
        if (!blend_state(g, a, li, si, error)) return false;
        const int m = tree_at(g, li, si, a.str("node"), error);
        if (m < 0) return false;
        an::BlendChild c;
        const std::vector<an::BlendChild>& there = at(g.motions, m).children;
        // by default one further on than the last, or a parameter of its own
        for (const an::BlendChild& o : there) c.threshold = std::max(c.threshold, o.threshold + 1);
        if (!read_child(g, a, c, error)) return false;
        int motion = -1;
        if (a.flag("tree")) {
            an::Motion tree;
            tree.tree = true;
            tree.name = "Blend Tree";
            tree.parameter = at(g.motions, m).parameter.empty() ? blend_parameter(g) : at(g.motions, m).parameter;
            g.motions.push_back(std::move(tree));
            motion = static_cast<int>(g.motions.size() - 1);
        } else if (!motion_of(s, g, a, clip_title(a), motion, error)) return false;
        if (motion < 0) { error = "clip names what is added, or tree=true"; return false; }
        c.motion = static_cast<std::uint32_t>(motion);
        at(g.motions, m).children.push_back(std::move(c));
        result.set("index", num(static_cast<double>(at(g.motions, m).children.size() - 1)));
        return true;
    });
}
CommandResult cmd_set_blend_clip(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        int li = 0, si = 0;
        if (!blend_state(g, a, li, si, error)) return false;
        const int m = tree_at(g, li, si, a.str("node"), error);
        if (m < 0) return false;
        int i = 0;
        if (!index_at(a, "index", at(g.motions, m).children.size(), "clip of the blend tree", i, error)) return false;
        an::BlendChild c = at(at(g.motions, m).children, i);
        if (!read_child(g, a, c, error)) return false;
        if (a.get("clip") != nullptr) {
            int motion = -1;
            if (!motion_of(s, g, a, clip_title(a), motion, error)) return false;
            if (motion < 0) { error = "clip names a clip; anim.graph.remove_blend_clip takes one away"; return false; }
            c.motion = static_cast<std::uint32_t>(motion);
        }
        at(at(g.motions, m).children, i) = std::move(c);
        return true;
    });
}
CommandResult cmd_remove_blend_clip(Session& s, const CommandArgs& a) {
    return edit_graph(s, a, [&](an::Graph& g, DefaultFrom&, std::string& error, Value&) {
        int li = 0, si = 0;
        if (!blend_state(g, a, li, si, error)) return false;
        const int m = tree_at(g, li, si, a.str("node"), error);
        if (m < 0) return false;
        an::Motion& tree = at(g.motions, m);
        int i = 0;
        if (!index_at(a, "index", tree.children.size(), "clip of the blend tree", i, error)) return false;
        tree.children.erase(tree.children.begin() + i);
        tree.tree = true;
        return true;
    });
}
CommandResult cmd_blend(Session& s, const CommandArgs& a) {
    std::string path, error;
    an::Graph g;
    if (!graph_path(s, a, path, error) || !load_graph(s, path, a.flag("live"), g, error)) return CommandResult::fail(error);
    int li = 0, si = 0;
    if (!blend_state(g, a, li, si, error)) return CommandResult::fail(error);
    const int m = tree_at(g, li, si, a.str("node"), error);
    if (m < 0) return CommandResult::fail(error);
    std::vector<float> values, shares;
    for (const an::Parameter& p : g.parameters) values.push_back(p.default_value);
    if (const Value* given = a.get("values"); given != nullptr && given->type() == Type::Object) for (const auto& [name, v] : given->as_object()) {
        const int p = g.parameter(name);
        if (p < 0 || !v.is_number()) return CommandResult::fail(p < 0 ? "no parameter " + name : name + " takes a number");
        at(values, p) = static_cast<float>(v.as_double());
    }
    const an::Motion& tree = at(g.motions, m);
    an::blend_weights(tree, values, shares);
    Array rows;
    for (std::size_t i = 0; i < tree.children.size(); ++i) {
        Value row = child_json(g, tree, tree.children[i]);
        const int child = static_cast<int>(tree.children[i].motion);
        if (holds(g.motions, child)) row.set("name", Value(at(g.motions, child).name));
        row.set("share", num(static_cast<double>(shares[i])));
        rows.push_back(std::move(row));
    }
    return CommandResult::success(obj({{"blend", Value(name_of(kBlends, tree.blend))}, {"parameter", Value(tree.parameter)}, {"parameter_y", Value(tree.parameter_y)}, {"clips", Value(std::move(rows))}}));
}

// What the panel's small figure plays, for a call: a state, a transition or one take, at a time.
CommandResult cmd_preview(Session& s, const CommandArgs& a) {
    std::string path, error;
    an::Graph g;
    if (!graph_path(s, a, path, error) || !load_graph(s, path, a.flag("live"), g, error)) return CommandResult::fail(error);
    const int li = layer_of(g, a, error);
    if (li < 0) return CommandResult::fail(error);
    const an::Layer& l = at(g.layers, machines_of(g, li));
    MotionSubject what;
    if (a.get("clip") != nullptr) {
        if (!clip_id_of(s, a.str("clip"), a.str("clip_name"), what.clip, error)) return CommandResult::fail(error);
        what.key = "clip|" + what.clip;
    } else if (a.get("from") != nullptr) {
        std::string from = a.str("from"), machine;
        if (from == "any" || from == "entry") {
            const int m = a.get("machine") != nullptr ? machine_named(l, a, "machine", error) : 0;
            if (!holds(l.machines, m)) return CommandResult::fail(error);
            machine = at(l.machines, m).path;
        } else if (const int si = g.state(l, from); si >= 0) from = at(l.states, si).path;
        else {
            const int m = machine_named(l, a, "from", error);
            if (!holds(l.machines, m)) return CommandResult::fail("no state or sub-state machine " + from);
            from = at(l.machines, m).path;
        }
        std::uint64_t index = 0;
        if (!a.whole("index", 0, 0, 1000, index, error)) return CommandResult::fail(error);
        if (!subject_of_transition(g, li, from, machine, static_cast<int>(index), what)) return CommandResult::fail("no transition " + std::to_string(index) + " from " + a.str("from"));
    } else {
        what.layer = li;
        what.state = a.get("state") != nullptr ? state_of(g, l, a, error) : l.machines.empty() ? -1 : l.machines.front().default_state;
        if (!holds(l.states, what.state)) return CommandResult::fail(error.empty() ? "the layer has no state yet" : error);
        what.key = "state|" + at(l.states, what.state).path;
    }
    std::map<std::string, double> values;
    if (const Value* given = a.get("values"); given != nullptr && given->type() == Type::Object) for (const auto& [name, v] : given->as_object()) {
        if (g.parameter(name) < 0 || !v.is_number()) return CommandResult::fail(g.parameter(name) < 0 ? "no parameter " + name : name + " takes a number");
        values[name] = v.as_double();
    }
    MotionPreview figure;
    figure.wait_for_all(true);
    figure.playing = false;
    figure.set_size(static_cast<std::uint32_t>(std::clamp(a.num("size", 320), 64.0, 768.0)));
    if (a.get("yaw") != nullptr) figure.yaw = static_cast<float>(a.num("yaw") * 3.14159265358979 / 180);
    figure.show(s, g, path, what, values, a.str("figure"));
    if (!figure.ready()) return CommandResult::fail(figure.line());
    figure.seek(a.num("time", 0));
    figure.advance(s, 0);
    Value out = figure.report();
    if (const std::string given = a.str("out"); !given.empty()) {
        std::string to, written;
        if (!caller_path(s, "out", given, Reach::Write, to, error)) return CommandResult::fail(error);
        assets::Image img;
        img.pixels = figure.pixels(img.width);
        img.height = img.width;
        if (img.width == 0) return CommandResult::fail("the figure could not be drawn");
        if (!write_guarded_output(s, "Write Animation Preview", to, assets::encode_png(img), written, error, true)) return CommandResult::fail("cannot write " + to + ": " + error);
        out.set("out", Value(written));
    }
    return CommandResult::success(std::move(out));
}

CommandResult cmd_keep(Session& s, const CommandArgs& a) {
    std::string path, error;
    if (!graph_path(s, a, path, error)) return CommandResult::fail(error);
    const auto it = live_graphs(s).find(path);
    if (it == live_graphs(s).end()) return CommandResult::fail("nothing of " + path + " waits: no edit with live=true since the play began");
    CommandResult r = write_doc(s, path, an::graph_to_json(it->second.graph), it->second.before, it->second.read_as, Value(Object{}));
    if (r.ok) live_graphs(s).erase(it);  // the running game goes on with it, and the file is the same now
    return r;
}
CommandResult cmd_discard(Session& s, const CommandArgs& a) {
    std::string path, error;
    if (!graph_path(s, a, path, error)) return CommandResult::fail(error);
    const auto it = live_graphs(s).find(path);
    if (it == live_graphs(s).end()) return CommandResult::fail("nothing of " + path + " waits: no edit with live=true since the play began");
    an::Graph file;
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(it->second.before, v, pe) || !parse_graph(v, file, error)) return CommandResult::fail(error.empty() ? pe.message : error);
    if (s.world() != nullptr) an::change_graph(*s.world(), it->second.id, file);
    live_graphs(s).erase(it);
    s.touch("animation");
    return CommandResult::success(obj({{"path", Value(path)}}));
}
}  // namespace

bool load_graph(Session& s, const std::string& path, bool live, an::Graph& out, std::string& error) {
    if (const auto it = live_graphs(s).find(path); live && it != live_graphs(s).end()) { out = it->second.graph; return true; }
    Value v;
    return read_doc(s, path, v, error) && parse_graph(v, out, error);
}
bool graph_waits_for_keep(Session& s, const std::string& path) { return live_graphs(s).contains(path); }
std::string graph_path_of(Session& s, std::uint64_t id) {
    if (s.assets() == nullptr) return {};
    const auto hold = s.asset_lock();
    const auto record = s.assets()->find(assets::AssetId{id});
    return record != nullptr ? record->path : std::string();
}
CommandResult step_live_graph(Session& s, const std::string& path, bool undo) {
    const auto it = live_graphs(s).find(path);
    std::vector<an::Graph>* from = it == live_graphs(s).end() ? nullptr : undo ? &it->second.undo : &it->second.redo;
    if (from == nullptr || from->empty()) return CommandResult::fail(undo ? "nothing to undo" : "nothing to redo");
    (undo ? it->second.redo : it->second.undo).push_back(it->second.graph);
    an::Graph next = std::move(from->back());
    from->pop_back();
    it->second.last.clear();
    show_live(s, path, it->second, std::move(next));
    return CommandResult::success(obj({{"path", Value(path)}, {"live", Value(true)}}));
}
void drop_live_graphs(Session& s) {
    for (const auto& [path, live] : live_graphs(s)) an::forget_graph(live.id);
    live_graphs(s).clear();
}
void link_animation_graph_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("anim.graph.new", "New Animator Graph", "Animation", "", "creates an animator graph with a base layer", kNew, &cmd_new, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.get", "Animator Graph", "Animation", "", "a graph's parameters, layers with their states, sub-state machines, blend trees and transitions, motions and the issues its names leave", kGet, &cmd_get, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.graph.keep", "Keep Animator Graph Changes", "Animation", "", "while playing: writes the edits made with live=true into the graph's file as one undo step", kPathOnly, &cmd_keep, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.discard", "Discard Animator Graph Changes", "Animation", "", "while playing: the running game goes back to the graph of the file; the end of the play does the same", kPathOnly, &cmd_discard, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_parameter", "Add Animator Parameter", "Animation", "", "adds a float, int, bool or trigger parameter", kAddParameter, &cmd_add_parameter, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_parameter", "Set Animator Parameter Default", "Animation", "", "changes a parameter's name, type or default; a new name goes into every condition, state and blend tree", kSetParameter, &cmd_set_parameter, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_parameter", "Remove Animator Parameter", "Animation", "", "removes a parameter (conditions on it stay inert until it returns)", kRemoveParameter, &cmd_remove_parameter, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_layer", "Add Animator Layer", "Animation", "", "adds an override or additive layer, for the whole body, some parts of it or by a mask", kAddLayer, &cmd_add_layer, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_layer", "Set Animator Layer", "Animation", "", "switches a layer on or off, sets its weight, blending, body parts, mask or name, or the layer it follows", kSetLayer, &cmd_set_layer, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.move_layer", "Move Animator Layer", "Animation", "", "puts a layer at another place; a layer is laid over the ones before it", kMoveLayer, &cmd_move_layer, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_layer", "Remove Animator Layer", "Animation", "", "removes a layer with its states", kRemoveLayer, &cmd_remove_layer, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_machine", "Add Sub-State Machine", "Animation", "", "adds a sub-state machine to a layer or into another one", kAddMachine, &cmd_add_machine, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_machine", "Set Sub-State Machine", "Animation", "", "renames a sub-state machine, moves it into another or makes the machine around it start in it", kSetMachine, &cmd_set_machine, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_machine", "Remove Sub-State Machine", "Animation", "", "removes a sub-state machine with its states and the transitions into them", kRemoveMachine, &cmd_remove_machine, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_state", "Add Animator State", "Animation", "", "adds a state to a layer or into a sub-state machine, with a clip as its motion", kAddState, &cmd_add_state, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_state", "Set Animator State", "Animation", "", "sets a state's name, clip, speed, mirroring, time, tag, distance marker or root motion, moves it into a sub-state machine or makes it the default", kSetState, &cmd_set_state, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_state", "Remove Animator State", "Animation", "", "removes a state and the transitions into it", kRemoveState, &cmd_remove_state, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_part", "Add Animator State Part", "Animation", "", "adds a part to a state: a layer, takes, a pace, a signal or a kind of the game's own; it works with the state's weight", kAddPart, &cmd_add_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_part", "Set Animator State Part", "Animation", "", "changes fields of a state's part, or switches it on or off", kSetPart, &cmd_set_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.move_part", "Move Animator State Part", "Animation", "", "moves a part to another place in its state, or onto another state of the layer", kMovePart, &cmd_move_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_part", "Remove Animator State Part", "Animation", "", "removes a part of a state", kRemovePart, &cmd_remove_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_transition", "Add Animator Transition", "Animation", "", "adds a transition from a state, any state, the entry or a sub-state machine's exit, on conditions or an exit time", kAddTransition, &cmd_add_transition, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_transition", "Set Animator Transition", "Animation", "", "changes a transition's destination, conditions, timing, interruption or place in its source's list", kSetTransition, &cmd_set_transition, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_transition", "Remove Animator Transition", "Animation", "", "removes a transition by its index in the source's list", kRemoveTransition, &cmd_remove_transition, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_blend", "Set Blend Tree", "Animation", "", "makes a state play a blend tree, or sets the tree's type and parameters", kSetBlend, &cmd_set_blend, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.add_blend_clip", "Add Blend Tree Clip", "Animation", "", "adds a clip or a blend tree to a blend tree, at a value or a place", kAddBlendClip, &cmd_add_blend_clip, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.set_blend_clip", "Set Blend Tree Clip", "Animation", "", "changes a clip of a blend tree: its value or place, speed, mirroring or the clip", kSetBlendClip, &cmd_set_blend_clip, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.remove_blend_clip", "Remove Blend Tree Clip", "Animation", "", "takes a clip out of a blend tree", kRemoveBlendClip, &cmd_remove_blend_clip, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.graph.blend", "Blend Tree Shares", "Animation", "", "the share of each clip of a blend tree at given parameter values", kBlend, &cmd_blend, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.graph.preview", "Preview Animation", "Animation", "", "plays a state, a transition or a clip on a small figure up to a time: its length, the states with their weights and parts, how far the figure travelled, optionally its picture", kPreview, &cmd_preview, true, false, false, None);
