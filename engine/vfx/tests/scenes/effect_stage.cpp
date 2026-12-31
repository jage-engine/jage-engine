#include <algorithm>
#include <array>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "graph_cli.hpp"
#include "jage/vfx/graph_run.hpp"
#include "vfx_cli.hpp"
#include "jage/vfx/scene.hpp"

namespace jage::vfx {
using namespace cli;
using core::json::Object;
using core::json::Value;
namespace r = rhi;
namespace rg = rendergraph;

bool build_scene(renderer::Renderer* rn, ecs::World& world, std::string& error) {
    link_vfx_components();
    std::uint64_t glow = 0, smoke = 0, spark = 0;
    if (rn != nullptr) {
        if (!preview(*rn, world, error)) return false;
        glow = particle_material(*rn, "vfx/glow", renderer::BlendMode::Additive, false, "glow");
        smoke = particle_material(*rn, "vfx/smoke", renderer::BlendMode::Alpha, true, "smoke");
        spark = particle_material(*rn, "vfx/spark", renderer::BlendMode::Additive, false, "spark");
    }
    // the ground the sparks and the fountain bounce on
    const ecs::Entity ground = world.create<scene::Transform>();
    struct Placed { const char* effect; schema::Vec3 at; float scale; std::uint64_t material; };
    const Placed placed[] = {{"fire", {-2.6f, 0, 0.8f}, 1, glow}, {"smoke", {2.4f, 0.2f, -0.6f}, 0.7f, smoke}, {"sparks", {0.2f, 1.6f, 1.2f}, 1, spark}, {"splash", {1.4f, 0, 1.6f}, 0.5f, smoke},
                            {"fountain", {-0.8f, 0, -1.2f}, 0.5f, spark}, {"wake", {0, 0.02f, 2}, 0.5f, smoke}, {"gpu-storm", {3.4f, 2.6f, -6}, 0.25f, glow},
                            {"dust", {1.2f, 0.05f, -1.8f}, 1, 0}, {"burst", {-1.6f, 1, 1.6f}, 1, 0}, {"confetti", {2.6f, 0.1f, 1.2f}, 0.5f, 0}};  // these three on their built-in sprites
    for (const Placed& p : placed) {
        ParticleAsset a;
        if (!builtin_effect(p.effect, a)) { error = std::string("no built-in effect ") + p.effect; return false; }
        const ecs::Entity fx = place(world, a, p.at, p.scale, p.material);
        // the scene keeps every effect alive: one that fires once loops here, its children with it
        std::vector<ecs::Entity> all{fx};
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const schema::EntityRef c : ecs::children_of(world, all[i])) all.push_back(ecs::Entity::from_id(c.id));
        for (const ecs::Entity e : all) if (auto* m = world.get<ParticleEmitter>(e); m != nullptr && !m->loop) { m->loop = true; m->play_on_awake = true; }
        if (auto* c = world.get<ParticleCollision>(fx)) { c->planes.clear(); c->planes.push_back(schema::EntityRef{ground.id()}); }
    }
    // a CPU storm the size of the GPU one (the budget's load on the CPU path)
    {
        ParticleAsset a;
        (void)builtin_effect("gpu-storm", a);
        const ecs::Entity fx = place(world, a, {-3.4f, 2.6f, -6}, 0.25f, glow);
        ParticleEmitter& e = *world.get<ParticleEmitter>(fx);
        e.path = ParticlePath::Cpu;
        e.max_particles = 10000;
        e.emission_rate = constant(2500);
    }
    // a trail renderer that circles the scene
    const ecs::Entity tr = world.create<scene::Transform, TrailRenderer>();
    TrailRenderer& t = *world.get<TrailRenderer>(tr);
    t.time = 1.2f;
    t.width = linear(0.25f, 0);
    t.color = gradient({ColorKey{0, {1, 0.8f, 0.3f, 1}}, ColorKey{1, {1, 0.3f, 0.1f, 1}}}, {ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 0}});
    t.material.id = glow;
    return true;
}

