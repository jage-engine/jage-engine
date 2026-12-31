#include "jage/vfx/stop.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::vfx {
namespace {

constexpr std::int64_t kMaxTicks = std::numeric_limits<std::int64_t>::max() / 2;
constexpr double kUnattachedHz = 60;

enum class Op : std::uint8_t { Play, Stop, StopClear, Pause, SimulateRestart, SimulateOn };
struct Request {
    Op op = Op::Play;
    ecs::Entity entity;
    bool children = true;
    float seconds = 0;
};

struct Side {
    explicit Side(ecs::World& w)
        : emitters(std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleEmitter>()}, {}, {}, {}, true})),
          trails(std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<TrailRenderer>()}, {}, {}, {}, false})),
          effects(std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleEffect>()}, {}, {}, {}, false})),
          subs(std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleSubEmitters>()}, {}, {}, {}, false})),
          graphs(std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleGraph>()}, {}, {}, {}, true})) {}
    std::unique_ptr<ecs::Query> emitters, trails, effects, subs, graphs;
    const sim::Simulation* sim = nullptr;  // attached: its base rate is read at each step (a restore may change it)
    std::mutex queue_mutex;  // requests arrive from script threads
    std::vector<Request> queue;
    std::vector<ecs::Entity> list, disable, destroy, respawn;
    std::unordered_set<std::uint64_t> sub_ids;
    struct SpawnedEffect {
        ecs::Entity entity;
        std::uint64_t asset_id = 0;
        std::shared_ptr<const ParticleAsset> asset;
        std::vector<ecs::Entity> nodes;
    };
    std::unordered_map<std::uint64_t, SpawnedEffect> spawned_effects;
    std::uint64_t seen_asset_generation = 0;
};

Side& side(System& sys) {
    std::shared_ptr<void>& p = sys.stop_side();
    if (!p) p = std::make_shared<Side>(sys.world());
    return *static_cast<Side*>(p.get());
}

std::int64_t add_ticks(std::int64_t a, std::int64_t b) noexcept { return b > kMaxTicks - a ? kMaxTicks : a + b; }

std::int64_t ceil_ticks(double x, std::uint32_t base_hz) noexcept {
    const double t = x * static_cast<double>(base_hz) * 65536.0;
    if (!(t > 0)) return 0;
    if (t >= static_cast<double>(kMaxTicks)) return kMaxTicks;
    return core::saturate_cast<std::int64_t>(std::ceil(t));
}

double longest_delay(const ParticleEmitter& m) noexcept { return static_cast<double>(std::max(m.start_delay, m.start_delay_max)); }

// the count a step (attached) or a frame of `dt` scaled seconds (un-attached, at 60 steps a second) adds
std::int64_t step_ticks(const ParticleEmitter& m, const System& sys, float dt) noexcept {
    double x = 65536.0 * static_cast<double>(m.simulation_speed);
    if (!sys.deferred()) x = x * static_cast<double>(dt) * kUnattachedHz;
    return stop_ticks(x);
}

scene::Mat4 world_matrix(const ecs::World& w, ecs::Entity e) {
    if (const auto* l = w.get_read<scene::LocalToWorld>(e)) return l->value;
    if (const auto* t = w.get_read<scene::Transform>(e)) return scene::local_matrix(*t);
    return scene::Mat4{};
}

template <typename T> bool has_column(const ecs::ChunkView& v) noexcept { return v.column_read(ecs::type_id<T>()) != nullptr; }

bool same_bits(const schema::Vec3& a, const schema::Vec3& b) noexcept {
    return std::bit_cast<std::uint32_t>(a.x) == std::bit_cast<std::uint32_t>(b.x) && std::bit_cast<std::uint32_t>(a.y) == std::bit_cast<std::uint32_t>(b.y) &&
           std::bit_cast<std::uint32_t>(a.z) == std::bit_cast<std::uint32_t>(b.z);
}

void refresh_subs(Side& sd) {
    sd.sub_ids.clear();
    for (ecs::ChunkView& v : sd.subs->chunks()) {
        const auto rows = v.get_read<ParticleSubEmitters>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) for (const ParticleSubEmitter& s : rows[r].emitters) sd.sub_ids.insert(s.emitter.id);
    }
}

bool is_sub(const Side& sd, ecs::Entity e) { return sd.sub_ids.contains(e.id()); }

void start_count(ParticleStop& ps, const ParticleEmitter& m, std::uint32_t base_hz) noexcept {
    ps.ticks = 0;
    ps.end = stop_end(m, base_hz);
    ps.state = ParticleStopState::Running;
    ps.stopped = false;
    ps.counted = true;
}

// whether the system has a count now; one that gains it while running or paused counts from this moment, never from 0 to 0
void set_counted(ParticleStop& ps, const ParticleEmitter& m, bool counted, std::uint32_t base_hz) noexcept {
    if (counted && !ps.counted && (ps.state == ParticleStopState::Running || ps.state == ParticleStopState::Paused)) {
        ps.ticks = 0;
        ps.end = stop_end(m, base_hz);
        ps.stopped = false;
    }
    ps.counted = counted;
}

