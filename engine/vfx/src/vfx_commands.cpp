// Particle assets, simulation, graph benchmarks and previews.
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

namespace jage::vfx {
using core::json::Value;
namespace cli {
using core::json::Object;
namespace r = rhi;
namespace rg = rendergraph;

bool preview(renderer::Renderer& target, ecs::World& world, std::string& error) {
    if (const auto* stage = renderer::preview_stages.find("reference")) {
        renderer::PreviewEntities entities;
        return stage->build(target, world, entities, error);
    }
    renderer::link_renderer_components();
    scene::link_builtin_components();
    const auto camera = world.create<scene::Transform, renderer::Camera>();
    auto* transform = world.get<scene::Transform>(camera);
    transform->position = {0, 2.2f, 6.5f};
    transform->rotation = renderer::quat_from_euler_degrees(-14, 0, 0);
    auto* view = world.get<renderer::Camera>(camera);
    view->fov = 55;
    view->layers = 1;
    view->clear_color = {0.09f, 0.1f, 0.13f, 1};
    view->msaa = 4;
    world.advance_tick();
    return true;
}

assets::Image disc(std::uint32_t size, float hardness, float noise) {
    assets::Image img;
    img.width = img.height = size;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(size) - 0.5f, v = (static_cast<float>(y) + 0.5f) / static_cast<float>(size) - 0.5f;
            const float d = std::sqrt(u * u + v * v) * 2;
            float a = std::clamp((1 - d) / std::max(0.01f, 1 - hardness), 0.0f, 1.0f);
            a *= 1 - noise * 0.5f * (1 + noise3(u * 9, v * 9, 0, 7));
            std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * size + x) * 4];
            p[0] = p[1] = p[2] = 255;
            p[3] = static_cast<std::uint8_t>(std::clamp(a, 0.0f, 1.0f) * 255 + 0.5f);
        }
    return img;
}