void state_values(const ecs::World& world, StateValues& out) {
    static_assert(sizeof(Particle) == 27 * 4, "a new Particle field joins state_values");
    out.words.clear();
    out.values.clear();
    auto& w32 = out.words;
    auto& f = out.values;
    const auto v3 = [&f](const schema::Vec3& v) { f.insert(f.end(), {v.x, v.y, v.z}); };
    const auto colour = [&f](const schema::Color& c) { f.insert(f.end(), {c.r * 255.0f, c.g * 255.0f, c.b * 255.0f, c.a * 255.0f}); };
    const auto point = [&](const TrailPoint& p) {
        w32.push_back(p.particle);
        v3(p.position);
        f.insert(f.end(), {static_cast<float>(p.time), p.width});
        colour(p.color);
    };
    ecs::World& w = const_cast<ecs::World&>(world);
    auto sorted = [&w](ecs::TypeId type) {
        std::vector<ecs::Entity> list;
        ecs::Query q(w, ecs::QueryDesc{{type}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) list.push_back(v.entities()[r]);
        std::sort(list.begin(), list.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
        return list;
    };
    const std::vector<ecs::Entity> emitters = sorted(ecs::type_id<ParticleEmitter>()), renderers = sorted(ecs::type_id<TrailRenderer>());
    w32.insert(w32.end(), {static_cast<std::uint32_t>(emitters.size()), static_cast<std::uint32_t>(renderers.size())});
    for (const ecs::Entity e : emitters) {
        const auto* d = world.get_read<ParticleData>(e);
        w32.push_back(d != nullptr ? static_cast<std::uint32_t>(d->particles.size()) : 0u);
        if (d != nullptr)
            for (const Particle& p : d->particles) {
                w32.insert(w32.end(), {p.id, p.seed});
                v3(p.position); v3(p.velocity); v3(p.animated_velocity); v3(p.rotation); v3(p.angular_velocity); v3(p.size_axes);
                f.insert(f.end(), {p.size, p.lifetime, p.remaining});
                colour(p.color);
            }
        const auto* s = world.get_read<ParticleState>(e);
        w32.push_back(s != nullptr ? 1u : 0u);
        if (s != nullptr) {
            w32.insert(w32.end(), {s->serial, s->loops, s->seed, s->emitting ? 1u : 0u, s->playing ? 1u : 0u, s->finished ? 1u : 0u, s->paused ? 1u : 0u,
                                   static_cast<std::uint32_t>(s->burst_cycles.size())});
            for (const std::uint32_t c : s->burst_cycles) w32.push_back(c);
            f.insert(f.end(), {s->time, static_cast<float>(s->elapsed), s->delay, s->emit_carry, s->distance_carry});
            v3(s->last_position);
        }
        const auto* t = world.get_read<ParticleTrailData>(e);
        w32.push_back(t != nullptr ? 1u : 0u);
        if (t != nullptr) {
            w32.push_back(static_cast<std::uint32_t>(t->points.size()));
            for (const TrailPoint& p : t->points) point(p);
        }
    }
    for (const ecs::Entity e : renderers) {
        const TrailRenderer& t = *world.get_read<TrailRenderer>(e);
        f.push_back(static_cast<float>(t.clock));
        w32.push_back(static_cast<std::uint32_t>(t.points.size()));
        for (const TrailPoint& p : t.points) point(p);
    }
}

namespace {
// moves the trail renderer of the scene around its circle at time t
void move_trail(ecs::World& w, float t) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<TrailRenderer>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (auto* tr = w.get<scene::Transform>(v.entities()[r])) tr->position = {3 * dcos(t * 1.7f), 1.2f + 0.4f * dsin(t * 3.1f), 3 * dsin(t * 1.7f) - 1};
}
double vfx_gpu_ms(const rg::FrameData& d) {
    std::uint64_t ns = 0;
    for (const rg::PassStats& p : d.passes) if (p.name.starts_with("vfx-") || p.name == "decal-queued") ns += p.gpu_ns;
    return static_cast<double>(ns) / 1e6;
}
// The default shader profile as it was, back at the end of the scope.
struct ProfileKept {
    std::string profile = shaders::default_profile();
    ProfileKept() = default;
    ProfileKept(const ProfileKept&) = delete;
    ProfileKept& operator=(const ProfileKept&) = delete;
    ~ProfileKept() { shaders::set_default_profile(profile); }
};
// A run's target, destroyed at the end of the scope on every way out.
struct TargetKept {
    r::Device* dev = nullptr;
    r::TextureHandle texture;
    TargetKept() = default;
    TargetKept(const TargetKept&) = delete;
    TargetKept& operator=(const TargetKept&) = delete;
    ~TargetKept() { if (dev != nullptr && texture.valid()) dev->destroy(texture); }
};
}  // namespace

bool run_scene(r::Device* dev, const SceneOptions& o, SceneReport& out, std::string& error) {
    out = SceneReport{};
    // the run's profile is the default one only while it runs
    const ProfileKept kept;
    if (!o.profile.empty()) shaders::set_default_profile(o.profile);
    const bool native = dev != nullptr && dev->capabilities().backend != r::Backend::Null;
    std::unique_ptr<renderer::Renderer> rn;
    if (native) {
        rn = std::make_unique<renderer::Renderer>(*dev);
        if (!rn->init(error)) return false;
    }
    ecs::World world;
    if (!build_scene(rn.get(), world, error)) return false;
    System& sys = system_for(world);
    sys.set_budget(budget_for(o.profile.empty() ? shaders::default_profile() : o.profile));
    out.budget = sys.budget();
    renderer::RenderSettings rs = renderer::preview_settings();
    rs.width = o.width;
    rs.height = o.height;
    rs.requires_depth_texture = true;
    scene::TransformSystem transforms;
    std::unique_ptr<rg::Graph> graph;
    TargetKept target_kept;
    target_kept.dev = dev;
    r::TextureHandle& target = target_kept.texture;
    if (native) {
        graph = std::make_unique<rg::Graph>(*dev);
        graph->set_gpu_timing(rg::GpuTiming::On);
        r::TextureDesc td;
        td.width = o.width; td.height = o.height;
        td.format = scene_target_format(*dev);
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "vfx-scene-target";
        target = dev->create_texture(td);
    }
    r::ResourceState state = r::ResourceState::Common;
    const std::uint32_t warm = std::min<std::uint32_t>(o.frames / 2, 60);  // the CPU systems fill up before the measured frames, the GPU storm's ring only after 240 frames
    double cpu = 0, cpu_wall = 0, gpu = 0;
    std::int64_t collect_start = 0, collect_cpu_start = 0;
    std::uint32_t measured = 0, gpu_measured = 0;
    for (std::uint32_t f = 0; f < o.frames; ++f) {
        move_trail(world, static_cast<float>(f) * o.dt);
        (void)transforms.update(world);
        sys.update(o.dt, 1);
        if (f == warm) { collect_start = collect_ns(); collect_cpu_start = collect_cpu_ns(); }
        if (f >= warm) { cpu += static_cast<double>(sys.stats().simulate_cpu_ns) / 1e6; cpu_wall += static_cast<double>(sys.stats().simulate_ns) / 1e6; ++measured; }
        if (native && f + 1 < o.frames) {
            dev->begin_frame();
            graph->begin();
            const rg::TextureId id = graph->import_texture(target, state, "vfx-scene-target");
            rn->render(world, *graph, id, rs);
            graph->export_resource(id, r::ResourceState::Common);
            if (!graph->compile()) { error = "the frame graph did not compile"; dev->end_frame(); return false; }
            graph->execute();
            dev->end_frame();
            state = r::ResourceState::Common;
            if (f >= warm + 3) {
                gpu += vfx_gpu_ms(graph->frame_data());
                ++gpu_measured;
                for (const rg::PassStats& p : graph->frame_data().passes) {
                    out.frame_gpu_ms += static_cast<double>(p.gpu_ns) / 1e6;
                    if (!p.name.starts_with("vfx-") && p.name != "decal-queued") continue;
                    auto it = std::find_if(out.passes.begin(), out.passes.end(), [&](const auto& e) { return e.first == p.name; });
                    if (it == out.passes.end()) it = out.passes.insert(out.passes.end(), {std::string(p.name), 0.0});
                    it->second += static_cast<double>(p.gpu_ns) / 1e6;
                }
            }
        }
    }
    out.frames = o.frames;
    const double collected = static_cast<double>(std::max(1u, measured - (native ? 1u : 0u)));
    out.cpu_ms = measured > 0 ? cpu / measured : 0;
    out.cpu_wall_ms = measured > 0 ? cpu_wall / measured : 0;
    out.collect_ms = measured > 0 ? static_cast<double>(collect_cpu_ns() - collect_cpu_start) / 1e6 / collected : 0;
    out.collect_wall_ms = measured > 0 ? static_cast<double>(collect_ns() - collect_start) / 1e6 / collected : 0;
    out.gpu_ms = gpu_measured > 0 ? gpu / gpu_measured : 0;
    if (gpu_measured > 0) {
        out.frame_gpu_ms /= gpu_measured;
        for (auto& [name, ms] : out.passes) ms /= gpu_measured;
    }
    const Stats& st = sys.stats();
    out.emitters = st.emitters;
    out.gpu_emitters = st.gpu_emitters;
    out.particles = st.particles;
    out.gpu_particles = st.gpu_particles;
    out.trail_points = st.trail_points;
    out.hash = state_hash(world);
    state_values(world, out.state);
    if (native) {
        dev->wait_idle();
        if (!rn->render_to_image(world, rs, out.rgba, error)) return false;
        out.width = rs.width;
        out.height = rs.height;
        out.draws = rn->procedural_draws();
        out.gpu_simulation = gpu_simulates(*rn);
        out.gpu_compacts = gpu_compacts(*rn);
        dev->destroy(target);
        target = {};
    }
    out.within_budget = out.cpu_ms + out.collect_ms <= static_cast<double>(out.budget.cpu_ms) && out.gpu_ms <= static_cast<double>(out.budget.gpu_ms);
    release_system(world);
    return true;
}

bool run_decal_bench(r::Device* dev, const DecalBenchOptions& o, DecalBenchReport& out, std::string& error) {
    out = DecalBenchReport{};
    if (!o.profile.empty()) shaders::set_default_profile(o.profile);
    Budget budget = budget_for(o.profile.empty() ? shaders::default_profile() : o.profile);
    budget.max_decals = std::max(budget.max_decals, o.count);
    out.max_decals = budget.max_decals;
    // placement: particles fall onto a plane 1 m below in a steady rain, each hit places a decal and ends its particle
    {
        ecs::World world;
        const ecs::Entity plane = world.create<scene::Transform>();
        world.get<scene::Transform>(plane)->position = {0, -1, 0};
        const ecs::Entity e = world.create<scene::Transform, ParticleEmitter>();
        ParticleEmitter& m = *world.get<ParticleEmitter>(e);
        m.simulation_space = ParticleSpace::World; m.max_particles = 4000; m.start_lifetime = flat(2); m.start_speed = flat(0); m.emission_rate = flat(1200);
        m.auto_random_seed = false; m.seed = 7;
        for (const ecs::TypeId t : {ecs::type_id<ParticleShape>(), ecs::type_id<ParticleVelocity>(), ecs::type_id<ParticleCollision>(), ecs::type_id<ParticleCollisionDecal>()}) (void)world.add(e, t);
        ParticleShape& sh = *world.get<ParticleShape>(e);
        sh.kind = ParticleShapeKind::Box; sh.scale = {6, 0.01f, 6};
        ParticleVelocity& v = *world.get<ParticleVelocity>(e);
        v.enabled = true; v.world_space = true; v.y = flat(-5);
        ParticleCollision& c = *world.get<ParticleCollision>(e);
        c.enabled = true; c.planes.push_back(schema::EntityRef{plane.id()}); c.min_kill_speed = 1e6f;
        ParticleCollisionDecal& d = *world.get<ParticleCollisionDecal>(e);
        d.enabled = true; d.lifetime = 4;
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        System& sys = system_for(world);
        sys.set_budget(budget);
        std::int64_t cpu = 0;
        std::uint64_t placed = 0;
        for (std::uint32_t f = 0; f < 240; ++f) {
            sys.update(1.0f / 60, 1);
            if (f >= 60) { cpu += sys.stats().decal_cpu_ns; placed += sys.stats().decals_placed; }
        }
        out.placed = static_cast<std::uint32_t>(placed);
        out.place_us = placed > 0 ? static_cast<double>(cpu) / 1000.0 / static_cast<double>(placed) : 0;
        release_system(world);
    }
    // the frame: `count` decals on the test scene's ground in view
    const bool native = dev != nullptr && dev->capabilities().backend != r::Backend::Null;
    if (!native) return true;
    renderer::Renderer rn(*dev);
    if (!rn.init(error)) return false;
    ecs::World world;
    if (!preview(rn, world, error)) return false;
    System& sys = system_for(world);
    sys.set_budget(budget);
    const auto side = core::saturate_cast<std::uint32_t>(std::ceil(std::sqrt(static_cast<double>(std::max(1u, o.count)))));
    for (std::uint32_t i = 0; i < o.count; ++i) {
        PooledDecal d;
        const float u = (static_cast<float>(i % side) + 0.5f) / static_cast<float>(side), v = (static_cast<float>(i / side) + 0.5f) / static_cast<float>(side);
        d.position = {-3.6f + 7.2f * u, 0, -2.0f + 5.6f * v};
        d.size = 0.3f; d.lifetime = 1e9f; d.look = static_cast<ParticleDecalLook>(i % 2);
        (void)sys.place_decal(d);
    }
    if (o.off) sys.set_decals(false);
    renderer::RenderSettings rs = renderer::preview_settings();
    rs.width = o.width; rs.height = o.height;
    rg::Graph graph(*dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    r::TextureDesc td;
    td.width = o.width; td.height = o.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    td.name = "vfx-decal-target";
    const r::TextureHandle target = dev->create_texture(td);
    const std::uint32_t warm = 10;
    std::int64_t age = 0, prepare = 0, queue_start = 0, wall_start = 0;
    double pass = 0, frame = 0;
    std::uint32_t measured = 0;
    for (std::uint32_t f = 0; f < warm + o.frames; ++f) {
        sys.update(1.0f / 60, 1);
        if (f == warm) { dev->wait_idle(); queue_start = decal_queue_cpu_ns(); wall_start = platform::monotonic_ns(); }
        dev->begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "vfx-decal-target");
        rn.render(world, graph, id, rs);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "the frame graph did not compile"; dev->end_frame(); return false; }
        graph.execute();
        dev->end_frame();
        if (f < warm) continue;
        ++measured;
        age += sys.stats().decal_cpu_ns;
        prepare += rn.stats().queued_decal_cpu_ns;
        out.pass = false;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            frame += static_cast<double>(p.gpu_ns) / 1e6;
            if (p.name == "decal-queued") { pass += static_cast<double>(p.gpu_ns) / 1e6; out.pass = true; }
            auto it = std::find_if(out.passes.begin(), out.passes.end(), [&](const auto& e) { return e.first == p.name; });
            if (it == out.passes.end()) it = out.passes.insert(out.passes.end(), {std::string(p.name), 0.0});
            it->second += static_cast<double>(p.gpu_ns) / 1e6;
        }
        out.queued = static_cast<std::uint32_t>(rn.queued_decals().size());
        out.drawn = rn.stats().queued_decals;
        out.feature_passes = rn.stats().feature_passes;
    }
    dev->wait_idle();
    const double n = std::max(1u, measured);
    out.frame_wall_ms = static_cast<double>(platform::monotonic_ns() - wall_start) / 1e6 / n;
    out.age_us = static_cast<double>(age) / 1000.0 / n;
    out.queue_us = static_cast<double>(decal_queue_cpu_ns() - queue_start) / 1000.0 / n;
    out.prepare_us = static_cast<double>(prepare) / 1000.0 / n;
    out.pass_gpu_ms = pass / n;
    out.frame_gpu_ms = frame / n;
    for (auto& [name, ms] : out.passes) ms /= n;
    dev->wait_idle();
    dev->destroy(target);
    release_system(world);
    return true;
}