// an emitter's start is its children's (Unity's Play with children): those that do not start by themselves
void start_children(System& sys, Side& sd, ecs::Entity e, bool parent_counted) {
    ecs::World& w = sys.world();
    std::vector<ecs::Entity> below{e};
    for (std::size_t k = 0; k < below.size(); ++k)
        for (const schema::EntityRef c : ecs::children_of(w, below[k])) below.push_back(ecs::Entity::from_id(c.id));
    for (std::size_t k = 1; k < below.size(); ++k) {
        const ecs::Entity x = below[k];
        const auto* child = w.get_read<ParticleEmitter>(x);
        if (child == nullptr || child->play_on_awake || is_sub(sd, x)) continue;
        if (stop_counted(*child, false)) {
            const auto* read = w.get_read<ParticleStop>(x);
            if (read == nullptr || (read->state != ParticleStopState::None && read->state != ParticleStopState::Fired)) continue;
            start_count(*w.get<ParticleStop>(x), *child, sys.base_hz());
            sys.present_play(x, System::Start::Restart);
        } else if (parent_counted) {
            sys.present_play(x, System::Start::IfIdle);
        }
    }
}

// ---- graph effects (manual 49, "The runtime"): the same count from the compiled stop bound ----

// the effect's bound graph in strict code: bound, or through the resolver; null when neither has it
std::shared_ptr<const BoundGraph> strict_graph(const ParticleGraph& g) { return resolve_graph(g.asset.id); }

bool graph_counted(const ParticleGraph& g, const BoundGraph* b) noexcept {
    return b != nullptr && b->ok && b->program.stop_finite && (g.stop_action == ParticleStopAction::Disable || g.stop_action == ParticleStopAction::Destroy);
}
std::int64_t graph_ticks(const ParticleGraph& g, const System& sys, float dt) noexcept {
    double x = 65536.0 * static_cast<double>(g.simulation_speed);
    if (!sys.deferred()) x = x * static_cast<double>(dt) * kUnattachedHz;
    return stop_ticks(x);
}
void start_graph_count(ParticleStop& ps, const BoundGraph& b, std::uint32_t base_hz) noexcept {
    ps.ticks = 0;
    ps.end = ceil_ticks(b.program.stop_bound, base_hz);
    ps.state = ParticleStopState::Running;
    ps.stopped = false;
    ps.counted = true;
}
void set_graph_counted(ParticleStop& ps, const BoundGraph* b, bool counted, std::uint32_t base_hz) noexcept {
    if (counted && b != nullptr && !ps.counted && (ps.state == ParticleStopState::Running || ps.state == ParticleStopState::Paused)) {
        ps.ticks = 0;
        ps.end = ceil_ticks(b->program.stop_bound, base_hz);
        ps.stopped = false;
    }
    ps.counted = counted;
}
void enabled_graphs(Side& sd, std::vector<ecs::Entity>& out) {
    out.clear();
    for (ecs::ChunkView& v : sd.graphs->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) out.push_back(v.entities()[r]);
    std::sort(out.begin(), out.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
}

// placed particle assets become their emitters and respawn when their bound asset changes; in a world without ticks once their document is read
void spawn_effects(System& sys, Side& sd) {
    ecs::World& w = sys.world();
    const auto waits = [&](std::uint64_t id) { return sd.sim == nullptr && asset_expected(id); };
    bool again = false;
    std::erase_if(sd.spawned_effects, [&](const auto& kv) { return !w.alive(kv.second.entity); });
    const std::uint64_t gen = asset_bind_generation();
    const bool generation_changed = gen != sd.seen_asset_generation;
    std::vector<ecs::Entity>& pending = sd.list;
    std::vector<ecs::Entity>& respawn = sd.respawn;
    pending.clear();
    respawn.clear();
    for (ecs::ChunkView& v : sd.effects->chunks()) {
        const std::span<const ParticleEffect> fxs = v.get_read<ParticleEffect>();
        const std::span<const ecs::Entity> ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const bool waiting = waits(fxs[r].asset.id);
            again = again || (waiting && generation_changed);
            if (waiting) continue;
            if (!fxs[r].spawned) { pending.push_back(ents[r]); continue; }
            const auto it = sd.spawned_effects.find(ents[r].id());
            if (it == sd.spawned_effects.end()) continue;
            if (it->second.asset_id != fxs[r].asset.id) { respawn.push_back(ents[r]); continue; }
            if (generation_changed) {
                const std::shared_ptr<const ParticleAsset> cur = bound_asset(fxs[r].asset.id);
                if (cur != nullptr && cur != it->second.asset) respawn.push_back(ents[r]);
            }
        }
    }
    if (!again) sd.seen_asset_generation = gen;
    for (const ecs::Entity e : respawn) {
        if (const auto it = sd.spawned_effects.find(e.id()); it != sd.spawned_effects.end()) {
            for (auto rit = it->second.nodes.rbegin(); rit != it->second.nodes.rend(); ++rit)
                if (w.alive(*rit)) w.destroy(*rit);
            it->second.nodes.clear();
        }
        if (ParticleEffect* fx = w.get<ParticleEffect>(e)) fx->spawned = false;
        pending.push_back(e);
    }
    for (const ecs::Entity e : pending) {
        // an edit in place that wrote the component again: the emitters of before go first
        if (const auto it = sd.spawned_effects.find(e.id()); it != sd.spawned_effects.end())
            for (auto node = it->second.nodes.rbegin(); node != it->second.nodes.rend(); ++node) if (w.alive(*node)) w.destroy(*node);
        ParticleEffect& fx = *w.get<ParticleEffect>(e);
        fx.spawned = true;
        const std::uint64_t id = fx.asset.id;
        std::shared_ptr<const ParticleAsset> asset = bound_asset(id);
        if (asset == nullptr) {
            std::string error;
            if (const AssetResolver resolver = asset_resolver(); resolver != nullptr && !resolver(id, error))
                core::emit(core::Severity::Warning, "vfx", "ParticleEffect: " + error);
            asset = bound_asset(id);
        }
        if (asset == nullptr) {
            sd.spawned_effects.erase(e.id());
            core::emit(core::Severity::Warning, "vfx", "ParticleEffect names particle asset " + std::to_string(id) + ", which is not bound");
            continue;
        }
        std::vector<std::string> issues;
        std::vector<ecs::Entity> nodes;
        (void)instantiate_asset(w, *asset, e, issues, &nodes);
        sd.spawned_effects[e.id()] = Side::SpawnedEffect{e, id, std::move(asset), std::move(nodes)};
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", i);
    }
}

