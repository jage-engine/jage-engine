// The small figure of the Animation Graph panel (manual 32, "Editor").
#include "animation_preview.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

#include "animation_docs.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/move_parts.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/window.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/transform.hpp"
#include "thumb_render.hpp"

namespace jage::editor {
namespace an = animation;
using anim_docs::is_asset_id;
using anim_docs::num;
using anim_docs::obj;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

namespace {
constexpr double kStep = 1.0 / 60;
constexpr int kMostTicks = 20000;
constexpr double kPause = 0.35;                       // what plays once stands this long at its end
constexpr std::string_view kGo = "(preview)";         // the trigger that takes the shown transition
template <typename T> bool holds(const std::vector<T>& v, int i) { return i >= 0 && static_cast<std::size_t>(i) < v.size(); }
template <typename T> const T& at(const std::vector<T>& v, int i) { return v[static_cast<std::size_t>(i)]; }
template <typename T> T& at(std::vector<T>& v, int i) { return v[static_cast<std::size_t>(i)]; }

float flat(schema::Vec3 v) { return std::sqrt(v.x * v.x + v.z * v.z); }

int machines_of(const an::Graph& g, int layer) {
    const int source = at(g.layers, layer).synced_layer;
    return source != layer && holds(g.layers, source) ? source : layer;
}
// Every asset a value names.
void ids_in(const Value& v, std::set<std::uint64_t>& out) {
    if (v.type() == Type::String && is_asset_id(v.as_string())) out.insert(assets::AssetId::parse(v.as_string()).value);
    if (v.type() == Type::Array) for (const Value& e : v.as_array()) ids_in(e, out);
    if (v.type() == Type::Object) for (const auto& [k, e] : v.as_object()) ids_in(e, out);
}
void motions_in(const an::Graph& g, int motion, std::vector<std::string>& clips, int depth = 0) {
    if (!holds(g.motions, motion) || depth > 8) return;
    const an::Motion& m = at(g.motions, motion);
    if (!m.clip.empty()) clips.push_back(m.clip);
    for (const an::BlendChild& c : m.children) motions_in(g, static_cast<int>(c.motion), clips, depth + 1);
}
int default_state(const an::Layer& l, int machine, int depth = 0) {
    if (!holds(l.machines, machine) || depth > 16) return -1;
    if (const int state = at(l.machines, machine).default_state; holds(l.states, state)) return state;
    for (const int child : at(l.machines, machine).machines) if (const int state = default_state(l, child, depth + 1); state >= 0) return state;
    return at(l.machines, machine).states.empty() ? -1 : at(l.machines, machine).states.front();
}
}  // namespace

bool subject_of_transition(const an::Graph& g, int layer, std::string_view from, std::string_view machine, int index, MotionSubject& out) {
    if (!holds(g.layers, layer)) return false;
    const an::Layer& l = at(g.layers, machines_of(g, layer));
    const std::vector<an::Transition>* list = nullptr;
    int state = -1;
    for (std::size_t i = 0; i < l.states.size(); ++i) if (l.states[i].path == from) { list = &l.states[i].transitions; state = static_cast<int>(i); }
    if (list == nullptr) for (std::size_t mi = 0; mi < l.machines.size(); ++mi) {
        const an::Machine& m = l.machines[mi];
        if ((from == "any" || from == "entry") && m.path == machine) {
            list = from == "any" ? &m.any_state : &m.entry;
            state = default_state(l, static_cast<int>(mi));
        }
        for (const auto& [c, ts] : m.machine_transitions) if (at(l.machines, c).path == from) { list = &ts; state = default_state(l, c); }
    }
    if (list == nullptr || !holds(*list, index)) return false;
    an::Transition t = at(*list, index);
    if (t.target <= -2) t.target = default_state(l, -2 - t.target);
    if (t.target == -1) t.target = default_state(l, 0);
    // from any state: from one that is not where it goes
    if (from == "any" && t.target == state) for (std::size_t i = 0; i < l.states.size(); ++i) if (static_cast<int>(i) != state) { state = static_cast<int>(i); break; }
    if (!holds(l.states, t.target)) return false;
    out = {};
    out.layer = layer;
    out.state = from == "entry" ? t.target : state;
    if (from != "entry") out.into = std::move(t);
    out.key = g.layers[static_cast<std::size_t>(layer)].name + "|" + std::string(from) + "|" + std::string(machine) + "|" + std::to_string(index);
    return true;
}

// --- loading --------------------------------------------------------------------------------------------------

struct MotionPreview::Loaded {
    std::shared_ptr<PosedFigure> figure;
    std::uint64_t avatar = 0, key = 0;
    bool root_motion = true;
};
// What the jobs hand over.
struct MotionPreview::Box {
    std::mutex mutex;
    std::optional<std::pair<std::uint64_t, an::ProjectVersion>> project;  // a load that waits for this one to be bound, by its key
    std::shared_ptr<const Loaded> loaded;
    std::vector<std::uint8_t> picture;
    std::uint32_t size = 0;
    std::atomic<bool> drawing{false};
};

namespace {
struct Wanted {
    std::vector<FigureMesh> meshes;
    std::uint64_t avatar = 0;
    bool root_motion = true;
    std::string name;
};
void meshes_below(const ecs::World& w, ecs::Entity e, std::vector<FigureMesh>& out, int depth = 0) {
    if (const auto* r = w.get_read<renderer::MeshRenderer>(e); r != nullptr && r->mesh.id != 0) {
        FigureMesh m;
        m.mesh = assets::AssetId{r->mesh.id}.str();
        if (r->material.id != 0) m.material = assets::AssetId{r->material.id}.str();
        for (const auto& ref : r->materials) m.materials.push_back(ref.id != 0 ? assets::AssetId{ref.id}.str() : std::string());
        if (const ecs::Entity above = ecs::parent_of(w, e); above.valid()) if (const auto* n = w.get_read<scene::EntityName>(above)) m.bone = std::string(schema::intern_text(n->name));
        if (const auto* t = w.get_read<scene::Transform>(e)) m.under = scene::Mat4::trs(t->position, t->rotation, t->scale);
        out.push_back(std::move(m));
    }
    if (depth < 64) for (const schema::EntityRef c : ecs::children_of(w, e)) meshes_below(w, ecs::Entity::from_id(c.id), out, depth + 1);
}
// The scene's character with this graph.
bool scene_figure(Session& s, std::uint64_t graph, Wanted& out) {
    EditMirror* mirror = s.playing() ? nullptr : find_edit_mirror(s);
    ecs::World* w = s.playing() ? s.world() : mirror != nullptr ? mirror->world() : nullptr;
    if (w == nullptr || graph == 0) return false;
    ecs::Query q(*w, ecs::QueryDesc{{ecs::type_id<an::Animator>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) {
        const ecs::Entity e = v.entities()[r];
        const an::Animator* a = w->get_read<an::Animator>(e);
        if (a == nullptr || a->graph.id != graph) continue;
        std::vector<FigureMesh> meshes;
        meshes_below(*w, e, meshes);
        if (meshes.empty()) continue;
        out = {std::move(meshes), a->avatar.id, a->apply_root_motion, "the scene's character"};
        return true;
    }
    return false;
}
// The avatar whose bones the figure has.
std::uint64_t avatar_for(const an::Skeleton& rig, const std::vector<std::pair<std::uint64_t, std::string>>& avatars) {
    std::uint64_t best = 0;
    std::size_t most = 0;
    for (const auto& [id, file] : avatars) {
        Value v;
        an::Avatar a;
        std::string error;
        if (!an::load_json_file(file, v, error) || !an::avatar_from_json(v, a, error)) continue;
        const std::size_t shared = static_cast<std::size_t>(std::ranges::count_if(a.skeleton.names, [&](const std::string& n) { return rig.find(n) >= 0; }));
        if (shared * 10 >= a.skeleton.size() * 9 && shared > most) { most = shared; best = id; }
    }
    return best;
}
}  // namespace

MotionPreview::MotionPreview() : box_(std::make_shared<Box>()) {
    static std::atomic<std::uint64_t> made{0};
    graph_id_ = core::fnv1a64("animation-preview") + made.fetch_add(1);
}
MotionPreview::~MotionPreview() {
    world_.reset();
    an::forget_graph(graph_id_);
    for (std::size_t i = 0; i < tried_.size(); ++i) an::forget_modifier(worn(i));
}

void MotionPreview::load(Session& s, const std::string& figure) {
    assets::Database* db = s.assets();
    if (db == nullptr) { line_ = "Open a project first"; return; }
    if (!waits_ && s.play_starting()) return;  // it reads the same library ahead for the game
    Wanted want;
    std::set<std::uint64_t> ids;
    std::vector<std::string> clips;
    if (!subject_.clip.empty()) clips.push_back(subject_.clip);
    else {
        if (holds(graph_.layers, subject_.layer)) {
            const an::Layer &shown = at(graph_.layers, subject_.layer), &run = at(graph_.layers, machines_of(graph_, subject_.layer));
            const bool own = &shown != &run && holds(shown.synced_motions, subject_.state);
            if (holds(run.states, subject_.state)) motions_in(graph_, own ? at(shown.synced_motions, subject_.state) : at(run.states, subject_.state).motion, clips);
        }
        for (const an::Motion& m : graph_.motions) if (!m.clip.empty()) clips.push_back(m.clip);
        for (const an::Layer& l : graph_.layers) {
            if (is_asset_id(l.mask)) ids.insert(assets::AssetId::parse(l.mask).value);
            for (const an::State& st : l.states) for (const an::MovePart& p : st.parts) ids_in(an::part_to_json(p), ids);
        }
    }
    for (const TriedModifier& t : tried_) for (const an::MovePart& p : t.modifier.parts) ids_in(an::part_to_json(p), ids);
    for (const std::string& c : clips) if (is_asset_id(c)) ids.insert(assets::AssetId::parse(c).value);
    std::vector<std::pair<std::uint64_t, std::string>> avatars;
    std::uint64_t revision = 0;
    {
        const assets::Database::Contents of = db->contents();
        revision = of.revision;
        const auto graph = db->find_path(path_);
        if (!figure.empty()) want = {{FigureMesh{figure, {}, {}, {}, {}}}, 0, true, figure};
        else if (!scene_figure(s, graph != nullptr ? graph->id.value : 0, want)) {
            // the model of the first clip that has one to show
            std::map<std::string, std::string> owner;
            for (const auto& r : of.records) if (r != nullptr && std::ranges::any_of(r->subassets, [](const assets::SubAsset& sub) { return sub.name.starts_with("mesh:"); }))
                for (const assets::SubAsset& sub : r->subassets) if (sub.name.starts_with("clip:")) owner.emplace(sub.id.str(), r->path);
            for (const std::string& c : clips) if (const auto it = owner.find(c); it != owner.end()) { want = {{FigureMesh{it->second, {}, {}, {}, {}}}, 0, true, it->second}; break; }
        }
        for (const auto& r : of.records) if (r != nullptr && r->path.ends_with(".avatar.json")) if (const std::string full = db->checked_file(r->path); !full.empty()) avatars.emplace_back(r->id.value, full);
    }
    played_on_ = want.name;
    std::string named = std::string(s.project_folder()) + "|" + std::to_string(revision) + "|" + std::to_string(want.avatar) + (want.root_motion ? "|r" : "|");
    for (const FigureMesh& m : want.meshes) { named += "|" + m.mesh + "," + m.material; for (const std::string& ref : m.materials) named += "," + ref; }
    for (const std::uint64_t id : ids) named += "|" + std::to_string(id);
    const std::uint64_t key = core::fnv1a64(named);
    if (key == load_key_) return;
    load_key_ = key;
    if (world_ == nullptr) line_ = "Loading the figure";
    const std::shared_ptr<const ThumbDbSnapshot> snap = build_thumb_db_snapshot(s);
    if (snap == nullptr) return;
    if (want.avatar != 0) ids.insert(want.avatar);
    const bool here = waits_ || !jobs::started();
    auto work = [box = box_, snap, want = std::move(want), ids = std::vector<std::uint64_t>(ids.begin(), ids.end()), avatars = std::move(avatars), folder = std::string(s.project_folder()), binds = !s.playing(), here, key] {
        // a running game holds the project already; binding drops what every animator plays, so the thread that steps them does it
        if (binds) {
            an::ProjectVersion project = an::project_version(folder);
            if (here) an::bind_project_version(project);
            else if (!an::project_bound(project)) {
                {
                    const std::lock_guard lock(box->mutex);
                    box->project.emplace(key, std::move(project));
                }
                platform::wake_events();
                return;
            }
        }
        an::read_ahead(ids);
        auto out = std::make_shared<Loaded>();
        out->key = key;
        out->avatar = want.avatar;
        out->root_motion = want.root_motion;
        out->figure = PosedFigure::load(*snap, want.meshes);
        if (out->figure == nullptr) out->figure = PosedFigure::load(*snap, {});
        if (out->avatar == 0 && out->figure != nullptr && out->figure->skeleton().size() != 0) {
            out->avatar = avatar_for(out->figure->skeleton(), avatars);
            if (out->avatar != 0) an::read_ahead(std::array<std::uint64_t, 1>{out->avatar});
        }
        {
            const std::lock_guard lock(box->mutex);
            box->loaded = std::move(out);
        }
        platform::wake_events();
    };
    if (here) { work(); return; }
    jobs::JobDesc job;
    job.name = "motion-preview-load";
    job.subsystem = "editor";
    job.top_level = true;
    job.background = true;
    job.fn = std::move(work);
    jobs::run(std::move(job));
}

void MotionPreview::catch_up(Session& s) {
    if (loaded_ == nullptr || loaded_->key != load_key_) { load_key_ = 0; load(s, figure_); }
    take(s);
    if (world_ == nullptr) return;
    draw();
    take(s);
}

void MotionPreview::take(Session& s) {
    std::optional<std::pair<std::uint64_t, an::ProjectVersion>> project;
    {
        const std::lock_guard lock(box_->mutex);
        project.swap(box_->project);
    }
    if (project.has_value() && project->first == load_key_) {
        if (!s.playing() && !s.play_starting()) {
            an::bind_project_version(project->second);
            world_.reset();
            loaded_.reset();
            line_ = "Loading the figure";
        }
        load_key_ = 0;
        load(s, figure_);
    }
    std::shared_ptr<const Loaded> came;
    {
        const std::lock_guard lock(box_->mutex);
        if (box_->loaded != nullptr) came = std::exchange(box_->loaded, nullptr);
        if (!box_->picture.empty()) {
            drawn_.swap(box_->picture);
            box_->picture.clear();
            drawn_size_ = box_->size;
            ++pictures_;
        }
    }
    if (came == nullptr || came->key != load_key_) return;
    loaded_ = std::move(came);
    refresh();
}

// --- playing ---------------------------------------------------------------------------------------------------

void MotionPreview::show(Session& s, const an::Graph& graph, const std::string& path, MotionSubject subject, const std::map<std::string, double>& values, const std::string& figure) {
    const std::uint64_t hash = core::fnv1a64(core::json::write(an::graph_to_json(graph)));
    const bool other = subject.key != subject_.key || path != path_, changed = other || hash != graph_hash_;
    const bool tried = values != values_ || !dressed_;
    graph_ = graph;
    graph_hash_ = hash;
    path_ = path;
    subject_ = std::move(subject);
    values_ = values;
    if (other) time_ = 0;
    if (subject_.clip.empty() && (!holds(graph_.layers, subject_.layer) || !holds(at(graph_.layers, machines_of(graph_, subject_.layer)).states, subject_.state))) {
        world_.reset();
        line_ = "Drag a clip onto the canvas to see it move";
        load_key_ = 0;
        return;
    }
    figure_ = figure;
    load(s, figure);
    take(s);
    if (loaded_ == nullptr || loaded_->key != load_key_) return;
    if (changed || world_ == nullptr) refresh();
    else if (tried && (!playing || !dressed_)) seek(time());
}

std::uint64_t MotionPreview::worn(std::size_t i) const { return core::fnv1a64("animation-preview|" + std::to_string(graph_id_) + "|" + std::to_string(i)); }

void MotionPreview::try_on(std::vector<TriedModifier> modifiers) {
    std::string named;
    for (const TriedModifier& t : modifiers)
        named += std::to_string(t.asset) + "|" + core::json::write(an::modifier_to_json(t.modifier)) + "|" + std::to_string(t.direction) + "|" + std::to_string(t.seed) + "|";
    const std::uint64_t hash = modifiers.empty() ? 0 : core::fnv1a64(named);
    if (hash == tried_hash_) {
        for (std::size_t i = 0; i < modifiers.size(); ++i) {
            if (modifiers[i].strength == tried_[i].strength) continue;
            if (world_ == nullptr || !playing || !an::set_modifier_strength(*world_, root_, worn(i), modifiers[i].strength)) dressed_ = false;
        }
        tried_ = std::move(modifiers);
        return;
    }
    for (std::size_t i = modifiers.size(); i < tried_.size(); ++i) an::forget_modifier(worn(i));
    tried_ = std::move(modifiers);
    tried_hash_ = hash;
    dressed_ = false;
    lay_out();
}

void MotionPreview::lay_out() {
    for (std::size_t i = 0; i < tried_.size(); ++i) {
        an::MoveModifier m = tried_[i].modifier;
        m.strength_from = {};  // here a slider holds it
        an::register_modifier(worn(i), m);
    }
}

void MotionPreview::dress() {
    const auto put = [&](bool stays) {
        for (std::size_t i = 0; i < tried_.size(); ++i)
            if ((tried_[i].modifier.hold == an::ModifierHold::UntilRemoved) == stays)
                (void)an::put_modifier(*world_, root_, worn(i), {.strength = tried_[i].strength, .direction = tried_[i].direction, .seed = tried_[i].seed});
    };
    double in = 0, lasts = 0;
    for (const TriedModifier& t : tried_) {
        const an::MoveModifier& m = t.modifier;
        if (m.hold == an::ModifierHold::UntilRemoved) in = std::max(in, static_cast<double>(m.in));
        else lasts = std::max(lasts, static_cast<double>(m.in + m.out) + (m.hold == an::ModifierHold::Time ? static_cast<double>(m.hold_seconds) : m.hold_steps * 0.5 * seconds_));
    }
    if (tried_.empty()) return;
    put(true);
    for (int ticks = static_cast<int>(std::min(in, 10.0) / kStep) + 2; ticks > 0; --ticks) an::tick_modifiers(*world_, kStep);
    put(false);
    once_ = lasts > 0;
    if (once_) seconds_ = loops_ ? lasts + 0.5 : std::max(seconds_, lasts + 0.5);
}

float MotionPreview::goes() const {
    const float own = flat(travel_);
    if (world_ == nullptr || own <= 0) return 1;
    const an::MovePace pace = an::pace_of(*world_, root_);
    return pace.speed(own, subject_.motion == BaseMotion::Run ? pace.run : pace.walk) / own;
}
double MotionPreview::left_speed() const { return clip_speed_ * static_cast<double>(goes()); }

std::vector<an::TogetherRow> MotionPreview::together() const {
    if (world_ == nullptr) return {};
    std::vector<an::TogetherRow> rows = an::together_on(*world_, root_);
    for (an::TogetherRow& r : rows) for (an::TogetherCause& c : r.causes)
        for (std::size_t i = 0; i < tried_.size(); ++i) if (c.modifier == worn(i)) { c.modifier = tried_[i].asset; break; }
    return rows;
}

void MotionPreview::play_graph() {
    go_ = -1;
    if (!subject_.clip.empty()) {
        plays_ = {};
        plays_.name = "clip";
        an::Motion m;
        m.name = "Clip";
        m.clip = subject_.clip;
        plays_.motions.push_back(std::move(m));
        an::Layer l;
        l.name = "Base";
        l.machines.push_back({.name = l.name, .path = l.name, .states = {0}, .default_state = 0});
        l.states.push_back({.name = "Clip", .path = "Base.Clip", .motion = 0});
        plays_.layers.push_back(std::move(l));
        time_parameter_ = -1;
        return;
    }
    plays_ = graph_;
    for (an::Layer& l : plays_.layers) {
        for (an::State& st : l.states) { st.transitions.clear(); st.distance.clear(); }
        for (an::Machine& m : l.machines) { m.any_state.clear(); m.entry.clear(); m.machine_transitions.clear(); }
    }
    an::Layer& shown = at(plays_.layers, subject_.layer);
    shown.enabled = true;
    shown.weight = 1;
    an::Layer& run = at(plays_.layers, machines_of(plays_, subject_.layer));
    run.machines.front().default_state = subject_.state;
    time_parameter_ = at(run.states, subject_.state).time_param;
    if (!subject_.into) return;
    go_ = static_cast<int>(plays_.parameters.size());
    plays_.parameters.push_back({.name = std::string(kGo), .type = an::ParameterType::Trigger});
    an::Transition t = *subject_.into;
    t.conditions = {{an::ConditionMode::If, std::string(kGo), 0, go_}};
    t.has_exit_time = t.mute = t.solo = t.exit = false;
    t.interruption = an::Interruption::None;
    t.destination = at(run.states, t.target).path;
    at(run.states, subject_.state).transitions = {std::move(t)};
}

void MotionPreview::refresh() {
    play_graph();
    an::register_graph(graph_id_, plays_);
    lay_out();  // a project bound anew holds none of what was given in memory
    seek(time());
}

// The speed the clip goes; one that walks on the spot goes as fast as legs of that length do.
void MotionPreview::pace_the_clip(const an::Definition& def) {
    clip_speed_ = 0;
    travel_ = {};
    if (subject_.motion == BaseMotion::None && tried_.empty()) return;
    if (subject_.motion == BaseMotion::Walk || subject_.motion == BaseMotion::Run) {
        if (!def.clips.empty()) travel_ = an::clip_travel_velocity(def.clips.front(), 0, 1);
        travel_.y = 0;
        if (flat(travel_) >= 0.05f) clip_speed_ = static_cast<double>(flat(travel_));
        else {
            std::vector<scene::Mat4> rest(def.skeleton.size());
            def.skeleton.to_matrices(def.skeleton.rest, rest);
            float tall = 0.1f;
            for (const scene::Mat4& m : rest) tall = std::max(tall, m.at(1, 3));
            travel_ = {0, 0, (subject_.motion == BaseMotion::Run ? 1.1f : 0.45f) * std::sqrt(9.81f * tall * 0.5f)};
        }
    }
    if (world_->add(root_, ecs::type_id<an::CapsuleMotion>())) world_->get<an::CapsuleMotion>(root_)->velocity = travel_;
}

void MotionPreview::make_world() {
    dressed_ = true;
    once_ = false;
    world_ = std::make_unique<ecs::World>();
    root_ = world_->create<scene::Transform, an::Animator>();
    an::Animator* a = world_->get<an::Animator>(root_);
    a->graph.id = graph_id_;
    a->avatar.id = loaded_->avatar;
    a->apply_root_motion = loaded_->root_motion;
    a->fire_events = false;
    const an::Skeleton& rig = loaded_->figure->skeleton();
    std::vector<ecs::Entity> bones;
    for (std::size_t b = 0; b < rig.size(); ++b) {
        const ecs::Entity e = world_->create<scene::Transform>();
        scene::Transform* t = world_->get<scene::Transform>(e);
        t->position = rig.rest[b].t;
        t->rotation = rig.rest[b].r;
        t->scale = rig.rest[b].s;
        (void)ecs::set_parent(*world_, e, rig.parents[b] >= 0 ? bones[static_cast<std::size_t>(rig.parents[b])] : root_);
        bones.push_back(e);
    }
    if (!bones.empty()) an::name_entities(*world_, bones, rig.names);
    an::set_preview_view(*world_, [](schema::Vec3, float) { return an::LodProjection{.distance = 0, .height = 1, .visible = true, .shadow = false}; });
    std::vector<std::string> issues;
    const auto def = an::definition_of(*world_, root_, &issues);
    if (def == nullptr) {
        world_.reset();
        line_ = issues.empty() ? "It cannot play" : issues.front();
        return;
    }
    line_.clear();
    pace_the_clip(*def);
    an::tick_world(*world_, 0);
    an::AnimatorState* st = world_->get<an::AnimatorState>(root_);
    if (st == nullptr || !holds(plays_.layers, subject_.clip.empty() ? subject_.layer : 0)) return;
    const int layer = subject_.clip.empty() ? subject_.layer : 0, state = subject_.clip.empty() ? subject_.state : 0;
    for (const auto& [name, v] : values_) if (const int p = an::parameter_index(*def, name); p >= 0) (void)an::set_parameter(*def, *st, p, static_cast<float>(v));
    const std::span<const float> values(st->parameters.data(), st->parameters.size());
    const auto length = [&](int of) { return std::clamp(static_cast<double>(an::state_seconds(*def, static_cast<std::size_t>(layer), of, values)), 0.0, 60.0); };
    const double own = length(state);
    loops_ = an::current_state(*def, *st, layer, values).loop;
    lead_ = blend_from_ = blend_to_ = 0;
    seconds_ = own > 0.01 ? own : 1;
    if (!subject_.into || go_ < 0) { dress(); return; }
    // a stretch of the state, the transition, a stretch of the next one
    const an::Transition& t = *subject_.into;
    lead_ = own > 0.01 ? std::min(0.6, own) : 0.3;
    if (t.has_exit_time && own > 0.01) {
        const double leaves = static_cast<double>(t.exit_time);
        lead_ = std::min(lead_, std::max(leaves * own, kStep));
        if (an::AnimatorLayerState* ls = holds(plays_.layers, layer) ? &st->layers[static_cast<std::size_t>(layer)] : nullptr) ls->time = core::loop_time(std::max(0.0, leaves - lead_ / own));
    }
    const double blend = static_cast<double>(t.duration) * (t.fixed_duration ? 1 : std::max(own, 0.01)), after = length(t.target);
    blend_from_ = lead_;
    blend_to_ = lead_ + blend;
    seconds_ = blend_to_ + std::clamp(after - blend, 0.5, 1.2);
}

void MotionPreview::step() {
    const auto def = an::definition_of(*world_, root_);
    an::AnimatorState* st = world_->get<an::AnimatorState>(root_);
    if (def == nullptr || st == nullptr) return;
    for (const auto& [name, v] : values_) if (const int p = an::parameter_index(*def, name); p >= 0) (void)an::set_parameter(*def, *st, p, static_cast<float>(v));
    if (time_parameter_ >= 0) (void)an::set_parameter(*def, *st, time_parameter_, static_cast<float>(std::fmod(time_, seconds_) / seconds_));
    if (go_ >= 0 && time_ <= lead_ && time_ + kStep > lead_) (void)an::set_trigger(*def, *st, go_, true);
    float rate = 1;
    if (auto* motion = world_->get<an::CapsuleMotion>(root_)) {
        rate = goes();
        world_->get<an::Animator>(root_)->speed = rate;
        const auto* t = world_->get_read<scene::Transform>(root_);
        motion->velocity = an::mul(an::qrotate(t->rotation, travel_), rate);
    }
    an::tick_world(*world_, kStep);
    an::tick_modifiers(*world_, kStep);
    time_ += once_ ? kStep : kStep * static_cast<double>(std::max(rate, 0.05f));  // the clip's own time, but for what passes the seconds since it began
}
bool MotionPreview::rounds() const noexcept { return loops_ && !subject_.into && !once_; }
double MotionPreview::time() const noexcept { return rounds() && seconds_ > 0 ? std::fmod(time_, seconds_) : std::min(time_, seconds_); }

void MotionPreview::seek(double to) {
    time_ = left_ = 0;
    following_ = false;
    if (loaded_ == nullptr) return;
    make_world();
    if (world_ == nullptr) return;
    const double until = std::clamp(to, 0.0, seconds_) - kStep * 0.5;
    for (int i = 0; i < kMostTicks && time_ < until; ++i) step();
    moved_ = true;
    if (waits_) draw();
}

bool MotionPreview::runs() const { return world_ != nullptr && playing && std::chrono::steady_clock::now() - seen_ < std::chrono::milliseconds(300); }

void MotionPreview::look(float yaw_to, float pitch_to) noexcept {
    yaw = std::remainder(yaw_to, 6.2831853f);
    pitch = std::clamp(pitch_to, -0.3f, 1.4f);
    moved_ = true;
}

void MotionPreview::advance(Session& s, double dt) {
    seen_ = std::chrono::steady_clock::now();
    take(s);
    if (world_ == nullptr || loaded_ == nullptr || loaded_->key != load_key_) return;  // it stands until the job has read everything anew
    if (playing) {
        left_ += std::clamp(dt, 0.0, 0.1) * speed;
        while (left_ >= kStep) {
            left_ -= kStep;
            if (!rounds() && time_ >= seconds_ + kPause) { const double kept = left_; seek(0); left_ = kept; if (world_ == nullptr) return; }
            step();
            moved_ = true;
        }
    }
    if (moved_ && (waits_ || !box_->drawing.load(std::memory_order_acquire))) draw();
    if (waits_) take(s);
}

void MotionPreview::set_size(std::uint32_t pixels) noexcept {
    const std::uint32_t to = std::clamp(pixels, 64u, 768u);
    if (to != size_) { size_ = to; moved_ = true; }
}

void MotionPreview::draw() {
    moved_ = false;
    const auto def = an::definition_of(*world_, root_);
    if (def == nullptr) return;
    an::present_world(*world_, 1, static_cast<float>(kStep));
    const an::Skeleton& rig = def->skeleton;
    an::Pose local = an::last_pose(*world_, root_);
    if (local.size() != rig.size()) local = rig.rest;
    if (local.empty()) return;
    std::vector<scene::Mat4> bones(rig.size()), rest(rig.size());
    rig.to_matrices(local, bones);
    rig.to_matrices(rig.rest, rest);
    const scene::Transform* t = world_->get_read<scene::Transform>(root_);
    const scene::Mat4 stands = t != nullptr ? scene::Mat4::trs(t->position, t->rotation, t->scale) : scene::Mat4::identity();
    float tall = 0.1f, x = 0, z = 0;
    for (std::size_t b = 0; b < bones.size(); ++b) {
        bones[b] = stands * bones[b];
        tall = std::max(tall, rest[b].at(1, 3));
        x += bones[b].at(0, 3) / static_cast<float>(bones.size());
        z += bones[b].at(2, 3) / static_cast<float>(bones.size());
    }
    middle_x_ = following_ ? middle_x_ + (x - middle_x_) * 0.25f : x;
    middle_z_ = following_ ? middle_z_ + (z - middle_z_) * 0.25f : z;
    following_ = true;
    FigureView view;
    view.yaw = yaw;
    view.pitch = pitch;
    view.x = middle_x_;
    view.z = middle_z_;
    view.y = tall * 0.56f;
    view.height = tall * 1.45f;
    auto work = [figure = loaded_->figure, names = rig.names, parents = rig.parents, bones = std::move(bones), view, size = size_, box = box_] {
        std::vector<std::uint8_t> rgba;
        const bool ok = figure->draw(names, parents, bones, view, size, rgba);
        {
            const std::lock_guard lock(box->mutex);
            if (ok) { box->picture = std::move(rgba); box->size = size; }
        }
        box->drawing.store(false, std::memory_order_release);
        platform::wake_events();
    };
    box_->drawing.store(true, std::memory_order_release);
    if (waits_ || !jobs::started()) { work(); return; }
    jobs::JobDesc job;
    job.name = "motion-preview";
    job.subsystem = "editor";
    job.top_level = true;
    job.background = true;
    job.fn = std::move(work);
    jobs::run(std::move(job));
}

Value MotionPreview::report() const {
    Value out = obj({{"seconds", num(seconds_)}, {"time", num(time())}, {"loops", Value(loops_)}, {"figure", Value(played_on_)}, {"line", Value(line_)}});
    if (blend_to_ > 0) out.set("transition", Value(Array{num(blend_from_), num(blend_to_)}));
    if (clip_speed_ > 0) out.set("speed", obj({{"own", num(clip_speed_)}, {"left", num(left_speed())}}));
    if (world_ != nullptr && !tried_.empty()) {
        Array lie;
        for (std::size_t i = 0; i < tried_.size(); ++i)
            lie.emplace_back(obj({{"modifier", Value(assets::AssetId{tried_[i].asset}.str())}, {"name", Value(tried_[i].modifier.name)}, {"strength", num(static_cast<double>(tried_[i].strength))},
                                  {"works_at", num(static_cast<double>(an::modifier_strength(*world_, root_, worn(i))))}}));
        out.set("modifiers", Value(std::move(lie)));
        const std::vector<an::TogetherRow> rows = together();
        out.set("together", together_json(rows, [this](std::uint64_t id) -> ModifierName {
            for (const TriedModifier& t : tried_) if (t.asset == id) return {assets::AssetId{id}.str(), t.modifier.name};
            return {assets::AssetId{id}.str(), {}};
        }));
    }
    const auto def = world_ != nullptr ? an::definition_of(*world_, root_) : nullptr;
    const auto* st = world_ != nullptr ? world_->get_read<an::AnimatorState>(root_) : nullptr;
    if (def == nullptr || st == nullptr) return out;
    Array layers;
    for (std::size_t li = 0; li < st->layers.size() && li < def->graph.layers.size(); ++li) {
        const an::AnimatorLayerState& ls = st->layers[li];
        const an::Layer& run = at(def->graph.layers, machines_of(def->graph, static_cast<int>(li)));
        Array states;
        const auto add = [&](int state, double at_time, double weight) {
            if (!holds(run.states, state)) return;
            Value row = obj({{"state", Value(at(run.states, state).path)}, {"time", num(at_time)}, {"weight", num(weight)}});
            Array parts;
            for (const an::MovePart& p : at(run.states, state).parts) if (p.kind != nullptr && p.enabled) parts.emplace_back(std::string(p.kind->name));
            if (!parts.empty()) row.set("parts", Value(std::move(parts)));
            states.push_back(std::move(row));
        };
        add(ls.state, core::normalized(ls.time), ls.next >= 0 ? 1 - static_cast<double>(ls.progress) : 1);
        if (ls.next >= 0) add(ls.next, core::normalized(ls.next_time), static_cast<double>(ls.progress));
        layers.emplace_back(obj({{"layer", Value(def->graph.layers[li].name)}, {"weight", num(li == 0 ? 1 : static_cast<double>(an::layer_weight(*st, static_cast<int>(li))))}, {"states", Value(std::move(states))}}));
    }
    out.set("layers", Value(std::move(layers)));
    if (const auto* t = world_->get_read<scene::Transform>(root_)) out.set("travelled", Value(Array{num(static_cast<double>(t->position.x)), num(static_cast<double>(t->position.y)), num(static_cast<double>(t->position.z))}));
    return out;
}

// --- for commands and panels -----------------------------------------------------------------------------------

namespace {
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool letter(char c) { return lower(c) >= 'a' && lower(c) <= 'z'; }
// Whether a name holds a word: Walk, LeftWalk and walk_fast hold walk, Trunk does not hold run.
bool holds_word(std::string_view name, std::string_view word) {
    for (std::size_t i = 0; i + word.size() <= name.size(); ++i) {
        if (i > 0 && letter(name[i - 1]) && lower(name[i]) == name[i]) continue;
        if (std::ranges::equal(name.substr(i, word.size()), word, [](char a, char b) { return lower(a) == b; })) return true;
    }
    return false;
}
constexpr std::pair<BaseMotion, std::string_view> kMotionWords[] = {{BaseMotion::Stand, "idle"}, {BaseMotion::Stand, "stand"}, {BaseMotion::Walk, "walk"}, {BaseMotion::Run, "run"}, {BaseMotion::Run, "jog"}};
constexpr std::string_view kTogether[] = {"pace", "not_possible", "takes", "clip", "body", "balance"};
}  // namespace

BaseMotion base_motion_of(std::string_view clip) noexcept {
    for (const auto& [motion, word] : kMotionWords) if (holds_word(clip, word)) return motion;
    return BaseMotion::None;
}

std::string no_clip_of(BaseMotion motion) {
    std::string names;
    for (const auto& [of, word] : kMotionWords) if (of == motion) names += (names.empty() ? "" : " or ") + std::string(word);
    return "The project has no " + std::string(motion == BaseMotion::Stand ? "standing" : motion == BaseMotion::Run ? "running" : "walking") + " clip: import one with " + names + " in its name";
}

bool clip_of_motion(Session& s, BaseMotion motion, const std::string& figure, std::string& id, std::string& name) {
    assets::Database* db = s.assets();
    if (db == nullptr) return false;
    struct Found { bool other = true, bare = true; std::size_t letters = 0; std::string name, id; };
    std::optional<Found> best;
    // of the figure, then of a model that has a body to show; the plainest name of them
    const auto ask = [&](const std::string& clip, const std::string& asset, bool other, bool bare) {
        if (base_motion_of(clip) != motion) return;
        Found f{other, bare, clip.size(), clip, asset};
        const auto order = [](const Found& x) { return std::tie(x.other, x.bare, x.letters, x.name, x.id); };
        if (!best || order(f) < order(*best)) best = std::move(f);
    };
    const assets::Database::Contents of = db->contents();
    for (const auto& r : of.records) {
        if (r == nullptr) continue;
        const std::string_view file = platform::file_name(r->path);
        if (file.ends_with(".clip.json")) ask(std::string(file.substr(0, file.size() - 10)), r->id.str(), true, true);
        const bool body = std::ranges::any_of(r->subassets, [](const assets::SubAsset& sub) { return sub.name.starts_with("mesh:"); });
        for (const assets::SubAsset& sub : r->subassets) if (sub.name.starts_with("clip:")) ask(sub.name.substr(5), sub.id.str(), r->path != figure, !body);
    }
    if (!best) return false;
    id = best->id;
    name = best->name;
    return true;
}

Value together_json(std::span<const an::TogetherRow> rows, const std::function<ModifierName(std::uint64_t)>& name) {
    Array out;
    for (const an::TogetherRow& r : rows) {
        Array causes;
        for (const an::TogetherCause& c : r.causes) {
            Value by = Value(Object{});
            if (c.modifier == 0) by.set("state", Value(true));
            else {
                const ModifierName who = name(c.modifier);
                by.set("modifier", Value(who.id));
                by.set("name", Value(who.name));
            }
            by.set("value", num(static_cast<double>(c.value)));
            causes.push_back(std::move(by));
        }
        out.emplace_back(obj({{"what", Value(std::string(kTogether[static_cast<std::size_t>(r.what)]))}, {"name", Value(r.name)}, {"value", num(static_cast<double>(r.value))}, {"causes", Value(std::move(causes))}}));
    }
    return Value(std::move(out));
}

CommandResult answer_of(Session& s, const CommandArgs& a, MotionPreview& figure) {
    if (!figure.ready()) return CommandResult::fail(figure.line());
    figure.seek(a.num("time", 0));
    figure.advance(s, 0);
    Value out = figure.report();
    if (const std::string given = a.str("out"); !given.empty()) {
        std::string to, written, error;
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

MotionPreview& motion_preview(Session& session) {
    auto& p = session.command_state("animation.preview");
    if (!p) p = std::make_unique<MotionPreview>();
    return static_cast<MotionPreview&>(*p);
}
namespace {
std::uint64_t picture_revision(Session& session, std::string_view, bool wait) {
    MotionPreview& p = motion_preview(session);
    if (wait && !p.waits()) {
        // a taken picture shows the figure as it stands, loaded and drawn
        p.wait_for_all(true);
        p.catch_up(session);
        p.wait_for_all(false);
    }
    return p.pictures();
}
bool picture(Session& session, std::string_view, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    std::uint32_t size = 0;
    const std::vector<std::uint8_t>& pixels = motion_preview(session).pixels(size);
    if (size == 0 || pixels.size() != static_cast<std::size_t>(size) * size * 4) return false;
    width = height = size;
    rgba = pixels;
    return true;
}
}  // namespace
JAGE_EDITOR_IMAGE_SOURCE("motion", &picture_revision, &picture);

}  // namespace jage::editor