bool bench(r::Device* dev, std::uint32_t particles, std::uint32_t frames, BenchReport& out, std::string& error) {
    out = BenchReport{};
    out.particles = particles;
    const bool native = dev != nullptr && dev->capabilities().backend != r::Backend::Null;
    std::unique_ptr<renderer::Renderer> rn;
    if (native) { rn = std::make_unique<renderer::Renderer>(*dev); if (!rn->init(error)) return false; }
    out.gpu_simulation = native && gpu_simulates(*rn);
    const double per = 10000.0 / std::max(1u, particles);
    // the CPU path: an emitter that holds `particles` alive (lifetime 2 s, the rate refills it), noise, size and colour over life
    for (int path = 0; path < 2; ++path) {
        if (path == 1 && !out.gpu_simulation) break;
        ecs::World world;
        std::uint64_t mat = 0;
        if (native) {
            if (!preview(*rn, world, error)) return false;
            mat = particle_material(*rn, "vfx/bench", renderer::BlendMode::Additive, false, "glow");
        }
        ParticleAsset a;
        (void)builtin_effect("gpu-storm", a);
        const ecs::Entity fx = place(world, a, {0, 1.5f, -3}, 0.4f, mat);
        ParticleEmitter& e = *world.get<ParticleEmitter>(fx);
        e.path = path == 0 ? ParticlePath::Cpu : ParticlePath::Gpu;
        e.max_particles = particles;
        e.start_lifetime = constant(2);
        e.emission_rate = constant(static_cast<float>(particles) / 2.0f);
        System& sys = system_for(world);
        Budget b = budget_for("desktop");
        b.max_particles = std::max(b.max_particles, particles);
        sys.set_budget(b);
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        renderer::RenderSettings rs = renderer::preview_settings();
        std::unique_ptr<rg::Graph> graph;
        TargetKept target_kept;
        target_kept.dev = dev;
        r::TextureHandle& target = target_kept.texture;
        if (native) {
            graph = std::make_unique<rg::Graph>(*dev);
            graph->set_gpu_timing(rg::GpuTiming::On);
            r::TextureDesc td;
            td.width = rs.width; td.height = rs.height;
            td.format = scene_target_format(*dev);
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
            td.name = "vfx-bench-target";
            target = dev->create_texture(td);
        }
        double sim = 0, gpu = 0;
        std::uint32_t n = 0, gn = 0;
        std::int64_t c0 = 0;
        const std::uint32_t warm = 150;  // two lifetimes at 60 Hz: the emitter is full
        for (std::uint32_t f = 0; f < warm + frames; ++f) {
            sys.update(1.0f / 60.0f, 1);
            if (f == warm) c0 = collect_ns();
            if (f >= warm) { sim += static_cast<double>(sys.stats().simulate_ns); ++n; }
            if (native) {
                dev->begin_frame();
                graph->begin();
                const rg::TextureId id = graph->import_texture(target, r::ResourceState::Common, "vfx-bench-target");
                rn->render(world, *graph, id, rs);
                graph->export_resource(id, r::ResourceState::Common);
                if (!graph->compile()) { error = "the frame graph did not compile"; dev->end_frame(); return false; }
                graph->execute();
                dev->end_frame();
                if (f >= warm + 3) { gpu += vfx_gpu_ms(graph->frame_data()) * 1e6; ++gn; }
            }
        }
        const auto* data = world.get_read<ParticleData>(fx);
        const double alive = path == 0 && data != nullptr ? static_cast<double>(data->particles.size()) : static_cast<double>(particles);
        const double scale = 10000.0 / std::max(1.0, alive);
        if (path == 0) {
            out.cpu_simulate_ns = n > 0 ? sim / n * scale : 0;
            out.cpu_draw_ns = native && n > 0 ? static_cast<double>(collect_ns() - c0) / n * scale : 0;
            out.gpu_cpu_path_ns = gn > 0 ? gpu / gn * scale : 0;
        } else {
            out.gpu_ns = gn > 0 ? gpu / gn * per : 0;
        }
        if (native) { dev->wait_idle(); dev->destroy(target); target = {}; }
        release_system(world);
    }
    return true;
}