// the presentation components and the count of every emitter, the trail count of every trail renderer, in a step
void add_components(System& sys, Side& sd) {
    ecs::World& w = sys.world();
    std::vector<ecs::Entity>& lacking = sd.list;
    lacking.clear();
    for (ecs::ChunkView& v : sd.emitters->chunks()) {
        if (has_column<ParticleState>(v) && has_column<ParticleData>(v) && has_column<ParticleTrailData>(v) && has_column<ParticleStop>(v)) continue;
        for (std::uint32_t r = 0; r < v.count; ++r) lacking.push_back(v.entities()[r]);
    }
    for (const ecs::Entity e : lacking)
        for (const ecs::TypeId t : {ecs::type_id<ParticleState>(), ecs::type_id<ParticleData>(), ecs::type_id<ParticleTrailData>(), ecs::type_id<ParticleStop>()}) (void)w.add(e, t);
    lacking.clear();
    for (ecs::ChunkView& v : sd.graphs->chunks()) {
        if (has_column<ParticleGraphState>(v) && has_column<ParticleStop>(v)) continue;
        for (std::uint32_t r = 0; r < v.count; ++r) lacking.push_back(v.entities()[r]);
    }
    for (const ecs::Entity e : lacking)
        for (const ecs::TypeId t : {ecs::type_id<ParticleGraphState>(), ecs::type_id<ParticleStop>()}) (void)w.add(e, t);
    lacking.clear();
    for (ecs::ChunkView& v : sd.trails->chunks()) {
        if (has_column<TrailStop>(v)) continue;
        for (std::uint32_t r = 0; r < v.count; ++r) lacking.push_back(v.entities()[r]);
    }
    for (const ecs::Entity e : lacking) {
        if (!w.add(e, ecs::type_id<TrailStop>())) continue;
        const scene::Mat4 m = world_matrix(w, e);
        const TrailRenderer& tr = *w.get_read<TrailRenderer>(e);
        TrailStop& ts = *w.get<TrailStop>(e);
        ts.last = {m.m[12], m.m[13], m.m[14]};
        ts.time = tr.time;
        ts.emitting = tr.emitting;
        ts.autodestruct = tr.autodestruct;
    }
}