// the scene's particle materials, bound under the id of their key
std::uint64_t particle_material(renderer::Renderer& rn, std::string_view key, renderer::BlendMode blend, bool soft, std::string_view texture) {
    static const std::map<std::string, assets::Image> images = {{"glow", disc(32, 0, 0)}, {"smoke", disc(64, 0.1f, 0.6f)}, {"spark", disc(16, 0.6f, 0)}};
    renderer::MaterialAsset m;
    m.shader = "ParticlesUnlit";
    m.particle.surface = renderer::SurfaceType::Transparent;
    m.particle.blend = blend;
    m.particle.preserve_specular = false;
    m.particle.cull = renderer::RenderFace::Both;
    m.particle.soft_particles = soft;
    m.particle.soft_particles_far = 0.6f;
    m.particle.flipbook_blending = true;
    m.textures["_BaseMap"] = std::string(texture);
    const renderer::MaterialTextureLoader load = [](const std::string& ref, assets::Image& out) { const auto it = images.find(ref); if (it == images.end()) return false; out = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t index = renderer::add_material_asset(rn.materials(), rn.textures(), key, m, load, issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", std::string(key) + ": " + i);
    const std::uint64_t id = core::fnv1a64(key);
    rn.bind_material(id, index);
    return id;
}

ecs::Entity place(ecs::World& w, const ParticleAsset& asset, const schema::Vec3& at, float scale, std::uint64_t material) {
    std::vector<std::string> issues;
    const ecs::Entity root = w.create<scene::Transform>();
    w.get<scene::Transform>(root)->position = at;
    w.get<scene::Transform>(root)->scale = {scale, scale, scale};
    const ecs::Entity fx = instantiate_asset(w, asset, root, issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", i);
    std::vector<ecs::Entity> all{fx};
    for (std::size_t i = 0; i < all.size(); ++i)
        for (const schema::EntityRef c : ecs::children_of(w, all[i])) all.push_back(ecs::Entity::from_id(c.id));
    for (const ecs::Entity e : all) if (auto* rd = w.get<ParticleRenderer>(e)) { if (rd->material.id == 0) rd->material.id = material; }
    return fx;
}

r::Format scene_target_format(const r::Device& dev) noexcept {
    return dev.capabilities().hdr_targets && dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)
        ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
}

}  // namespace cli

std::uint64_t state_hash(const ecs::World& world) {
    std::uint64_t h = core::fnv1a64("vfx");
    auto mix = [&h](const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ull; } };
    auto mix_count = [&mix](std::size_t n) { const std::uint64_t c = n; mix(&c, sizeof c); };
    static_assert(sizeof(Particle) == 27 * 4, "a new Particle field joins mix_particle");
    auto mix_particle = [&mix](const Particle& p) {
        mix(&p.position, sizeof p.position); mix(&p.velocity, sizeof p.velocity); mix(&p.animated_velocity, sizeof p.animated_velocity);
        mix(&p.rotation, sizeof p.rotation); mix(&p.angular_velocity, sizeof p.angular_velocity); mix(&p.size_axes, sizeof p.size_axes);
        mix(&p.size, sizeof p.size); mix(&p.lifetime, sizeof p.lifetime); mix(&p.remaining, sizeof p.remaining);
        mix(&p.color, sizeof p.color); mix(&p.seed, sizeof p.seed); mix(&p.id, sizeof p.id);
    };
    auto mix_point = [&mix](const TrailPoint& p) { mix(&p.position, sizeof p.position); mix(&p.time, sizeof p.time); mix(&p.particle, sizeof p.particle); mix(&p.width, sizeof p.width); mix(&p.color, sizeof p.color); };
    ecs::World& w = const_cast<ecs::World&>(world);
    auto sorted = [&w](ecs::TypeId type) {
        std::vector<ecs::Entity> list;
        ecs::Query q(w, ecs::QueryDesc{{type}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) list.push_back(v.entities()[r]);
        std::sort(list.begin(), list.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
        return list;
    };
    const std::vector<ecs::Entity> emitters = sorted(ecs::type_id<ParticleEmitter>()), renderers = sorted(ecs::type_id<TrailRenderer>());
    mix_count(emitters.size());
    mix_count(renderers.size());
    for (const ecs::Entity e : emitters) {
        if (const auto* d = world.get_read<ParticleData>(e)) { mix_count(d->particles.size()); for (const Particle& p : d->particles) mix_particle(p); }
        if (const auto* s = world.get_read<ParticleState>(e)) {
            mix(&s->time, sizeof s->time); mix(&s->elapsed, sizeof s->elapsed); mix(&s->delay, sizeof s->delay);
            mix(&s->emit_carry, sizeof s->emit_carry); mix(&s->distance_carry, sizeof s->distance_carry); mix(&s->last_position, sizeof s->last_position);
            mix(&s->serial, sizeof s->serial); mix(&s->loops, sizeof s->loops); mix(&s->seed, sizeof s->seed);
            const std::uint8_t flags[4] = {s->emitting, s->playing, s->finished, s->paused};
            mix(flags, sizeof flags);
            mix_count(s->burst_cycles.size());
            for (const std::uint32_t c : s->burst_cycles) mix(&c, sizeof c);
        }
        if (const auto* t = world.get_read<ParticleTrailData>(e)) { mix_count(t->points.size()); for (const TrailPoint& p : t->points) mix_point(p); }
    }
    for (const ecs::Entity e : renderers) {
        const TrailRenderer& t = *world.get_read<TrailRenderer>(e);
        mix(&t.clock, sizeof t.clock);
        mix_count(t.points.size());
        for (const TrailPoint& p : t.points) mix_point(p);
    }
    return h;
}

std::uint32_t preview_image(const ecs::World& world, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba) {
    struct Dot { schema::Vec3 p; float r; schema::Color c; };
    std::vector<Dot> dots;
    ecs::World& w = const_cast<ecs::World&>(world);
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ParticleEmitter>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            const ecs::Entity e = v.entities()[row];
            const Modules m = Modules::of(world, e);
            const auto* data = world.get_read<ParticleData>(e);
            const auto* st = world.get_read<ParticleState>(e);
            if (m.main == nullptr || data == nullptr || st == nullptr) continue;
            Frame f;
            f.emitter = scene::world_matrix(world, e);
            f.custom = f.emitter;
            if (const auto* t = world.get_read<scene::Transform>(e)) f.local_scale = t->scale;
            const scene::Mat4 to_world = simulation_to_world(*m.main, f);
            const float ss = size_scale(*m.main, f);
            for (const Particle& p : data->particles) {
                const ParticleLook l = look(m, *st, p, to_world, ss);
                dots.push_back(Dot{l.position, std::fabs(l.size.x) * 0.5f, l.color});
            }
            if (const auto* td = world.get_read<ParticleTrailData>(e))
                for (const TrailPoint& tp : td->points) dots.push_back(Dot{m.main->simulation_space == ParticleSpace::World ? tp.position : to_world.transform_point(tp.position), tp.width * ss * 0.25f, tp.color});
        }
    rgba.assign(static_cast<std::size_t>(width) * height * 4, 0);
    for (std::size_t i = 0; i < rgba.size(); i += 4) { rgba[i] = 24; rgba[i + 1] = 26; rgba[i + 2] = 30; rgba[i + 3] = 255; }
    if (dots.empty() || width == 0 || height == 0) return 0;
    // an orthographic view from +z framing the particles
    float lo_x = 1e30f, hi_x = -1e30f, lo_y = 1e30f, hi_y = -1e30f;
    for (const Dot& d : dots) { lo_x = std::min(lo_x, d.p.x - d.r); hi_x = std::max(hi_x, d.p.x + d.r); lo_y = std::min(lo_y, d.p.y - d.r); hi_y = std::max(hi_y, d.p.y + d.r); }
    const float span = std::max({hi_x - lo_x, (hi_y - lo_y) * static_cast<float>(width) / static_cast<float>(height), 0.01f}) * 1.1f;
    const float scale = static_cast<float>(width) / span, cx = (lo_x + hi_x) / 2, cy = (lo_y + hi_y) / 2;
    std::stable_sort(dots.begin(), dots.end(), [](const Dot& a, const Dot& b) { return a.p.z < b.p.z; });
    for (const Dot& d : dots) {
        const float px = (d.p.x - cx) * scale + static_cast<float>(width) / 2, py = static_cast<float>(height) / 2 - (d.p.y - cy) * scale, pr = std::max(1.0f, d.r * scale);
        const int x0 = std::max(0, static_cast<int>(px - pr)), x1 = std::min(static_cast<int>(width) - 1, static_cast<int>(px + pr));
        const int y0 = std::max(0, static_cast<int>(py - pr)), y1 = std::min(static_cast<int>(height) - 1, static_cast<int>(py + pr));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float dx = (static_cast<float>(x) + 0.5f - px) / pr, dy = (static_cast<float>(y) + 0.5f - py) / pr, d2 = dx * dx + dy * dy;
                if (d2 >= 1) continue;
                const float a = std::clamp(d.c.a, 0.0f, 1.0f) * (1 - d2);
                std::uint8_t* o = &rgba[(static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * 4];
                const float c[3] = {d.c.r, d.c.g, d.c.b};
                for (int k = 0; k < 3; ++k) o[k] = static_cast<std::uint8_t>(std::clamp(static_cast<float>(o[k]) * (1 - a) + std::clamp(c[k], 0.0f, 1.0f) * 255 * a, 0.0f, 255.0f));
            }
    }
    return static_cast<std::uint32_t>(dots.size());
}

ParticleAsset asset_from_document_nodes(std::string_view name, const std::vector<std::string>& ids, const std::vector<std::int32_t>& parents, const std::vector<Value>& components) {
    ParticleAsset a;
    a.name = std::string(name);
    auto node_ref = [&](Value& v) {
        if (v.type() != core::json::Type::String) return;
        const auto it = std::find(ids.begin(), ids.end(), v.as_string());
        v = Value(it == ids.end() ? std::string() : "node:" + std::to_string(it - ids.begin()));
    };
    for (std::size_t i = 0; i < components.size(); ++i) {
        ParticleAsset::Node n;
        n.name = i == 0 ? std::string(name) : "emitter " + std::to_string(i);
        n.parent = i < parents.size() ? parents[i] : -1;
        Value comps = components[i];
        if (comps.type() == core::json::Type::Object) {
            if (Value* e = comps.find("ParticleEmitter")) if (Value* cs = e->find("custom_space")) node_ref(*cs);
            if (Value* c = comps.find("ParticleCollision")) if (Value* pl = c->find("planes"); pl != nullptr && pl->type() == core::json::Type::Array) for (Value& p : pl->as_array()) node_ref(p);
            if (Value* s = comps.find("ParticleSubEmitters")) if (Value* list = s->find("emitters"); list != nullptr && list->type() == core::json::Type::Array) for (Value& se : list->as_array()) if (Value* em = se.find("emitter")) node_ref(*em);
        }
        n.components = std::move(comps);
        a.nodes.push_back(std::move(n));
    }
    return a;
}

namespace cli {
Args parse(std::span<const std::string_view> args, std::size_t first) {
    Args a;
    for (std::size_t i = first; i < args.size(); ++i) {
        const std::string s(args[i]);
        if (s.starts_with("--")) {
            const bool value = i + 1 < args.size() && !std::string_view(args[i + 1]).starts_with("--") && core::find_command("vfx")->options.kind(s) != core::OptionKind::Flag;
            a.opts[s.substr(2)] = value ? std::string(args[++i]) : std::string("1");
        } else {
            a.positional.push_back(s);
        }
    }
    return a;
}

// an asset by file or a built-in effect's name
bool load_effect(const std::string& source, ParticleAsset& out, std::string& error) {
    if (builtin_effect(source, out)) return true;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(source, bytes)) { error = "no built-in effect and no file " + source; return false; }
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, pe)) { error = source + ": not JSON"; return false; }
    std::vector<std::string> issues;
    if (!asset_from_json(v, out, issues)) { error = source + ": " + (issues.empty() ? std::string("invalid") : issues.front()); return false; }
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "vfx", i);
    return true;
}