namespace {
bool add_lake(ecs::World& world) {
    // a lake of 10 m whose surface is at the effect's height: what the soft fade does at water
    const schema::Type* water = schema::find_type("Water");
    if (water == nullptr) { std::printf("this build has no Water component\n"); return false; }
    const ecs::Entity lake = world.create<scene::Transform>();
    world.get<scene::Transform>(lake)->position = {0, -0.5f, 0};
    (void)world.add(lake, water->hash);
    return true;
}

int cmd_effect_stage(std::span<const std::string_view> args) {
    const std::string sub(args[0]);
    const Args a = parse(args, 1);
    // an option the subcommand does not read is an error, never a silent no-op
    auto refuse = [&](std::initializer_list<std::string_view> known) {
        const std::string bad = a.unknown(known);
        if (!bad.empty()) std::printf("unknown option %s for vfx %s (jage vfx --help)\n", bad.c_str(), sub.c_str());
        return !bad.empty();
    };
    if (sub == "measure") {
        if (refuse({"frames", "at", "size", "speed", "scale", "water", "out", "profile"})) return 2;
        return measure(a, a.has("water") ? &add_lake : nullptr);
    }
    if (sub == "bench") {
        // jage vfx bench [--particles n] [--frames n] [--cpu]
        if (refuse({"particles", "frames", "cpu"})) return 2;
        const auto particles = static_cast<std::uint32_t>(std::strtoul(a.get("particles", "10000").c_str(), nullptr, 10));
        const auto frames = static_cast<std::uint32_t>(std::strtoul(a.get("frames", "120").c_str(), nullptr, 10));
        std::unique_ptr<r::Device> dev = a.has("cpu") ? nullptr : device("jage-vfx-bench");
        BenchReport b;
        std::string error;
        if (!bench(dev.get(), particles, frames, b, error)) { std::printf("%s\n", error.c_str()); return 1; }
        Object o;
        o.emplace_back("particles", Value(static_cast<std::int64_t>(b.particles)));
        o.emplace_back("cpu_simulate_us_per_10k", Value(b.cpu_simulate_ns / 1000));
        o.emplace_back("cpu_draw_us_per_10k", Value(b.cpu_draw_ns / 1000));
        o.emplace_back("gpu_expand_us_per_10k", Value(b.gpu_cpu_path_ns / 1000));
        o.emplace_back("gpu_path_us_per_10k", Value(b.gpu_ns / 1000));
        o.emplace_back("gpu_simulation", Value(b.gpu_simulation));
        o.emplace_back("backend", Value(dev ? std::string(r::backend_name(dev->capabilities().backend)) : std::string("none")));
        print(Value(std::move(o)));
        return 0;
    }
    if (sub == "decals") {
        // jage vfx decals [--count n] [--frames n] [--size WxH] [--profile name] [--off] [--cpu]
        if (refuse({"count", "frames", "size", "profile", "off", "cpu"})) return 2;
        DecalBenchOptions o;
        o.count = static_cast<std::uint32_t>(std::strtoul(a.get("count", "64").c_str(), nullptr, 10));
        o.frames = static_cast<std::uint32_t>(std::strtoul(a.get("frames", "120").c_str(), nullptr, 10));
        o.profile = a.get("profile");
        o.off = a.has("off");
        if (a.has("size")) { const std::string s = a.get("size"); const std::size_t x = s.find('x'); if (x != std::string::npos) { o.width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); o.height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
        std::unique_ptr<r::Device> dev = a.has("cpu") ? nullptr : device("jage-vfx-decals");
        DecalBenchReport rep;
        std::string error;
        if (!run_decal_bench(dev.get(), o, rep, error)) { std::printf("%s\n", error.c_str()); return 1; }
        Object out;
        out.emplace_back("count", Value(static_cast<std::int64_t>(o.count)));
        out.emplace_back("max_decals", Value(static_cast<std::int64_t>(rep.max_decals)));
        out.emplace_back("width", Value(static_cast<std::int64_t>(o.width)));
        out.emplace_back("height", Value(static_cast<std::int64_t>(o.height)));
        out.emplace_back("switch", Value(!o.off));
        out.emplace_back("hits_placed", Value(static_cast<std::int64_t>(rep.placed)));
        out.emplace_back("place_us_per_decal", Value(rep.place_us));
        out.emplace_back("queued", Value(static_cast<std::int64_t>(rep.queued)));
        out.emplace_back("drawn", Value(static_cast<std::int64_t>(rep.drawn)));
        out.emplace_back("pass", Value(rep.pass));
        out.emplace_back("feature_passes", Value(static_cast<std::int64_t>(rep.feature_passes)));
        out.emplace_back("age_us_per_frame", Value(rep.age_us));
        out.emplace_back("queue_us_per_frame", Value(rep.queue_us));
        out.emplace_back("prepare_us_per_frame", Value(rep.prepare_us));
        out.emplace_back("pass_gpu_ms", Value(rep.pass_gpu_ms));
        out.emplace_back("frame_gpu_ms", Value(rep.frame_gpu_ms));
        out.emplace_back("frame_wall_ms", Value(rep.frame_wall_ms));
        Object passes;
        for (const auto& [name, ms] : rep.passes) passes.emplace_back(name, Value(ms));
        out.emplace_back("passes", Value(std::move(passes)));
        out.emplace_back("backend", Value(dev ? std::string(r::backend_name(dev->capabilities().backend)) : std::string("none")));
        print(Value(std::move(out)));
        return 0;
    }
    if (sub == "scene") {
        // jage vfx scene [--frames n] [--size WxH] [--profile name] [--out png]
        if (refuse({"frames", "size", "profile", "out"})) return 2;
        SceneOptions so;
        so.frames = static_cast<std::uint32_t>(std::strtoul(a.get("frames", "180").c_str(), nullptr, 10));
        so.profile = a.get("profile");
        if (a.has("size")) { const std::string s = a.get("size"); const std::size_t x = s.find('x'); if (x != std::string::npos) { so.width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); so.height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
        std::unique_ptr<r::Device> dev = device("jage-vfx-scene");
        SceneReport rep;
        std::string error;
        if (!run_scene(dev.get(), so, rep, error)) { std::printf("%s\n", error.c_str()); return 1; }
        Object o;
        o.emplace_back("frames", Value(static_cast<std::int64_t>(rep.frames)));
        o.emplace_back("emitters", Value(static_cast<std::int64_t>(rep.emitters)));
        o.emplace_back("gpu_emitters", Value(static_cast<std::int64_t>(rep.gpu_emitters)));
        o.emplace_back("particles", Value(static_cast<std::int64_t>(rep.particles)));
        o.emplace_back("gpu_particles", Value(static_cast<std::int64_t>(rep.gpu_particles)));
        o.emplace_back("trail_points", Value(static_cast<std::int64_t>(rep.trail_points)));
        o.emplace_back("draws", Value(static_cast<std::int64_t>(rep.draws)));
        o.emplace_back("cpu_ms", Value(rep.cpu_ms));
        o.emplace_back("collect_ms", Value(rep.collect_ms));
        o.emplace_back("cpu_wall_ms", Value(rep.cpu_wall_ms));
        o.emplace_back("collect_wall_ms", Value(rep.collect_wall_ms));
        o.emplace_back("gpu_ms", Value(rep.gpu_ms));
        o.emplace_back("frame_gpu_ms", Value(rep.frame_gpu_ms));
        Object passes;
        for (const auto& [name, ms] : rep.passes) passes.emplace_back(name, Value(ms));
        o.emplace_back("passes", Value(std::move(passes)));
        o.emplace_back("budget", budget_to_json(rep.budget));
        o.emplace_back("within_budget", Value(rep.within_budget));
        o.emplace_back("gpu_simulation", Value(rep.gpu_simulation));
        o.emplace_back("gpu_compacts", Value(rep.gpu_compacts));
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rep.hash));
        o.emplace_back("hash", Value(std::string(hex)));
        if (a.has("out") && !rep.rgba.empty()) {
            assets::Image img;
            img.width = rep.width; img.height = rep.height; img.pixels = rep.rgba;
            if (!platform::write_file(a.get("out"), assets::encode_png(img))) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
            o.emplace_back("out", Value(a.get("out")));
        }
        print(Value(std::move(o)));
        return rep.within_budget ? 0 : 3;
    }
    return 2;
}

// the probe: the VFX test scene simulated (and drawn where a device exists) within the profile's budget, deterministic
bool probe_vfx() {
    if (!jobs::started()) jobs::start();
    std::unique_ptr<r::Device> dev = device("vfx-probe");
    SceneOptions o;
    o.frames = 90;
    o.width = 320;
    o.height = 180;
    SceneReport a, b;
    std::string error;
    if (!run_scene(dev.get(), o, a, error)) { core::emit(core::Severity::Error, "vfx", error); return false; }
    if (!run_scene(nullptr, o, b, error)) { core::emit(core::Severity::Error, "vfx", error); return false; }
    if (a.particles == 0 || a.emitters < 8) { core::emit(core::Severity::Error, "vfx", "the VFX test scene emitted nothing"); return false; }
    // a drawn run has other entity ids, so other seeds, and follows its camera: the undrawn run is compared with a second one
    const bool drawn = !a.rgba.empty();
    if (drawn && !run_scene(nullptr, o, a, error)) { core::emit(core::Severity::Error, "vfx", error); return false; }
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "vfx", "the VFX test scene is not deterministic"); return false; }
    return true;
}

}  // namespace
}  // namespace jage::vfx

JAGE_TEST_SCENE_PROBE("scene", "vfx", &jage::vfx::probe_vfx);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vfx", "measure", "<file|built-in> --water [--frames n] [--at frame] [--profile <row>] [--size WxH] [--speed s] [--scale k] [--out <png>]", &jage::vfx::cmd_effect_stage, {.flags = "water"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vfx", "bench", "[--particles n] [--frames n] [--cpu]", &jage::vfx::cmd_effect_stage});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vfx", "decals", "[--count n] [--frames n] [--size WxH] [--profile <name>] [--off] [--cpu]", &jage::vfx::cmd_effect_stage, {.values = "count", .flags = "off"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"vfx", "scene", "[--frames n] [--size WxH] [--profile <name>] [--out <png>]", &jage::vfx::cmd_effect_stage});