// the enabled emitters in entity order
void enabled_emitters(Side& sd, std::vector<ecs::Entity>& out) {
    out.clear();
    for (ecs::ChunkView& v : sd.emitters->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) out.push_back(v.entities()[r]);
    std::sort(out.begin(), out.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
}

void count(System& sys, Side& sd, float dt) {
    ecs::World& w = sys.world();
    enabled_emitters(sd, sd.list);
    for (const ecs::Entity e : sd.list) {
        const auto* read = w.get_read<ParticleStop>(e);
        if (read == nullptr || !read->counted || read->state != ParticleStopState::Running) continue;
        const std::int64_t q = step_ticks(*w.get_read<ParticleEmitter>(e), sys, dt);
        if (q == 0) continue;
        ParticleStop& ps = *w.get<ParticleStop>(e);
        ps.ticks = add_ticks(ps.ticks, q);
    }
    enabled_graphs(sd, sd.list);
    for (const ecs::Entity e : sd.list) {
        const auto* read = w.get_read<ParticleStop>(e);
        if (read == nullptr || !read->counted || read->state != ParticleStopState::Running) continue;
        const std::int64_t q = graph_ticks(*w.get_read<ParticleGraph>(e), sys, dt);
        if (q == 0) continue;
        ParticleStop& ps = *w.get<ParticleStop>(e);
        ps.ticks = add_ticks(ps.ticks, q);
    }
}

// play on awake on the first enabled step, an authored or scripted playing, the restart of a fired Disable that is enabled again
void starts(System& sys, Side& sd) {
    ecs::World& w = sys.world();
    enabled_emitters(sd, sd.list);
    const std::vector<ecs::Entity> order = sd.list;
    for (const ecs::Entity e : order) {
        const auto* m = w.get_read<ParticleEmitter>(e);
        const auto* read = w.get_read<ParticleStop>(e);
        if (m == nullptr || read == nullptr) continue;
        const bool sub = is_sub(sd, e);
        const bool counted = stop_counted(*m, sub);
        bool start = false;
        if (!sub && read->state == ParticleStopState::None) start = (m->play_on_awake && !read->awake) || m->playing;
        else if (!sub && read->state == ParticleStopState::Fired) start = counted && (m->play_on_awake || m->playing);
        if (!start && read->counted == counted && read->awake) continue;
        ParticleStop& ps = *w.get<ParticleStop>(e);
        set_counted(ps, *m, counted, sys.base_hz());
        ps.awake = true;
        if (!start) continue;
        if (counted) {
            start_count(ps, *m, sys.base_hz());
            sys.present_play(e, System::Start::Restart);
        } else {
            ps.state = ParticleStopState::Running;
        }
        start_children(sys, sd, e, counted);
    }
    enabled_graphs(sd, sd.list);
    const std::vector<ecs::Entity> graphs = sd.list;
    for (const ecs::Entity e : graphs) {
        const auto* g = w.get_read<ParticleGraph>(e);
        const auto* read = w.get_read<ParticleStop>(e);
        if (g == nullptr || read == nullptr) continue;
        if (sd.sim == nullptr && asset_expected(g->asset.id)) continue;
        const std::shared_ptr<const BoundGraph> b = strict_graph(*g);
        const bool counted = graph_counted(*g, b.get());
        bool start = false;
        if (read->state == ParticleStopState::None) start = (g->play_on_awake && !read->awake) || g->playing;
        else if (read->state == ParticleStopState::Fired) start = counted && (g->play_on_awake || g->playing);
        if (!start && read->counted == counted && read->awake) continue;
        ParticleStop& ps = *w.get<ParticleStop>(e);
        set_graph_counted(ps, b.get(), counted, sys.base_hz());
        ps.awake = true;
        if (!start) continue;
        if (counted) {
            start_graph_count(ps, *b, sys.base_hz());
            sys.present_play(e, System::Start::Restart);
        } else {
            ps.state = ParticleStopState::Running;
        }
    }
}

void fire(System& sys, Side& sd, float dt) {
    ecs::World& w = sys.world();
    enabled_emitters(sd, sd.list);
    for (const ecs::Entity e : sd.list) {
        const auto* read = w.get_read<ParticleStop>(e);
        if (read == nullptr || !read->counted || read->state != ParticleStopState::Running || read->ticks < read->end) continue;
        const ParticleEmitter& m = *w.get_read<ParticleEmitter>(e);
        if (step_ticks(m, sys, dt) == 0) continue;
        w.get<ParticleStop>(e)->state = ParticleStopState::Fired;
        if (auto* st = w.get<ParticleState>(e)) { st->playing = false; st->emitting = false; st->finished = true; st->delay = -1; }
        if (m.stop_action == ParticleStopAction::Disable) {
            if (auto* d = w.get<ParticleData>(e)) d->particles.clear();
            if (auto* t = w.get<ParticleTrailData>(e)) t->points.clear();
            sd.disable.push_back(e);
        } else {
            sd.destroy.push_back(e);
        }
    }
    enabled_graphs(sd, sd.list);
    for (const ecs::Entity e : sd.list) {
        const auto* read = w.get_read<ParticleStop>(e);
        if (read == nullptr || !read->counted || read->state != ParticleStopState::Running || read->ticks < read->end) continue;
        const ParticleGraph& g = *w.get_read<ParticleGraph>(e);
        if (graph_ticks(g, sys, dt) == 0) continue;
        w.get<ParticleStop>(e)->state = ParticleStopState::Fired;
        sys.present_stop(e, true);
        if (auto* st = w.get<ParticleGraphState>(e)) st->finished = true;
        (g.stop_action == ParticleStopAction::Disable ? sd.disable : sd.destroy).push_back(e);
    }
}

void trails(System& sys, Side& sd, float dt) {
    ecs::World& w = sys.world();
    const std::int64_t q = sys.deferred() ? kStopStep : stop_ticks(65536.0 * static_cast<double>(dt) * kUnattachedHz);
    for (ecs::ChunkView& v : sd.trails->chunks()) {
        if (!has_column<TrailStop>(v)) continue;
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            const TrailRenderer& tr = v.get_read<TrailRenderer>()[r];
            TrailStop& ts = *w.get<TrailStop>(e);
            ts.time = tr.time;
            ts.emitting = tr.emitting;
            ts.autodestruct = tr.autodestruct;
            const scene::Mat4 m = world_matrix(w, e);
            const schema::Vec3 at{m.m[12], m.m[13], m.m[14]};
            ts.idle = !same_bits(at, ts.last) && ts.emitting ? 0 : add_ticks(ts.idle, q);
            ts.last = at;
            if (ts.autodestruct && q > 0 && ts.idle >= ceil_ticks(static_cast<double>(ts.time), sys.base_hz())) sd.destroy.push_back(e);
        }
    }
}