std::unique_ptr<r::Device> device(const char* name) {
    r::DeviceDesc dd;
    dd.name = name;
    return r::create_device(dd);
}

void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

// an image against the same view without the effect: what the particles cover and how steep their edges are, in 8-bit levels
struct PixelStats { double coverage = 0, mean = 0, hard = 0; std::uint32_t peak = 0, edge_p50 = 0, edge_p95 = 0, edge_max = 0, rim_p50 = 0, rim_p95 = 0; };
PixelStats pixel_stats(const std::vector<std::uint8_t>& image, const std::vector<std::uint8_t>& base, std::uint32_t w, std::uint32_t h) {
    PixelStats s;
    const std::size_t n = static_cast<std::size_t>(w) * h;
    if (n == 0 || image.size() < n * 4 || base.size() < n * 4) return s;
    std::vector<int> d(n);
    for (std::size_t i = 0; i < n; ++i) for (std::size_t c = 0; c < 3; ++c) d[i] = std::max(d[i], std::abs(static_cast<int>(image[i * 4 + c]) - static_cast<int>(base[i * 4 + c])));
    std::array<std::uint64_t, 256> steps{}, rims{};  // rims: the levels of covered pixels beside an uncovered one
    std::uint64_t covered = 0, sum = 0, hard = 0, rim = 0;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            const int v = d[i];
            if (v <= 2) continue;
            int g = 0;
            if (x > 0) g = std::max(g, std::abs(v - d[i - 1]));
            if (x + 1 < w) g = std::max(g, std::abs(v - d[i + 1]));
            if (y > 0) g = std::max(g, std::abs(v - d[i - w]));
            if (y + 1 < h) g = std::max(g, std::abs(v - d[i + w]));
            ++covered; sum += static_cast<std::uint64_t>(v); ++steps[static_cast<std::size_t>(g)];
            if ((x > 0 && d[i - 1] <= 2) || (x + 1 < w && d[i + 1] <= 2) || (y > 0 && d[i - w] <= 2) || (y + 1 < h && d[i + w] <= 2)) { ++rims[static_cast<std::size_t>(std::min(v, 255))]; ++rim; }
            if (g >= 48) ++hard;
            s.peak = std::max(s.peak, static_cast<std::uint32_t>(v));
        }
    if (covered == 0) return s;
    s.coverage = static_cast<double>(covered) / static_cast<double>(n);
    s.mean = static_cast<double>(sum) / static_cast<double>(covered);
    s.hard = static_cast<double>(hard) / static_cast<double>(covered);
    std::uint64_t run = 0;
    bool half = false, most = false;
    for (std::uint32_t g = 0; g < 256; ++g) {
        run += steps[g];
        if (!half && run * 2 >= covered) { s.edge_p50 = g; half = true; }
        if (!most && run * 100 >= covered * 95) { s.edge_p95 = g; most = true; }
        if (steps[g] != 0) s.edge_max = g;
    }
    run = 0; half = false; most = false;
    for (std::uint32_t v = 0; v < 256 && rim > 0; ++v) {
        run += rims[v];
        if (!half && run * 2 >= rim) { s.rim_p50 = v; half = true; }
        if (!most && run * 100 >= rim * 95) { s.rim_p95 = v; most = true; }
    }
    return s;
}