// after the loops, so a destroy never pulls an entity out from under a later one
void apply_actions(System& sys, Side& sd) {
    ecs::World& w = sys.world();
    if (sys.edit_view()) { sd.disable.clear(); sd.destroy.clear(); return; }
    for (const ecs::Entity e : sd.disable) if (w.alive(e)) w.set_enabled(e, false);
    for (const ecs::Entity e : sd.destroy) if (w.alive(e)) ecs::destroy_subtree(w, e);
    sd.disable.clear();
    sd.destroy.clear();
}

// one emitter and, with children, its subtree
template <typename F>
void walk(ecs::World& w, ecs::Entity e, bool children, F&& one) {
    one(e);
    if (!children) return;
    for (const schema::EntityRef c : std::vector<schema::EntityRef>(ecs::children_of(w, e).begin(), ecs::children_of(w, e).end())) walk(w, ecs::Entity::from_id(c.id), true, one);
}

// the count of an emitter a request touches: added where a structural change may happen
ParticleStop* stop_of(System& sys, ecs::Entity e) {
    ecs::World& w = sys.world();
    if (!w.has<ParticleStop>(e) && sys.may_add()) (void)w.add(e, ecs::type_id<ParticleStop>());
    return w.get<ParticleStop>(e);
}

void graph_play_one(System& sys, ecs::Entity x) {
    ecs::World& w = sys.world();
    auto* g = w.get<ParticleGraph>(x);
    if (g == nullptr) return;
    g->playing = true;
    const std::shared_ptr<const BoundGraph> b = strict_graph(*g);
    const bool counted = graph_counted(*g, b.get());
    ParticleStop* ps = stop_of(sys, x);
    if (ps == nullptr) { sys.present_play(x, System::Start::Unchanged); return; }
    set_graph_counted(*ps, b.get(), counted, sys.base_hz());
    if (!counted) {
        ps->state = ParticleStopState::Running;
        sys.present_play(x, System::Start::Unchanged);
        return;
    }
    System::Start how = System::Start::Restart;
    if (ps->state == ParticleStopState::Paused) {
        ps->state = ParticleStopState::Running;
        how = System::Start::Resume;
    } else if (ps->state == ParticleStopState::Running && !ps->stopped && ps->ticks < ceil_ticks(b->program.emission_bound, sys.base_hz())) {
        how = System::Start::Keep;
    } else {
        start_graph_count(*ps, *b, sys.base_hz());
    }
    sys.present_play(x, how);
}

void graph_stop_one(System& sys, ecs::Entity x, bool clear) {
    ecs::World& w = sys.world();
    auto* g = w.get<ParticleGraph>(x);
    if (g == nullptr) return;
    g->playing = false;
    if (auto* ps = w.get<ParticleStop>(x)) {
        const std::shared_ptr<const BoundGraph> b = strict_graph(*g);
        const bool counted = graph_counted(*g, b.get());
        set_graph_counted(*ps, b.get(), counted, sys.base_hz());
        if (counted) {
            if (ps->state == ParticleStopState::Running || ps->state == ParticleStopState::Paused) {
                ps->stopped = true;
                ps->end = clear ? ps->ticks : std::min(ps->end, add_ticks(ps->ticks, ceil_ticks(b->program.lifetime_chain, sys.base_hz())));
            }
        } else if (ps->state == ParticleStopState::Running) {
            ps->state = ParticleStopState::None;
        }
    }
    sys.present_stop(x, clear);
}

void graph_pause_one(System& sys, ecs::Entity x) {
    ecs::World& w = sys.world();
    const auto* g = w.get_read<ParticleGraph>(x);
    if (g == nullptr) return;
    if (const auto* read = w.get_read<ParticleStop>(x); read != nullptr && read->state == ParticleStopState::Running && read->counted) w.get<ParticleStop>(x)->state = ParticleStopState::Paused;
    sys.present_pause(x);
}

void graph_simulate_one(System& sys, ecs::Entity x, float seconds, bool restart) {
    ecs::World& w = sys.world();
    auto* g = w.get<ParticleGraph>(x);
    if (g == nullptr) return;
    if (restart) g->playing = true;
    const std::shared_ptr<const BoundGraph> b = strict_graph(*g);
    const bool counted = graph_counted(*g, b.get());
    if (ParticleStop* ps = stop_of(sys, x)) {
        set_graph_counted(*ps, b.get(), counted, sys.base_hz());
        if (counted) {
            if (restart) start_graph_count(*ps, *b, sys.base_hz());
            if (ps->state == ParticleStopState::Running || ps->state == ParticleStopState::Paused)
                ps->ticks = add_ticks(ps->ticks, stop_ticks(65536.0 * static_cast<double>(g->simulation_speed) * static_cast<double>(seconds) * static_cast<double>(sys.base_hz())));
        } else if (restart) {
            ps->state = ParticleStopState::Running;
        }
    }
    sys.present_simulate(x, seconds, restart);
}

void play_one(System& sys, Side& sd, ecs::Entity x) {
    ecs::World& w = sys.world();
    graph_play_one(sys, x);
    auto* m = w.get<ParticleEmitter>(x);
    if (m == nullptr) return;
    m->playing = true;
    const bool counted = stop_counted(*m, is_sub(sd, x));
    ParticleStop* ps = stop_of(sys, x);
    if (ps == nullptr) { sys.present_play(x, System::Start::Unchanged); return; }
    set_counted(*ps, *m, counted, sys.base_hz());
    if (!counted) {
        if (!is_sub(sd, x)) ps->state = ParticleStopState::Running;
        sys.present_play(x, System::Start::Unchanged);
        return;
    }
    System::Start how = System::Start::Restart;
    if (ps->state == ParticleStopState::Paused) {
        ps->state = ParticleStopState::Running;
        how = System::Start::Resume;
    } else if (ps->state == ParticleStopState::Running && !ps->stopped && ps->ticks < emission_end(*m, sys.base_hz())) {
        how = System::Start::Keep;
    } else {
        start_count(*ps, *m, sys.base_hz());
    }
    sys.present_play(x, how);
}

void stop_one(System& sys, Side& sd, ecs::Entity x, bool clear) {
    ecs::World& w = sys.world();
    graph_stop_one(sys, x, clear);
    auto* m = w.get<ParticleEmitter>(x);
    if (m == nullptr) return;
    m->playing = false;
    if (auto* ps = w.get<ParticleStop>(x)) {
        const bool counted = stop_counted(*m, is_sub(sd, x));
        set_counted(*ps, *m, counted, sys.base_hz());
        if (counted) {
            if (ps->state == ParticleStopState::Running || ps->state == ParticleStopState::Paused) {
                ps->stopped = true;
                ps->end = clear ? ps->ticks : std::min(ps->end, add_ticks(ps->ticks, ceil_ticks(static_cast<double>(curve_bound(m->start_lifetime)), sys.base_hz())));
            }
        } else if (ps->state == ParticleStopState::Running) {
            ps->state = ParticleStopState::None;
        }
    }
    sys.present_stop(x, clear);
}

void pause_one(System& sys, Side& sd, ecs::Entity x) {
    ecs::World& w = sys.world();
    graph_pause_one(sys, x);
    const auto* m = w.get_read<ParticleEmitter>(x);
    if (m == nullptr) return;
    if (const auto* read = w.get_read<ParticleStop>(x); read != nullptr && read->state == ParticleStopState::Running && stop_counted(*m, is_sub(sd, x))) {
        ParticleStop& ps = *w.get<ParticleStop>(x);
        set_counted(ps, *m, true, sys.base_hz());
        ps.state = ParticleStopState::Paused;
    }
    sys.present_pause(x);
}

void simulate_one(System& sys, Side& sd, ecs::Entity x, float seconds, bool restart) {
    ecs::World& w = sys.world();
    graph_simulate_one(sys, x, seconds, restart);
    auto* m = w.get<ParticleEmitter>(x);
    if (m == nullptr) return;
    if (restart) m->playing = true;
    const bool counted = stop_counted(*m, is_sub(sd, x));
    if (ParticleStop* ps = stop_of(sys, x)) {
        set_counted(*ps, *m, counted, sys.base_hz());
        if (counted) {
            if (restart) start_count(*ps, *m, sys.base_hz());
            if (ps->state == ParticleStopState::Running || ps->state == ParticleStopState::Paused)
                ps->ticks = add_ticks(ps->ticks, stop_ticks(65536.0 * static_cast<double>(m->simulation_speed) * static_cast<double>(seconds) * static_cast<double>(sys.base_hz())));
        } else if (restart && !is_sub(sd, x)) {
            ps->state = ParticleStopState::Running;
        }
    }
    sys.present_simulate(x, seconds, restart);
}

void apply(System& sys, Side& sd, const Request& q) {
    ecs::World& w = sys.world();
    if (!w.alive(q.entity)) return;
    switch (q.op) {
        case Op::Play: walk(w, q.entity, q.children, [&](ecs::Entity x) { play_one(sys, sd, x); }); break;
        case Op::Stop: walk(w, q.entity, q.children, [&](ecs::Entity x) { stop_one(sys, sd, x, false); }); break;
        case Op::StopClear: walk(w, q.entity, q.children, [&](ecs::Entity x) { stop_one(sys, sd, x, true); }); break;
        case Op::Pause: walk(w, q.entity, q.children, [&](ecs::Entity x) { pause_one(sys, sd, x); }); break;
        case Op::SimulateRestart: walk(w, q.entity, q.children, [&](ecs::Entity x) { simulate_one(sys, sd, x, q.seconds, true); }); break;
        case Op::SimulateOn: walk(w, q.entity, q.children, [&](ecs::Entity x) { simulate_one(sys, sd, x, q.seconds, false); }); break;
    }
}