// one effect alone in the renderer's test scene with the materials its renderers name: particles, draws, GPU time, pixels and arcs
int measure(const Args& a, bool (*stage)(ecs::World&)) {
    if (a.positional.empty()) { std::printf("usage: jage vfx measure <file.vfxgraph.json|file.particles.json|built-in> [--frames n] [--at frame] [--profile <row>] [--size WxH] [--speed s] [--scale k] [--out <png>]\n"); return 2; }
    ParticleAsset asset;
    std::string error;
    const auto row = a.get("profile", "desktop");
    if (row != "desktop" && row != "low" && row != "mobile" && row != "web") {
        std::printf("--profile takes desktop, low, mobile or web\n");
        return 2;
    }
    const bool effect_graph = a.positional[0].ends_with(".vfxgraph.json");
    std::shared_ptr<const BoundGraph> bound;
    struct Binding { std::uint64_t id = 0; ~Binding() { if (id) unbind_graph(id); } } binding;
    if (effect_graph) {
        if (a.has("speed") || a.has("scale")) { std::printf("impact bursts need a particle emitter\n"); return 2; }
        binding.id = UINT64_MAX;
        while (bound_graph(binding.id)) --binding.id;
    } else if (!load_effect(a.positional[0], asset, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::unique_ptr<r::Device> dev = device("jage-vfx-measure");
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("no native backend\n"); return 1; }
    renderer::Renderer rn(*dev);
    if (!rn.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    ecs::World world;
    if (effect_graph) {
        link_vfx_components();
        bound = bind_measure_graph(rn, binding.id, a.positional[0], error);
        if (!bound) { std::printf("%s\n", error.c_str()); return 1; }
        asset.name = bound->graph.name;
    }
    if (!preview(rn, world, error)) { std::printf("%s\n", error.c_str()); return 1; }
    renderer::RenderSettings rs = renderer::preview_settings();
    if (a.has("size")) { const std::string s = a.get("size"); const std::size_t x = s.find('x'); if (x != std::string::npos) { rs.width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); rs.height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
    if (stage && !stage(world)) return 1;
    const auto frames = static_cast<std::uint32_t>(std::strtoul(a.get("frames", "120").c_str(), nullptr, 10));
    const std::uint32_t at = a.has("at") ? static_cast<std::uint32_t>(std::strtoul(a.get("at").c_str(), nullptr, 10)) : frames / 3;
    if (at >= frames || !rs.width || !rs.height) { std::printf("expected a nonempty frame size and --at below --frames\n"); return 2; }
    rg::Graph graph(*dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    r::TextureDesc td;
    td.width = rs.width; td.height = rs.height;
    td.format = scene_target_format(*dev);
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "vfx-measure-target";
    const r::TextureHandle target = dev->create_texture(td);
    System& sys = system_for(world);
    if (effect_graph) sys.set_gpu(gpu_simulates(rn));
    if (a.has("profile")) sys.set_budget(budget_for(row));
    scene::TransformSystem transforms;
    struct Gpu { double frame = 0, vfx = 0; std::uint32_t n = 0; std::map<std::string, double> passes; };
    const float dt = 1.0f / 60;
    auto frame = [&](Gpu* into) {
        (void)transforms.update(world);
        sys.update(dt, 1);
        dev->begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "vfx-measure-target");
        rn.render(world, graph, id, rs);
        graph.export_resource(id, r::ResourceState::Common);
        const bool ok = graph.compile();
        if (ok) graph.execute();
        dev->end_frame();
        if (ok && into != nullptr) {
            for (const rg::PassStats& p : graph.frame_data().passes) {
                into->frame += static_cast<double>(p.gpu_ns) / 1e6;
                into->passes[std::string(p.name)] += static_cast<double>(p.gpu_ns) / 1e6;
                if (p.name.starts_with("vfx-")) into->vfx += static_cast<double>(p.gpu_ns) / 1e6;
            }
            ++into->n;
        }
        return ok;
    };
    // the scene alone: its GPU time and its image
    Gpu base;
    for (std::uint32_t f = 0; f < 40; ++f) if (!frame(f >= 20 ? &base : nullptr)) { std::printf("the frame graph did not compile\n"); return 1; }
    dev->wait_idle();
    std::vector<std::uint8_t> before, shot;
    if (!rn.render_to_image(world, rs, before, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const ecs::Entity root = effect_graph ? world.create<scene::Transform, ParticleGraph>() : place(world, asset, {0, 0.5f, 0}, 1, 0);
    if (effect_graph) {
        world.get<scene::Transform>(root)->position = {0, 0.5f, 0};
        auto& fx = *world.get<ParticleGraph>(root);
        fx.asset.id = binding.id;
        fx.seed = 1;
        fx.auto_random_seed = false;
    }
    double mean_layers = 0;
    std::uint64_t covered = 0;
    std::vector<ecs::Entity> emitters;
    if (!effect_graph) emitters.push_back(root);
    for (std::size_t i = 0; i < emitters.size(); ++i)
        for (const schema::EntityRef c : ecs::children_of(world, emitters[i])) emitters.push_back(ecs::Entity::from_id(c.id));
    struct Arc { std::string name; std::uint32_t peak = 0; float vy_start = 0, vy_end = 0, h_max = 0, h_end = 0, t_apex = 0, h_mean_max = -1e30f; bool seen = false; };
    std::vector<Arc> arcs(emitters.size());
    Gpu with;
    std::uint32_t peak = 0, draws = 0, renderer_draws = 0, transparent_draws = 0;
    // an impact instead of the effect's own start: its bursts scaled by --speed and --scale
    const bool impact = a.has("speed") || a.has("scale");
    if (impact) {
        for (const ecs::Entity e : emitters) if (auto* m = world.get<ParticleEmitter>(e)) m->play_on_awake = false;
        (void)transforms.update(world);
        (void)sys.burst(root, static_cast<float>(std::strtod(a.get("speed", "1").c_str(), nullptr)), static_cast<float>(std::strtod(a.get("scale", "1").c_str(), nullptr)));
    }
    // the GPU time counts from the 30th frame with particles (pipelines and targets are made by then); an effect that ended plays again
    std::uint32_t alive_frames = 0;
    // CPU and GPU particles alike
    const auto alive = [&] { return effect_graph ? sys.stats().graph_particles : sys.stats().particles + sys.stats().gpu_particles; };
    for (std::uint32_t f = 0; f < frames; ++f) {
        if (alive() > 0) ++alive_frames;
        else if (alive_frames > 0 && !impact) sys.play(root, true);
        else if (alive_frames > 0) (void)sys.burst(root, static_cast<float>(std::strtod(a.get("speed", "1").c_str(), nullptr)), static_cast<float>(std::strtod(a.get("scale", "1").c_str(), nullptr)));
        if (!frame(alive_frames > 30 && alive() > 0 ? &with : nullptr)) { std::printf("the frame graph did not compile\n"); return 1; }
        if (alive() >= peak && alive() > 0) { peak = alive(); draws = rn.procedural_draws(); renderer_draws = rn.stats().draws; transparent_draws = rn.stats().transparent_draws; }
        for (std::size_t i = 0; i < emitters.size(); ++i) {
            const Modules m = Modules::of(world, emitters[i]);
            const auto* data = world.get_read<ParticleData>(emitters[i]);
            if (m.main == nullptr || data == nullptr || data->particles.empty()) continue;
            const Frame fr = sys.frame_of(emitters[i], 0);
            const scene::Mat4 to_world = simulation_to_world(*m.main, fr);
            float vy = 0, hy = 0, top = -1e30f;
            for (const Particle& p : data->particles) {
                const float y = to_world.transform_point(p.position).y - fr.emitter.m[13];
                vy += transform_vector(to_world, p.velocity + p.animated_velocity).y; hy += y; top = std::max(top, y);
            }
            const auto count = static_cast<float>(data->particles.size());
            Arc& arc = arcs[i];
            if (!arc.seen) { arc.vy_start = vy / count; arc.seen = true; }
            arc.vy_end = vy / count; arc.h_end = hy / count;
            arc.h_max = std::max(arc.h_max, top);
            if (hy / count > arc.h_mean_max) { arc.h_mean_max = hy / count; arc.t_apex = static_cast<float>(f + 1) * dt; }
            arc.peak = std::max(arc.peak, static_cast<std::uint32_t>(data->particles.size()));
        }
        if (f == at) {
            dev->wait_idle();
            if (!rn.render_to_image(world, rs, shot, error)) { std::printf("%s\n", error.c_str()); return 1; }
            auto layers = rs;
            layers.debug_view = renderer::kOverdrawDebugView;
            layers.procedural_overdraw = true;
            layers.post = false;
            layers.scene_hdr = true;
            layers.msaa = 1;
            std::vector<float> overdraw;
            if (!rn.render_to_float(world, layers, overdraw, error)) { std::printf("%s\n", error.c_str()); return 1; }
            // fsOverdraw adds one to alpha over a clear alpha of one.
            for (std::size_t i = 3; i < overdraw.size(); i += 4) {
                if (overdraw[i] <= 1) continue;
                mean_layers += static_cast<double>(overdraw[i]) - 1;
                ++covered;
            }
            if (covered) mean_layers /= static_cast<double>(covered);
        }
    }
    const PixelStats px = pixel_stats(shot, before, rs.width, rs.height);
    Object o;
    o.emplace_back("effect", Value(asset.name));
    o.emplace_back("budget_row", Value(sys.budget().row));
    o.emplace_back("size", Value(std::to_string(rs.width) + "x" + std::to_string(rs.height)));
    o.emplace_back("backend", Value(std::string(r::backend_name(dev->capabilities().backend))));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(frames)));
    o.emplace_back("emitters", Value(static_cast<std::int64_t>(emitters.size())));
    if (bound) o.emplace_back("systems", Value(static_cast<std::int64_t>(bound->program.systems.size())));
    o.emplace_back("peak_particles", Value(static_cast<std::int64_t>(peak)));
    o.emplace_back("particle_draws", Value(static_cast<std::int64_t>(draws)));
    o.emplace_back("renderer_draws", Value(static_cast<std::int64_t>(renderer_draws)));
    o.emplace_back("transparent_draws", Value(static_cast<std::int64_t>(transparent_draws)));
    const double base_ms = base.n > 0 ? base.frame / base.n : 0, with_ms = with.n > 0 ? with.frame / with.n : 0;
    Object gpu;
    gpu.emplace_back("scene_ms", Value(base_ms));
    gpu.emplace_back("with_effect_ms", Value(with_ms));
    gpu.emplace_back("added_ms", Value(with.n > 0 ? with_ms - base_ms : 0.0));
    gpu.emplace_back("vfx_passes_ms", Value(with.n > 0 ? with.vfx / with.n : 0.0));
    gpu.emplace_back("frames_measured", Value(static_cast<std::int64_t>(with.n)));
    Object passes;  // per pass: the scene alone, then with the effect
    for (const auto& [name, ms] : with.passes) {
        const auto b = base.passes.find(name);
        const double alone = b != base.passes.end() && base.n > 0 ? b->second / base.n : 0, now = with.n > 0 ? ms / with.n : 0;
        if (alone >= 0.01 || now >= 0.01) passes.emplace_back(name, Value(core::json::Array{Value(alone), Value(now)}));
    }
    gpu.emplace_back("passes", Value(std::move(passes)));
    o.emplace_back("gpu", Value(std::move(gpu)));
    Object pixels;
    pixels.emplace_back("frame", Value(static_cast<std::int64_t>(at)));
    pixels.emplace_back("layers", Value(mean_layers));
    pixels.emplace_back("covered_pixels", Value(static_cast<std::int64_t>(covered)));
    pixels.emplace_back("coverage", Value(px.coverage));
    pixels.emplace_back("mean_level", Value(px.mean));
    pixels.emplace_back("peak_level", Value(static_cast<std::int64_t>(px.peak)));
    pixels.emplace_back("edge_p50", Value(static_cast<std::int64_t>(px.edge_p50)));
    pixels.emplace_back("edge_p95", Value(static_cast<std::int64_t>(px.edge_p95)));
    pixels.emplace_back("edge_max", Value(static_cast<std::int64_t>(px.edge_max)));
    pixels.emplace_back("hard_share", Value(px.hard));
    pixels.emplace_back("rim_p50", Value(static_cast<std::int64_t>(px.rim_p50)));
    pixels.emplace_back("rim_p95", Value(static_cast<std::int64_t>(px.rim_p95)));
    o.emplace_back("pixels", Value(std::move(pixels)));
    core::json::Array list;
    for (std::size_t i = 0; i < emitters.size(); ++i) {
        const Arc& arc = arcs[i];
        if (!arc.seen) continue;
        Object e;
        const auto* en = world.get_read<scene::EntityName>(emitters[i]);
        e.emplace_back("emitter", Value(en != nullptr ? std::string(schema::intern_text(en->name)) : std::string()));
        e.emplace_back("peak", Value(static_cast<std::int64_t>(arc.peak)));
        e.emplace_back("vy_start", Value(static_cast<double>(arc.vy_start)));
        e.emplace_back("vy_end", Value(static_cast<double>(arc.vy_end)));
        e.emplace_back("h_max", Value(static_cast<double>(arc.h_max)));
        e.emplace_back("h_end", Value(static_cast<double>(arc.h_end)));
        e.emplace_back("t_apex", Value(static_cast<double>(arc.t_apex)));
        list.emplace_back(std::move(e));
    }
    o.emplace_back("arcs", Value(std::move(list)));
    if (a.has("out") && !shot.empty()) {
        assets::Image img;
        img.width = rs.width; img.height = rs.height; img.pixels = shot;
        if (!platform::write_file(a.get("out"), assets::encode_png(img))) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
        o.emplace_back("out", Value(a.get("out")));
    }
    print(Value(std::move(o)));
    dev->wait_idle();
    dev->destroy(target);
    release_system(world);
    return 0;
}

int cmd_vfx(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("vfx")).c_str(), stdout); return 2; }
    const std::string sub(args[0]);
    const Args a = parse(args, 1);
    // an option the subcommand does not read is an error, never a silent no-op
    auto refuse = [&](std::initializer_list<std::string_view> known) {
        const std::string bad = a.unknown(known);
        if (!bad.empty()) std::printf("unknown option %s for vfx %s (jage vfx --help)\n", bad.c_str(), sub.c_str());
        return !bad.empty();
    };
    link_vfx_components();
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    if (const auto part = core::command_part("vfx", args); part && !(sub == "bench" && a.has("graph"))) return part(args);
    if (sub == "effects") {
        if (refuse({"json"})) return 2;
        core::json::Array list;
        for (const std::string& e : builtin_effects()) list.emplace_back(e);
        if (a.has("json")) print(Value(std::move(list)));
        else for (const std::string& e : builtin_effects()) std::printf("%s\n", e.c_str());
        return 0;
    }
    if (sub == "budget") {
        if (refuse({"profile"})) return 2;
        const std::string profile = a.get("profile", shaders::default_profile());
        print(budget_to_json(budget_for(profile)));
        return 0;
    }
    if (sub == "new") {
        // jage vfx new <name> --effect <built-in> --out <file>
        if (refuse({"effect", "out"})) return 2;
        if (a.positional.empty() || !a.has("out")) { std::printf("usage: jage vfx new <name> [--effect <built-in>] --out <file.particles.json>\n"); return 2; }
        ParticleAsset asset;
        if (!builtin_effect(a.get("effect", "smoke"), asset)) { std::printf("no built-in effect %s\n", a.get("effect").c_str()); return 1; }
        asset.name = a.positional[0];
        if (!asset.nodes.empty()) asset.nodes[0].name = asset.name;
        const std::string text = core::json::write(asset_to_json(asset)) + "\n";
        if (!platform::write_file(a.get("out"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
        std::printf("wrote %s\n", a.get("out").c_str());
        return 0;
    }
    if (sub == "validate" || sub == "simulate") {
        // jage vfx simulate <file|built-in> [--seconds s] [--dt d] [--seed n] [--json]
        if (sub == "simulate" ? refuse({"seconds", "dt", "seed", "json"}) : refuse({"seed", "json"})) return 2;
        if (a.positional.empty()) { std::printf("usage: jage vfx %s <file.particles.json|built-in> [--seconds s] [--dt d] [--seed n] [--json]\n", sub.c_str()); return 2; }
        ParticleAsset asset;
        std::string error;
        if (!load_effect(a.positional[0], asset, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ecs::World world;
        std::vector<std::string> issues;
        const ecs::Entity root = instantiate_asset(world, asset, ecs::kNullEntity, issues);
        if (a.has("seed"))
            for (ecs::Entity e : std::vector<ecs::Entity>{root}) if (auto* m = world.get<ParticleEmitter>(e)) { m->auto_random_seed = false; m->seed = static_cast<std::uint32_t>(std::strtoul(a.get("seed").c_str(), nullptr, 10)); }
        Object o;
        o.emplace_back("name", Value(asset.name));
        o.emplace_back("emitters", Value(static_cast<std::int64_t>(asset.nodes.size())));
        core::json::Array iss;
        for (const std::string& i : issues) iss.emplace_back(i);
        o.emplace_back("issues", Value(std::move(iss)));
        if (sub == "simulate") {
            System& sys = system_for(world);
            const float dt = static_cast<float>(std::strtod(a.get("dt", "0.0166667").c_str(), nullptr)), seconds = static_cast<float>(std::strtod(a.get("seconds", "2").c_str(), nullptr));
            scene::TransformSystem transforms;
            std::uint32_t peak = 0, frames = 0;
            for (float t = 0; t < seconds; t += dt, ++frames) { (void)transforms.update(world); sys.update(dt, 1); peak = std::max(peak, sys.stats().particles); }
            o.emplace_back("frames", Value(static_cast<std::int64_t>(frames)));
            o.emplace_back("particles", Value(static_cast<std::int64_t>(sys.stats().particles)));
            o.emplace_back("peak", Value(static_cast<std::int64_t>(peak)));
            o.emplace_back("trail_points", Value(static_cast<std::int64_t>(sys.stats().trail_points)));
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(state_hash(world)));
            o.emplace_back("hash", Value(std::string(hex)));
            release_system(world);
        }
        if (a.has("json")) print(Value(std::move(o)));
        else std::printf("%s\n", core::json::write(Value(std::move(o))).c_str());
        return issues.empty() || sub == "simulate" ? 0 : 1;
    }
    if (sub == "render") {
        // jage vfx render <file|built-in> --out <png> [--seconds s] [--size WxH]
        if (refuse({"out", "seconds", "size"})) return 2;
        if (a.positional.empty() || !a.has("out")) { std::printf("usage: jage vfx render <file.particles.json|built-in> --out <png> [--seconds s] [--size WxH]\n"); return 2; }
        ParticleAsset asset;
        std::string error;
        if (!load_effect(a.positional[0], asset, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::unique_ptr<r::Device> dev = device("jage-vfx-render");
        if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("no native backend\n"); return 1; }
        renderer::Renderer rn(*dev);
        if (!rn.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
        ecs::World world;
        if (!preview(rn, world, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::uint64_t mat = particle_material(rn, "vfx/preview", renderer::BlendMode::Alpha, true, "smoke");
        (void)place(world, asset, {0, 0.5f, 0}, 1, mat);
        System& sys = system_for(world);
        scene::TransformSystem transforms;
        const float seconds = static_cast<float>(std::strtod(a.get("seconds", "1.5").c_str(), nullptr));
        for (float t = 0; t < seconds; t += 1.0f / 60) { (void)transforms.update(world); sys.update(1.0f / 60, 1); }
        renderer::RenderSettings rs = renderer::preview_settings();
        rs.requires_depth_texture = true;
        if (a.has("size")) { const std::string s = a.get("size"); const std::size_t x = s.find('x'); if (x != std::string::npos) { rs.width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); rs.height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
        std::vector<std::uint8_t> px;
        if (!rn.render_to_image(world, rs, px, error)) { std::printf("%s\n", error.c_str()); return 1; }
        assets::Image img;
        img.width = rs.width; img.height = rs.height; img.pixels = std::move(px);
        if (!platform::write_file(a.get("out"), assets::encode_png(img))) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
        Object o;
        o.emplace_back("out", Value(a.get("out")));
        o.emplace_back("particles", Value(static_cast<std::int64_t>(sys.stats().particles)));
        o.emplace_back("draws", Value(static_cast<std::int64_t>(rn.procedural_draws())));
        print(Value(std::move(o)));
        release_system(world);
        return 0;
    }
    if (sub == "measure") {
        if (refuse({"frames", "at", "size", "speed", "scale", "out", "profile"})) return 2;
        return measure(a);
    }
    if (sub == "bench") {
        // jage vfx bench --graph <file> [--particles n] [--frames n] [--cpu]
        if (refuse({"particles", "frames", "cpu", "graph"})) return 2;
        const auto particles = static_cast<std::uint32_t>(std::strtoul(a.get("particles", "10000").c_str(), nullptr, 10));
        const auto frames = static_cast<std::uint32_t>(std::strtoul(a.get("frames", "120").c_str(), nullptr, 10));
        if (a.has("graph")) {
            // the CPU form of a VFX graph (manual 49, "The CPU form"): every system at --particles
            std::string text, error;
            graph::Graph g;
            if (!platform::read_text(a.get("graph"), text)) { std::printf("cannot read %s\n", a.get("graph").c_str()); return 1; }
            if (!graph::read_graph(text, g, error)) { std::printf("%s\n", error.c_str()); return 1; }
            graph::GraphBenchReport gb;
            if (!graph::bench_cpu(g, particles, frames, gb, error)) { std::printf("%s\n", error.c_str()); return 1; }
            Object o;
            o.emplace_back("particles", Value(static_cast<std::int64_t>(gb.particles)));
            o.emplace_back("frames", Value(static_cast<std::int64_t>(gb.frames)));
            o.emplace_back("workers", Value(static_cast<std::int64_t>(gb.workers)));
            o.emplace_back("graph_cpu_step_ms", Value(gb.step_ms));
            o.emplace_back("graph_cpu_particles_per_ms", Value(gb.particles_per_ms));
            o.emplace_back("graph_cpu_us_per_10k", Value(gb.us_per_10k));
            o.emplace_back("graph_cpu_one_thread_us_per_10k", Value(gb.one_thread_us_per_10k));
            print(Value(std::move(o)));
            return 0;
        }
        std::printf("jage vfx bench needs --graph <file>\n");
        return 2;
    }
    std::printf("unknown vfx command %s\n", sub.c_str());
    return 2;
}

}  // namespace cli
}  // namespace jage::vfx

JAGE_COMMAND("vfx", "vfx", "particle systems: built-in effects, assets, headless simulation, preview renders and graph measurements",
             "effects [--json] | budget [--profile <name>] | new <name> [--effect <built-in>] --out <file> | validate <file|built-in> [--seed n] [--json] | simulate <file|built-in> [--seconds s] [--dt d] [--seed n] [--json] | render <file|built-in> --out <png> [--seconds s] [--size WxH] | measure <file|built-in> [--frames n] [--at frame] [--profile <row>] [--size WxH] [--speed s] [--scale k] [--out <png>] | bench --graph <file> [--particles n] [--frames n] [--cpu]",
             &jage::vfx::cli::cmd_vfx, None,
             {.values = "profile effect seed seconds dt size frames at speed scale particles", .paths = "out graph", .flags = "json cpu"});