void request(System& sys, const Request& q) {
    Side& sd = side(sys);
    if (sys.deferred() && core::thread_step_depth() == 0) {
        const std::lock_guard<std::mutex> lock(sd.queue_mutex);
        sd.queue.push_back(q);
        return;
    }
    refresh_subs(sd);
    apply(sys, sd, q);
}

void late_step(System& sys) {
    Side& sd = side(sys);
    if (sd.sim != nullptr) sys.set_deferred(true, sd.sim->clock().base_hz);
    apply_requests(sys);
    spawn_effects(sys, sd);
    add_components(sys, sd);
    refresh_subs(sd);
    count(sys, sd, 0);
    starts(sys, sd);
    fire(sys, sd, 0);
    trails(sys, sd, 0);
    apply_actions(sys, sd);
}

}  // namespace

bool stop_counted(const ParticleEmitter& m, bool sub) noexcept {
    return !sub && !m.loop && (m.stop_action == ParticleStopAction::Disable || m.stop_action == ParticleStopAction::Destroy);
}

std::int64_t stop_end(const ParticleEmitter& m, std::uint32_t base_hz) noexcept {
    double x = longest_delay(m);
    x += static_cast<double>(m.duration);
    x += static_cast<double>(curve_bound(m.start_lifetime));
    return ceil_ticks(x, base_hz);
}

std::int64_t emission_end(const ParticleEmitter& m, std::uint32_t base_hz) noexcept {
    double x = longest_delay(m);
    x += static_cast<double>(m.duration);
    return ceil_ticks(x, base_hz);
}

std::int64_t stop_ticks(double x) noexcept {
    if (!(x > 0)) return 0;
    if (x >= static_cast<double>(kMaxTicks)) return kMaxTicks;
    return core::saturate_cast<std::int64_t>(std::round(x));
}

void request_play(System& sys, ecs::Entity e, bool with_children) { request(sys, Request{Op::Play, e, with_children, 0}); }
void request_stop(System& sys, ecs::Entity e, bool with_children, bool clear) { request(sys, Request{clear ? Op::StopClear : Op::Stop, e, with_children, 0}); }
void request_pause(System& sys, ecs::Entity e, bool with_children) { request(sys, Request{Op::Pause, e, with_children, 0}); }
void request_simulate(System& sys, ecs::Entity e, float seconds, bool with_children, bool restart) {
    request(sys, Request{restart ? Op::SimulateRestart : Op::SimulateOn, e, with_children, seconds});
}

void apply_requests(System& sys) {
    Side& sd = side(sys);
    std::vector<Request> queued;
    {
        const std::lock_guard<std::mutex> lock(sd.queue_mutex);
        queued = std::exchange(sd.queue, {});
    }
    if (queued.empty()) return;
    refresh_subs(sd);
    for (const Request& q : queued) apply(sys, sd, q);
}

bool stop_finished(const ecs::World& w, ecs::Entity e) noexcept {
    if (const auto* g = w.get_read<ParticleGraph>(e)) {
        const auto* ps = w.get_read<ParticleStop>(e);
        const ParticleStopState state = ps != nullptr ? ps->state : ParticleStopState::None;
        const bool counted = ps != nullptr && (ps->awake || state != ParticleStopState::None) ? ps->counted : graph_counted(*g, strict_graph(*g).get());
        return counted && (state == ParticleStopState::Fired || state == ParticleStopState::None);
    }
    const auto* m = w.get_read<ParticleEmitter>(e);
    if (m == nullptr) return false;
    const auto* ps = w.get_read<ParticleStop>(e);
    const ParticleStopState state = ps != nullptr ? ps->state : ParticleStopState::None;
    // before its first step the emitter's own settings say whether it gets a count
    const bool counted = ps != nullptr && (ps->awake || state != ParticleStopState::None) ? ps->counted : stop_counted(*m, false);
    return counted && (state == ParticleStopState::Fired || state == ParticleStopState::None);
}

std::int64_t stop_ticks_remaining(const ecs::World& w, ecs::Entity e) noexcept {
    const auto* ps = w.get_read<ParticleStop>(e);
    if (ps == nullptr || !ps->counted) return -1;
    if (ps->state == ParticleStopState::Fired) return 0;
    if (ps->state == ParticleStopState::None) return -1;
    return std::max<std::int64_t>(0, ps->end - ps->ticks);
}

bool attach_stop(sim::Simulation& sim, System& sys, std::string* error) {
    sim::System late = sim::declared("vfx-late");
    late.main = [](ecs::World&, const sim::Tick&, void* user) { late_step(*static_cast<System*>(user)); };
    late.user = &sys;
    if (sim.add(std::move(late), error) == sim::kNoSystem) return false;
    sys.set_deferred(true, sim.clock().base_hz);
    side(sys).sim = &sim;
    return true;
}

void stop_before_frame(System& sys) {
    Side& sd = side(sys);
    apply_requests(sys);
    spawn_effects(sys, sd);
    add_components(sys, sd);
    refresh_subs(sd);
    starts(sys, sd);
}

void despawn_effects(System& sys) {
    ecs::World& w = sys.world();
    for (auto& [id, made] : side(sys).spawned_effects) {
        for (auto node = made.nodes.rbegin(); node != made.nodes.rend(); ++node) if (w.alive(*node)) w.destroy(*node);
        if (ParticleEffect* fx = w.alive(made.entity) ? w.get<ParticleEffect>(made.entity) : nullptr) fx->spawned = false;
    }
    side(sys).spawned_effects.clear();
}

void stop_after_frame(System& sys, float dt) {
    Side& sd = side(sys);
    refresh_subs(sd);
    count(sys, sd, dt);
    fire(sys, sd, dt);
    trails(sys, sd, dt);
    apply_actions(sys, sd);
}

namespace {
// the stop rule's scenario: Destroy and Disable effects on the count, a placed asset at step 10 and gameplay entities after them
struct StopScenario final : sim::ScenarioData {
    std::uint64_t asset = 0;
};

std::unique_ptr<sim::ScenarioData> create_stop_scenario_with(sim::Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, const core::json::Value& params,
                                                            std::string& error) {
    auto d = std::make_unique<StopScenario>();
    if (params.type() == core::json::Type::Object)
        for (const auto& [k, v] : params.as_object()) {
            if (k == "asset" && v.type() == core::json::Type::String) d->asset = std::strtoull(v.as_string().c_str(), nullptr, 16);
            else { error = "vfx-stop: unknown parameter " + k + " (asset: a 16-hex particle asset id)"; return nullptr; }
        }
    link_vfx_components();
    for (std::size_t i = 0; i < std::max<std::size_t>(entities, 1); ++i) {
        const ecs::Entity e = w.create<scene::Transform, ParticleEmitter>();
        w.get<scene::Transform>(e)->position = {static_cast<float>(i), 0, 0};
        ParticleEmitter& m = *w.get<ParticleEmitter>(e);
        m.loop = false;
        m.duration = 0.25f * static_cast<float>(1 + i % 4);
        m.start_lifetime = between(0.1f, 0.4f);
        m.emission_rate = constant(20);
        m.auto_random_seed = false;
        m.seed = static_cast<std::uint32_t>(seed) + static_cast<std::uint32_t>(i);
        m.stop_action = i % 2 == 0 ? ParticleStopAction::Destroy : ParticleStopAction::Disable;
    }
    sim::System s;
    s.name = "vfx-stop-placer";
    s.subsystem = "vfx";
    s.main = [](ecs::World& world, const sim::Tick& t, void* user) {
        const auto* p = static_cast<const StopScenario*>(user);
        if (t.step == 10 && p->asset != 0) world.get<ParticleEffect>(world.create<scene::Transform, ParticleEffect>())->asset.id = p->asset;
        if (t.step % 30 == 0) (void)world.create<scene::Transform>();
    };
    s.user = d.get();
    if (sim.add(std::move(s), &error) == sim::kNoSystem) return nullptr;
    return d;
}

std::unique_ptr<sim::ScenarioData> create_stop_scenario(sim::Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error) {
    return create_stop_scenario_with(sim, w, seed, entities, core::json::Value{}, error);
}
}  // namespace

JAGE_SYSTEM("vfx-late", "vfx") {
    s.group(schema::SystemGroup::LateSimulation).order(std::numeric_limits<std::int32_t>::max() - 16);
    s.reads<ParticleSubEmitters>().reads<TrailRenderer>().reads<scene::LocalToWorld>();
    s.writes<ParticleEffect>().writes<ParticleEmitter>().writes<ParticleGraph>().writes<ParticleStop>().writes<TrailStop>().writes<ParticleState>().writes<ParticleData>().writes<ParticleTrailData>().writes<ParticleGraphState>();
    s.doc("the strict side of particle systems and graph effects once per base step: queued requests, placed particle assets become emitters, the presentation components and the stop counts are added, systems start, count and take their stop action (disable, destroy), trail renderers autodestruct");
}

}  // namespace jage::vfx

static const jage::sim::ScenarioRegistration jage_vfx_stop_scenario{jage::sim::Scenario{
    "vfx-stop", "non-looping Destroy and Disable effects on the stop count, a particle asset placed at step 10 and gameplay entities every 30 steps at 60 Hz", 60,
    &jage::vfx::create_stop_scenario, &jage::vfx::create_stop_scenario_with, "asset: a 16-hex particle asset id the effect at step 10 names (none: no effect)"}};
