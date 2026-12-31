// jage vfxgraph: the VFX graph's command line (manual 49, "The command line") and the test-scene probe vfx/graph.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/command.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/transform.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "graph_cli.hpp"
#include "jage/vfx/sample_assets.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::vfx {
namespace {

namespace r = jage::rhi;
namespace rg = jage::rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> opts;
    std::vector<std::string> sets;  // --set Name=v[,v...], repeatable
    [[nodiscard]] bool has(const std::string& k) const { return opts.contains(k); }
    [[nodiscard]] std::string get(const std::string& k, std::string fallback = {}) const { const auto it = opts.find(k); return it == opts.end() ? fallback : it->second; }
    [[nodiscard]] std::string unknown(std::initializer_list<std::string_view> known) const {
        for (const auto& option : opts) if (std::find(known.begin(), known.end(), option.first) == known.end()) return "--" + option.first;
        if (!sets.empty() && std::find(known.begin(), known.end(), "set") == known.end()) return "--set";
        return {};
    }
};
Args parse(std::span<const std::string_view> args, std::size_t first) {
    Args a;
    for (std::size_t i = first; i < args.size(); ++i) {
        const std::string s(args[i]);
        if (!s.starts_with("--")) { a.positional.push_back(s); continue; }
        const bool flag = s == "--json";
        const bool value = !flag && i + 1 < args.size() && !std::string_view(args[i + 1]).starts_with("--");
        const std::string v = value ? std::string(args[++i]) : std::string("1");
        if (s == "--set") a.sets.push_back(v);
        else a.opts[s.substr(2)] = v;
    }
    return a;
}

void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

// A graph file and the folder its paths are relative to.
struct Loaded {
    graph::Graph graph;
    std::string folder;
};
bool load(const std::string& source, Loaded& out, std::string& error) {
    if (!platform::exists(source)) { error = "no file " + source; return false; }
    if (!graph::load_graph(source, out.graph, error)) return false;
    out.folder = std::string(platform::parent_path(source));
    return true;
}

// Sub-graphs of a file's folder by their path.
struct FolderSubgraphs {
    std::string folder;
    std::map<std::string, std::unique_ptr<graph::Graph>, std::less<>> cache;
    graph::SubgraphResolver resolver() {
        return [this](std::string_view ref) -> const graph::Graph* {
            if (const auto it = cache.find(ref); it != cache.end()) return it->second.get();
            auto g = std::make_unique<graph::Graph>();
            std::string error;
            if (folder.empty() || !graph::asset_reference_valid(ref) || !graph::load_graph(platform::join(folder, ref), *g, error)) g.reset();
            return cache.emplace(std::string(ref), std::move(g)).first->second.get();
        };
    }
};

// Property overrides of --set: numbers separated by commas, as many as the property's width.
bool apply_sets(ecs::World& w, ecs::Entity e, const std::vector<std::string>& sets, std::string& error) {
    for (const std::string& s : sets) {
        const std::size_t eq = s.find('=');
        if (eq == std::string::npos) { error = "--set takes Name=value[,value...] (" + s + ")"; return false; }
        std::vector<double> numbers;
        std::size_t at = eq + 1;
        while (at <= s.size()) {
            const std::size_t comma = std::min(s.find(',', at), s.size());
            numbers.push_back(std::strtod(s.substr(at, comma - at).c_str(), nullptr));
            at = comma + 1;
        }
        if (!set_graph_property(w, e, s.substr(0, eq), numbers, &error)) return false;
    }
    return true;
}

// The paths a graph names that are files below its folder, each with an id of its own.
std::vector<GraphReference> references_of(const Loaded& l) {
    std::vector<GraphReference> refs;
    std::vector<std::string> paths;
    for (const graph::Node& n : l.graph.nodes) {
        for (const std::string key : {"texture", "normal_map", "positive_lightmap", "negative_lightmap"}) {
            const std::string v = n.setting(key);
            if (!v.empty() && v.size() != 16) paths.push_back(v);
        }
        for (const auto& [key, v] : n.inputs) if (!v.asset.empty() && v.asset.size() != 16) paths.push_back(v.asset);
    }
    for (const graph::Property& p : l.graph.properties) if (!p.value.asset.empty() && p.value.asset.size() != 16) paths.push_back(p.value.asset);
    for (const std::string& p : paths) refs.emplace_back(p, core::fnv1a64("jage-vfxgraph/" + p));
    std::sort(refs.begin(), refs.end());
    refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
    return refs;
}

// Puts every texture of `refs` into the renderer under its id, read from the graph's folder.
void bind_textures(renderer::Renderer& rn, const Loaded& l, const std::vector<GraphReference>& refs) {
    std::vector<std::string> linear_paths;
    for (const graph::Node& n : l.graph.nodes)
        if (n.kind.starts_with("Output"))
            for (const char* key : {"normal_map", "positive_lightmap", "negative_lightmap"})
                if (const std::string v = n.setting(key); !v.empty()) linear_paths.push_back(v);
    for (const auto& [path, id] : refs) {
        if (path.ends_with(".texture")) {
            // a texture file as it is stored: 2D, 3D (signed distance and vector fields) or cube
            assets::TextureFile tf;
            std::string error;
            const std::string key = "vfxgraph/" + path;
            if (!assets::read_texture_file(platform::join(l.folder, path), tf, error)) { core::emit(core::Severity::Warning, "vfx", "vfxgraph: texture " + path + " did not load: " + error); continue; }
            if (tf.kind == assets::TextureFile::Kind::Texture3D) (void)rn.textures().add_volume(key, tf.width, tf.height, tf.depth, tf.rgba8, tf.srgb);
            else if (tf.kind == assets::TextureFile::Kind::Cube) {
                std::array<assets::Image, 6> faces;
                for (std::uint32_t f = 0; f < 6; ++f) faces[f] = assets::texture_file_face(tf, f);
                (void)rn.textures().add_cube(key, faces);
            } else (void)rn.textures().add_image(key, assets::texture_file_image(tf));
            rn.bind_asset_texture(id, key);
            continue;
        }
        if (path.ends_with(".pointcache") || path.ends_with(".gltf") || path.ends_with(".glb") || path.ends_with(".fbx") || path.ends_with(".obj")) continue;
        assets::Image img;
        std::vector<std::uint8_t> bytes;
        std::string error;
        const bool ok = platform::read_file(platform::join(l.folder, path), bytes) && assets::decode_image_rgba8(bytes, img, error);
        const std::string_view name = platform::file_name(path);
        const bool is_linear = std::find(linear_paths.begin(), linear_paths.end(), path) != linear_paths.end() || name.find("normal") != std::string_view::npos;
        if (ok && is_linear) img.srgb = false;
        if (!ok) { core::emit(core::Severity::Warning, "vfx", "vfxgraph: texture " + path + " did not load and draws white"); continue; }
        const std::string key = "vfxgraph/" + path;
        (void)rn.textures().add_image(key, img);
        rn.bind_asset_texture(id, key);
    }
}

// Binds the meshes and point caches of `refs` from the graph's folder for both forms (a model file's meshes merged, without a skin).
void bind_samples(const Loaded& l, const std::vector<GraphReference>& refs) {
    for (const auto& [path, id] : refs) {
        const std::string file = platform::join(l.folder, path);
        std::string error;
        if (path.ends_with(".pointcache")) {
            PointCache c;
            if (read_point_cache(file, c, error)) bind_shape_mesh(id, point_cache_mesh(std::move(c)));
            else core::emit(core::Severity::Warning, "vfx", "vfxgraph: point cache " + path + " did not load: " + error);
        } else if (path.ends_with(".gltf") || path.ends_with(".glb") || path.ends_with(".fbx") || path.ends_with(".obj")) {
            ShapeMesh m;
            if (load_model_meshes(file, m, error)) bind_shape_mesh(id, std::move(m));
            else core::emit(core::Severity::Warning, "vfx", "vfxgraph: mesh " + path + " did not load: " + error);
        }
    }
}

// The stage: ground, a house of a body, a gable roof, a door and two windows, the sun and a camera on its front.
struct Stage { ecs::Entity camera; };
bool build_stage(renderer::Renderer& rn, ecs::World& w, Stage& out, std::string& error) {
    renderer::link_renderer_components();
    scene::link_builtin_components();
    const std::uint32_t cube = rn.meshes().add_primitive("vfxgraph/stage/cube", renderer::make_cube(1));
    const std::uint32_t plane = rn.meshes().add_primitive("vfxgraph/stage/plane", renderer::make_plane(400, 16));
    if (cube == 0 || plane == 0) { error = "the stage's meshes did not upload"; return false; }
    auto material = [&](const char* key, float r, float g, float b, float smoothness) {
        renderer::GpuMaterial m;
        m.sampler = rn.textures().sampler();
        m.base_color[0] = r; m.base_color[1] = g; m.base_color[2] = b;
        m.smoothness = smoothness;
        return rn.materials().add(key, m, "Lit", false, false);
    };
    const std::uint32_t grass = material("vfxgraph/stage/ground", 0.13f, 0.19f, 0.08f, 0.12f), wall = material("vfxgraph/stage/wall", 0.6f, 0.52f, 0.42f, 0.2f),
                        roof = material("vfxgraph/stage/roof", 0.36f, 0.08f, 0.05f, 0.3f), dark = material("vfxgraph/stage/opening", 0.05f, 0.05f, 0.06f, 0.6f),
                        wood = material("vfxgraph/stage/door", 0.3f, 0.18f, 0.1f, 0.3f);
    std::uint64_t next = 0x5f467840000001ull;
    auto add = [&](schema::Vec3 at, schema::Vec3 euler, schema::Vec3 scale, std::uint32_t mesh, std::uint32_t mat) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<renderer::MeshRenderer>()};
        const ecs::Entity e = w.create(types);
        scene::Transform* t = w.get<scene::Transform>(e);
        t->position = at;
        t->rotation = euler_degrees(euler);
        t->scale = scale;
        renderer::MeshRenderer* mr = w.get<renderer::MeshRenderer>(e);
        mr->mesh.id = next++;
        mr->material.id = next++;
        mr->layers = 1;
        rn.bind_mesh(mr->mesh.id, mesh);
        rn.bind_material(mr->material.id, mat);
    };
    add({0, 0, 0}, {0, 0, 0}, {1, 1, 1}, plane, grass);
    add({0, 1.5f, -3}, {0, 0, 0}, {5, 3, 4}, cube, wall);
    add({0, 3, -3}, {45, 0, 0}, {5.1f, 2.9f, 2.9f}, cube, roof);
    add({0.9f, 0.95f, -0.97f}, {0, 0, 0}, {0.95f, 1.9f, 0.08f}, cube, wood);
    add({-1.3f, 1.85f, -0.97f}, {0, 0, 0}, {1, 0.85f, 0.08f}, cube, dark);
    add({-1.3f, 1.4f, -0.93f}, {0, 0, 0}, {1.2f, 0.08f, 0.16f}, cube, wall);
    {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<renderer::Light>()};
        const ecs::Entity sun = w.create(types);
        w.get<scene::Transform>(sun)->rotation = euler_degrees({-40, -30, 0});
        renderer::Light* l = w.get<renderer::Light>(sun);
        l->kind = renderer::LightKind::Directional;
        renderer::set_reference_intensity(*l, 1.5f);
        l->color = {1, 0.93f, 0.82f, 1};
        l->shadows = true;
    }
    {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<renderer::Camera>()};
        out.camera = w.create(types);
        scene::Transform* t = w.get<scene::Transform>(out.camera);
        t->position = {0, 2.9f, 10.5f};
        t->rotation = euler_degrees({-3, 0, 0});
        renderer::Camera* c = w.get<renderer::Camera>(out.camera);
        c->fov = 50;
        c->layers = 1;
        c->clear_color = {0.55f, 0.66f, 0.8f, 1};
        c->msaa = 4;
    }
    w.advance_tick();
    return true;
}

std::uint32_t size_of(const std::string& s, std::uint32_t& h) {
    const std::size_t x = s.find('x');
    if (x == std::string::npos) return 0;
    h = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10));
    return static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10));
}
schema::Vec3 vec_of(const std::string& s, schema::Vec3 fallback) {
    if (s.empty()) return fallback;
    float v[3] = {0, 0, 0};
    std::size_t at = 0;
    for (float& c : v) {
        const std::size_t comma = std::min(s.find(',', at), s.size());
        c = static_cast<float>(std::strtod(s.substr(at, comma - at).c_str(), nullptr));
        at = comma + 1;
        if (at > s.size()) break;
    }
    return {v[0], v[1], v[2]};
}

ecs::Entity place(ecs::World& w, std::uint64_t asset, schema::Vec3 at, float yaw, std::uint32_t seed) {
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<ParticleGraph>()};
    const ecs::Entity e = w.create(types);
    w.get<scene::Transform>(e)->position = at;
    w.get<scene::Transform>(e)->rotation = euler_degrees({0, yaw, 0});
    ParticleGraph& pg = *w.get<ParticleGraph>(e);
    pg.asset.id = asset;
    pg.auto_random_seed = false;
    pg.seed = seed;
    return e;
}

std::uint64_t records_hash(const System& sys) {
    std::uint64_t h = 1469598103934665603ull;
    for (const GraphCpuDraw& d : graph_cpu_draws(sys)) {
        if (d.records == nullptr) continue;
        const std::string_view bytes(reinterpret_cast<const char*>(d.records->records.data()), d.records->records.size() * sizeof(ExpandRecord));
        h = core::fnv1a64(std::string(bytes)) ^ (h * 1099511628211ull) ^ (static_cast<std::uint64_t>(d.system) << 32) ^ d.output;
    }
    return h;
}

Value systems_json(const ecs::World& w, ecs::Entity e, const BoundGraph& b) {
    Array list;
    const auto* st = w.get_read<ParticleGraphState>(e);
    for (std::size_t i = 0; i < b.program.systems.size(); ++i) {
        Object s;
        s.emplace_back("system", Value(b.program.systems[i].name));
        const bool have = st != nullptr && i < st->systems.size();
        s.emplace_back("alive", Value(static_cast<std::int64_t>(have ? st->systems[i].alive : 0)));
        s.emplace_back("capacity", Value(static_cast<std::int64_t>(have ? st->systems[i].capacity : 0)));
        s.emplace_back("enabled", Value(have && st->systems[i].enabled));
        s.emplace_back("form", Value(std::string(have && st->systems[i].on_gpu ? "gpu" : "cpu")));
        list.emplace_back(std::move(s));
    }
    return Value(std::move(list));
}

std::uint64_t g_asset = 0x5f46780000a00000ull;

// jage vfxgraph simulate: the effect headless on the CPU form for --seconds; the records hash is the same every run
int simulate(const Args& a) {
    Loaded l;
    std::string error;
    if (!load(a.positional[0], l, error)) { std::printf("%s\n", error.c_str()); return 1; }
    ecs::World w;
    link_vfx_components();
    scene::link_builtin_components();
    const std::uint64_t id = g_asset++;
    const std::vector<GraphReference> refs = references_of(l);
    bind_samples(l, refs);
    const std::shared_ptr<const BoundGraph> b = bind_graph(id, l.graph, refs);
    if (!b->ok) { std::printf("%s does not compile: %s\n", l.graph.name.c_str(), b->error.c_str()); return 1; }
    const ecs::Entity e = place(w, id, {0, 0, 0}, 0, static_cast<std::uint32_t>(std::strtoul(a.get("seed", "1").c_str(), nullptr, 10)));
    if (!apply_sets(w, e, a.sets, error)) { std::printf("%s\n", error.c_str()); return 1; }
    System& sys = system_for(w);
    if (a.has("profile")) sys.set_budget(budget_for(a.get("profile")));
    scene::TransformSystem t;
    const float dt = static_cast<float>(std::strtod(a.get("dt", "0.0166667").c_str(), nullptr)), seconds = static_cast<float>(std::strtod(a.get("seconds", "3").c_str(), nullptr));
    std::uint32_t frames = 0, peak = 0;
    for (float s = 0; s < seconds; s += dt, ++frames) {
        (void)t.update(w);
        sys.update(dt, 1);
        peak = std::max(peak, sys.stats().graph_particles);
    }
    Object o;
    o.emplace_back("effect", Value(l.graph.name));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(frames)));
    o.emplace_back("particles", Value(static_cast<std::int64_t>(sys.stats().graph_particles)));
    o.emplace_back("peak", Value(static_cast<std::int64_t>(peak)));
    o.emplace_back("systems", systems_json(w, e, *b));
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(records_hash(sys)));
    o.emplace_back("hash", Value(std::string(hex)));
    print(Value(std::move(o)));
    release_system(w);
    unbind_graph(id);
    return 0;
}

std::unique_ptr<r::Device> device(const char* name) {
    r::DeviceDesc dd;
    dd.name = name;
    return r::create_device(dd);
}

// jage vfxgraph render: the effect on the stage, a still at --size after --seconds, the GPU time with and without it
int render_effect(const Args& a) {
    Loaded l;
    std::string error;
    if (!load(a.positional[0], l, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::unique_ptr<r::Device> dev = device("jage-vfxgraph-render");
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("no native backend\n"); return 1; }
    renderer::Renderer rn(*dev);
    if (!rn.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    attach_renderer(rn);
    struct Detach { renderer::Renderer& rn; ~Detach() { detach_renderer(rn); } } detach{rn};
    const std::string profile = a.get("profile");
    renderer::RenderSettings rs = renderer::preview_settings();
    if (!profile.empty()) {
        std::vector<std::string> issues;
        renderer::render_settings_from_json(renderer::renderer_profile_defaults(profile), rs, issues);
        rs.low_forms = rs.low_forms || shaders::profile_rules(profile).low_variant;
    }
    rs.width = 1280;
    rs.height = 720;
    if (a.has("size")) { std::uint32_t h = 0; const std::uint32_t wdt = size_of(a.get("size"), h); if (wdt == 0 || h == 0) { std::printf("--size takes WxH\n"); return 2; } rs.width = wdt; rs.height = h; }
    ecs::World w;
    Stage stage;
    if (!build_stage(rn, w, stage, error)) { std::printf("%s\n", error.c_str()); return 1; }
    link_vfx_components();
    const std::uint64_t id = g_asset++;
    const std::vector<GraphReference> refs = references_of(l);
    bind_textures(rn, l, refs);
    bind_samples(l, refs);
    const std::shared_ptr<const BoundGraph> b = bind_graph(id, l.graph, refs);
    if (!b->ok) { std::printf("%s does not compile: %s\n", l.graph.name.c_str(), b->error.c_str()); return 1; }
    System& sys = system_for(w);
    sys.set_gpu(gpu_simulates(rn));
    if (!profile.empty()) sys.set_budget(budget_for(profile));
    scene::TransformSystem transforms;
    rg::Graph graph(*dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    r::TextureDesc td;
    td.width = rs.width; td.height = rs.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "vfxgraph-render-target";
    const r::TextureHandle target = dev->create_texture(td);
    struct Gpu { double frame = 0, vfx = 0; std::uint32_t n = 0; };
    const float dt = 1.0f / 60;
    auto frame = [&](Gpu* into) {
        (void)transforms.update(w);
        sys.update(dt, 1);
        dev->begin_frame();
        graph.begin();
        const rg::TextureId tid = graph.import_texture(target, r::ResourceState::Common, "vfxgraph-render-target");
        rn.render(w, graph, tid, rs);
        graph.export_resource(tid, r::ResourceState::Common);
        const bool ok = graph.compile();
        if (ok) graph.execute();
        dev->end_frame();
        if (ok && into != nullptr) {
            for (const rg::PassStats& p : graph.frame_data().passes) {
                into->frame += static_cast<double>(p.gpu_ns) / 1e6;
                if (p.name.starts_with("vfx-")) into->vfx += static_cast<double>(p.gpu_ns) / 1e6;
            }
            ++into->n;
        }
        return ok;
    };
    Gpu base, with;
    for (std::uint32_t f = 0; f < 60; ++f) if (!frame(f >= 30 ? &base : nullptr)) { std::printf("the frame graph did not compile\n"); dev->destroy(target); return 1; }
    const schema::Vec3 at = vec_of(a.get("at"), {0, 0, 0.5f});
    float yaw = 0;
    if (a.has("yaw")) yaw = static_cast<float>(std::strtod(a.get("yaw").c_str(), nullptr));
    const ecs::Entity e = place(w, id, at, yaw, static_cast<std::uint32_t>(std::strtoul(a.get("seed", "5").c_str(), nullptr, 10)));
    if (!apply_sets(w, e, a.sets, error)) { std::printf("%s\n", error.c_str()); dev->destroy(target); return 1; }
    const float seconds = static_cast<float>(std::strtod(a.get("seconds", "3").c_str(), nullptr));
    const auto frames = core::saturate_cast<std::uint32_t>(std::round(seconds * 60));
    const std::string frames_dir = a.get("frames");
    if (!frames_dir.empty() && !platform::create_directories(frames_dir)) { std::printf("cannot make %s\n", frames_dir.c_str()); dev->destroy(target); return 1; }
    std::uint32_t peak = 0;
    std::vector<std::uint8_t> px;
    for (std::uint32_t f = 0; f < frames; ++f) {
        if (!frame(f + 60 >= frames ? &with : nullptr)) { std::printf("the frame graph did not compile\n"); dev->destroy(target); return 1; }
        peak = std::max(peak, sys.stats().graph_particles);
        if (frames_dir.empty()) continue;
        if (!rn.render_to_image(w, rs, px, error)) { std::printf("%s\n", error.c_str()); dev->destroy(target); return 1; }
        assets::Image img;
        img.width = rs.width; img.height = rs.height; img.pixels = px;
        char name[32];
        std::snprintf(name, sizeof name, "/%05u.png", f);
        if (!platform::write_file(frames_dir + name, assets::encode_png(img))) { std::printf("cannot write %s%s\n", frames_dir.c_str(), name); dev->destroy(target); return 1; }
    }
    dev->wait_idle();
    Object o;
    o.emplace_back("effect", Value(l.graph.name));
    o.emplace_back("backend", Value(std::string(r::backend_name(dev->capabilities().backend))));
    o.emplace_back("profile", Value(profile.empty() ? std::string("desktop") : profile));
    o.emplace_back("size", Value(std::to_string(rs.width) + "x" + std::to_string(rs.height)));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(frames)));
    o.emplace_back("particles", Value(static_cast<std::int64_t>(sys.stats().graph_particles)));
    o.emplace_back("peak", Value(static_cast<std::int64_t>(peak)));
    o.emplace_back("systems", systems_json(w, e, *b));
    o.emplace_back("draws", Value(static_cast<std::int64_t>(rn.procedural_draws())));
    const double base_ms = base.n > 0 ? base.frame / base.n : 0, with_ms = with.n > 0 ? with.frame / with.n : 0;
    Object gpu;
    gpu.emplace_back("stage_ms", Value(base_ms));
    gpu.emplace_back("with_effect_ms", Value(with_ms));
    gpu.emplace_back("added_ms", Value(with.n > 0 ? with_ms - base_ms : 0.0));
    gpu.emplace_back("vfx_passes_ms", Value(with.n > 0 ? with.vfx / with.n : 0.0));
    gpu.emplace_back("frames_measured", Value(static_cast<std::int64_t>(with.n)));
    o.emplace_back("gpu", Value(std::move(gpu)));
    if (a.has("out")) {
        if (!rn.render_to_image(w, rs, px, error)) { std::printf("%s\n", error.c_str()); dev->destroy(target); return 1; }
        assets::Image img;
        img.width = rs.width; img.height = rs.height; img.pixels = std::move(px);
        if (!platform::write_file(a.get("out"), assets::encode_png(img))) { std::printf("cannot write %s\n", a.get("out").c_str()); dev->destroy(target); return 1; }
        o.emplace_back("out", Value(a.get("out")));
    }
    print(Value(std::move(o)));
    dev->wait_idle();
    dev->destroy(target);
    release_system(w);
    unbind_graph(id);
    return 0;
}

// jage vfxgraph describe: per system its capacity, stored rows, bytes per particle and at capacity, its outputs, the exposed properties and bounds
Value describe(const graph::Graph& g, const graph::Program& p) {
    Object o;
    o.emplace_back("effect", Value(g.name));
    char key[40];
    std::snprintf(key, sizeof key, "%016llx%016llx", static_cast<unsigned long long>(p.key.high), static_cast<unsigned long long>(p.key.low));
    o.emplace_back("key", Value(std::string(key)));
    o.emplace_back("stop_bound", p.stop_finite ? Value(p.stop_bound) : Value("infinite"));
    Array props;
    for (const graph::Property& q : g.properties) {
        if (!q.exposed) continue;
        Object po;
        po.emplace_back("name", Value(q.name));
        po.emplace_back("type", Value(std::string(graph::property_type_name(q.type))));
        po.emplace_back("value", graph::port_value_json(q.value));
        if (q.has_range) po.emplace_back("range", Value(Array{Value(q.range_min), Value(q.range_max)}));
        props.emplace_back(std::move(po));
    }
    o.emplace_back("properties", Value(std::move(props)));
    Array systems;
    std::uint64_t total = 0;
    for (const graph::SystemProgram& s : p.systems) {
        Object so;
        so.emplace_back("system", Value(s.name));
        so.emplace_back("capacity", Value(static_cast<std::int64_t>(s.capacity)));
        so.emplace_back("space", Value(std::string(s.space == graph::Space::World ? "world" : "local")));
        so.emplace_back("max_lifetime", s.immortal ? Value("immortal") : Value(s.max_lifetime));
        so.emplace_back("state_rows", Value(static_cast<std::int64_t>(s.layout.rows)));
        // state rows of 16 bytes, a 64-byte record, a live word and 256 bytes of vertices per output and camera
        const std::uint64_t per = static_cast<std::uint64_t>(s.layout.rows) * 16 + s.outputs.size() * (64 + 4 + 256);
        so.emplace_back("bytes_per_particle", Value(static_cast<std::int64_t>(per)));
        so.emplace_back("bytes_at_capacity", Value(static_cast<std::int64_t>(per * s.capacity)));
        total += per * s.capacity;
        Array outs;
        for (const graph::OutputProgram& out : s.outputs) {
            Object oo;
            oo.emplace_back("node", Value(out.node));
            oo.emplace_back("kind", Value(out.kind));
            oo.emplace_back("alignment", Value(out.alignment));
            outs.emplace_back(std::move(oo));
        }
        so.emplace_back("outputs", Value(std::move(outs)));
        Array tiers;
        for (const graph::TierOverride& t : s.tiers) tiers.emplace_back(Object{{"row", Value(t.row)}, {"node", Value(t.node)}, {"settings", t.settings}});
        so.emplace_back("tiers", Value(std::move(tiers)));
        systems.emplace_back(std::move(so));
    }
    o.emplace_back("systems", Value(std::move(systems)));
    o.emplace_back("bytes_at_capacity", Value(static_cast<std::int64_t>(total)));
    return Value(std::move(o));
}

bool write_text(const std::string& path, const std::string& text) {
    return platform::write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

int cmd_vfxgraph(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("vfxgraph")).c_str(), stdout); return 2; }
    const std::string sub(args[0]);
    const Args a = parse(args, 1);
    auto refuse = [&](std::initializer_list<std::string_view> known) {
        const std::string bad = a.unknown(known);
        if (!bad.empty()) std::printf("unknown option %s for vfxgraph %s (jage vfxgraph --help)\n", bad.c_str(), sub.c_str());
        return !bad.empty();
    };
    auto needs = [&](std::size_t n, const char* usage) {
        if (a.positional.size() >= n) return false;
        std::printf("usage: jage vfxgraph %s\n", usage);
        return true;
    };
    link_vfx_components();
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    if (sub == "new") {
        if (refuse({"out"}) || needs(1, "new <name> --out <folder>") || !a.has("out")) { if (!a.has("out")) std::printf("usage: jage vfxgraph new <name> --out <folder>\n"); return 2; }
        const std::string name = a.positional[0], folder = a.get("out");
        const std::string file = platform::join(folder, name + ".vfxgraph.json");
        if (!platform::create_directories(folder) || !write_text(file, graph::new_graph(name).write())) { std::printf("cannot write %s\n", file.c_str()); return 1; }
        std::printf("wrote %s\n", file.c_str());
        return 0;
    }
    if (sub == "nodes") {
        if (refuse({"json"})) return 2;
        const Value lib = graph::library_json();
        if (a.has("json")) { print(lib); return 0; }
        for (const graph::NodeKind& k : graph::node_kinds()) std::printf("%-28s %s\n", k.kind.c_str(), k.category.c_str());
        return 0;
    }
    if (sub == "validate") {
        if (refuse({"profile", "json"}) || needs(1, "validate <file> [--profile <row>] [--json]")) return 2;
        Loaded l;
        std::string error;
        if (!load(a.positional[0], l, error)) { std::printf("%s\n", error.c_str()); return 1; }
        FolderSubgraphs fs{l.folder, {}};
        const graph::SubgraphResolver res = fs.resolver();
        graph::ValidateOptions vo;
        const std::string profile = a.get("profile");
        vo.profile = profile;
        vo.subgraphs = &res;
        const std::vector<graph::Issue> issues = graph::validate(l.graph, vo);
        graph::CompileOptions co;
        co.subgraphs = &res;
        co.profile = profile;
        graph::Program p;
        const bool compiles = graph::compile(l.graph, co, p);
        Object o;
        o.emplace_back("effect", Value(l.graph.name));
        o.emplace_back("compiles", Value(compiles));
        o.emplace_back("issues", graph::issues_json(compiles ? issues : p.issues));
        if (a.has("json")) print(Value(std::move(o)));
        else {
            for (const graph::Issue& i : compiles ? issues : p.issues)
                std::printf("%.*s %s: %s\n", static_cast<int>(graph::issue_kind_name(i.kind).size()), graph::issue_kind_name(i.kind).data(), i.node.c_str(), i.message.c_str());
            std::printf("%s %s\n", l.graph.name.c_str(), compiles ? "compiles" : "does not compile");
        }
        return compiles ? 0 : 1;
    }
    if (sub == "describe" || sub == "compile") {
        if ((sub == "compile" ? refuse({"out", "profile"}) : refuse({"profile", "json"})) || needs(1, "describe|compile <file> [--profile <row>] [--out <program.json>]")) return 2;
        Loaded l;
        std::string error;
        if (!load(a.positional[0], l, error)) { std::printf("%s\n", error.c_str()); return 1; }
        FolderSubgraphs fs{l.folder, {}};
        const graph::SubgraphResolver res = fs.resolver();
        graph::CompileOptions co;
        co.subgraphs = &res;
        const std::string profile = a.get("profile");
        co.profile = profile;
        graph::Program p;
        const bool ok = graph::compile(l.graph, co, p);
        if (sub == "describe") {
            print(describe(l.graph, p));
            return ok ? 0 : 1;
        }
        const std::string text = p.write();
        if (a.has("out")) {
            if (!write_text(a.get("out"), text)) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
            std::printf("wrote %s\n", a.get("out").c_str());
        } else {
            std::fputs(text.c_str(), stdout);
        }
        return ok ? 0 : 1;
    }
    if (sub == "check") {
        if (refuse({"target", "profile"}) || needs(1, "check <file> --target <metal|spirv|hlsl|dxil> [--profile <name>]") || !a.has("target")) {
            if (!a.has("target")) std::printf("usage: jage vfxgraph check <file> --target <metal|spirv|hlsl|dxil> [--profile <name>]\n");
            return 2;
        }
        Loaded l;
        std::string error;
        if (!load(a.positional[0], l, error)) { std::printf("%s\n", error.c_str()); return 1; }
        graph::Program p;
        if (!graph::compile(l.graph, {}, p)) { std::printf("%s does not compile\n", l.graph.name.c_str()); return 1; }
        bool all = true;
        for (std::uint32_t s = 0; s < p.systems.size(); ++s) {
            graph::GpuProgram gp;
            if (!graph::generate_gpu(l.graph, p, s, gp)) { std::printf("%s: no GPU form\n", p.systems[s].name.c_str()); continue; }
            std::string report;
            const bool ok = check_graph_program(gp, a.get("target"), a.get("profile"), report, error);
            std::printf("%s: %s%s\n", p.systems[s].name.c_str(), ok ? "compiles" : "fails: ", ok ? "" : error.c_str());
            all = all && ok;
        }
        return all ? 0 : 1;
    }
    if (sub == "apply") {
        if (refuse({"op", "ops"}) || needs(1, "apply <file> (--op <json> | --ops <file.json>)") || a.has("op") == a.has("ops")) {
            if (a.has("op") == a.has("ops")) std::printf("usage: jage vfxgraph apply <file> (--op <json> | --ops <file.json>)\n");
            return 2;
        }
        graph::Graph g;
        std::string error, text;
        if (!graph::load_graph(a.positional[0], g, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (a.has("ops") && !platform::read_text(a.get("ops"), text)) { std::printf("cannot read %s\n", a.get("ops").c_str()); return 1; }
        Value op, result;
        core::json::ParseError pe;
        if (!core::json::parse(a.has("op") ? a.get("op") : text, op, pe)) { std::printf("the operation is not JSON\n"); return 1; }
        FolderSubgraphs fs{std::string(platform::parent_path(a.positional[0])), {}};
        const graph::SubgraphResolver res = fs.resolver();
        if (!graph::apply_edit(g, op, result, error, &res)) { std::printf("refused: %s\n", error.c_str()); return 1; }
        if (!write_text(a.positional[0], g.write())) { std::printf("cannot write %s\n", a.positional[0].c_str()); return 1; }
        print(result);
        return 0;
    }
    if (sub == "upgrade") {
        if (refuse({}) || needs(1, "upgrade <file>")) return 2;
        graph::Graph g;
        std::string error;
        if (!graph::load_graph(a.positional[0], g, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!write_text(a.positional[0], g.write())) { std::printf("cannot write %s\n", a.positional[0].c_str()); return 1; }
        std::printf("wrote %s at version %d\n", a.positional[0].c_str(), static_cast<int>(graph::kVersion));
        return 0;
    }
    if (sub == "simulate") {
        if (refuse({"seconds", "dt", "seed", "profile", "set", "json"}) || needs(1, "simulate <file> [--seconds s] [--dt d] [--seed n] [--profile <row>] [--set Name=v[,v...]]... [--json]")) return 2;
        return simulate(a);
    }
    if (sub == "render") {
        if (refuse({"out", "seconds", "size", "profile", "at", "yaw", "seed", "frames", "set"}) ||
            needs(1, "render <file> [--out <png>] [--seconds s] [--size WxH] [--profile <name>] [--at x,y,z] [--yaw deg] [--seed n] [--frames <folder>] [--set Name=v[,v...]]...")) return 2;
        return render_effect(a);
    }
    if (sub == "bake-points") {
        if (refuse({"out", "count", "seed"}) || needs(1, "bake-points <model> --out <file.pointcache> [--count n] [--seed n]") || !a.has("out")) { if (!a.has("out")) std::printf("usage: jage vfxgraph bake-points <model> --out <file.pointcache> [--count n] [--seed n]\n"); return 2; }
        ShapeMesh m;
        std::string error;
        if (!load_model_meshes(a.positional[0], m, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const unsigned long count = std::strtoul(a.get("count", "4096").c_str(), nullptr, 10);
        if (count == 0 || count > kPointCacheMaxPoints) { std::printf("--count takes 1 to %u\n", kPointCacheMaxPoints); return 2; }
        const PointCache c = bake_point_cache(m, static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(std::strtoul(a.get("seed", "1").c_str(), nullptr, 10)));
        std::vector<std::uint8_t> bytes;
        if (!serialize_point_cache(c, bytes, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!platform::write_file(a.get("out"), bytes)) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
        std::printf("wrote %s: %zu points\n", a.get("out").c_str(), c.positions.size());
        return 0;
    }
    if (sub == "bake-sdf") {
        if (refuse({"out", "resolution", "padding", "json"}) || needs(1, "bake-sdf <model> --out <file.texture> [--resolution n] [--padding m] [--json]") || !a.has("out")) { if (!a.has("out")) std::printf("usage: jage vfxgraph bake-sdf <model> --out <file.texture> [--resolution n] [--padding m] [--json]\n"); return 2; }
        ShapeMesh m;
        std::string error;
        if (!load_model_meshes(a.positional[0], m, error)) { std::printf("%s\n", error.c_str()); return 1; }
        assets::TextureFile tf;
        SdfBox box;
        if (!bake_sdf(m, static_cast<std::uint32_t>(std::strtoul(a.get("resolution", "32").c_str(), nullptr, 10)), static_cast<float>(std::strtod(a.get("padding", "0.1").c_str(), nullptr)), tf, box, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::vector<std::uint8_t> bytes;
        if (!assets::serialize_texture_file(tf, bytes, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!platform::write_file(a.get("out"), bytes)) { std::printf("cannot write %s\n", a.get("out").c_str()); return 1; }
        // the field input of the graph's signed distance blocks: center, angles, size
        const auto num = [](float f) { return Value(std::strtod(core::json::shortest_number(f).c_str(), nullptr)); };
        const Value field(Array{num(box.center.x), num(box.center.y), num(box.center.z), Value(0.0), Value(0.0), Value(0.0), num(box.size.x), num(box.size.y), num(box.size.z)});
        if (a.has("json")) { print(Value(Object{{"file", Value(a.get("out"))}, {"texels", Value(Array{Value(static_cast<std::int64_t>(tf.width)), Value(static_cast<std::int64_t>(tf.height)), Value(static_cast<std::int64_t>(tf.depth))})}, {"field", field}})); return 0; }
        std::printf("wrote %s: %ux%ux%u texels, field {\"value\": [%g, %g, %g, 0, 0, 0, %g, %g, %g]}\n", a.get("out").c_str(), tf.width, tf.height, tf.depth, static_cast<double>(box.center.x), static_cast<double>(box.center.y),
                    static_cast<double>(box.center.z), static_cast<double>(box.size.x), static_cast<double>(box.size.y), static_cast<double>(box.size.z));
        return 0;
    }
    std::printf("unknown vfxgraph command %s (jage vfxgraph --help)\n", sub.c_str());
    return 2;
}

Value json_of(std::string_view text) {
    Value v;
    core::json::ParseError pe;
    return core::json::parse(text, v, pe) ? v : Value();
}

// One system of the probe graph: spawn by `spawn_block`, a lifetime and a throw, then `update_blocks`, drawn by one quad output.
bool probe_system(graph::Graph& g, float x, std::string_view name, std::string_view spawn_block, std::initializer_list<std::pair<std::string_view, std::string_view>> spawn_inputs,
                  std::initializer_list<std::pair<std::string_view, std::string_view>> update_blocks, std::string& error) {
    std::string spawn, init, update, out, id;
    const std::string system = "{\"system\": \"" + std::string(name) + "\", \"capacity\": 128}";
    if (!graph::add_context(g, "Spawn", x, 0, Value(), spawn, error) || !graph::add_block(g, spawn, spawn_block, -1, Value(), id, error)) return false;
    for (const auto& [port, value] : spawn_inputs) if (!graph::set_input(g, id, port, json_of(value), error)) return false;
    if (!graph::add_context(g, "Initialize", x, 200, json_of(system), init, error) || !graph::add_context(g, "Update", x, 400, Value(), update, error) ||
        !graph::add_context(g, "OutputQuad", x, 600, Value(), out, error))
        return false;
    if (!graph::connect_flow(g, spawn, 0, init, 0, error) || !graph::connect_flow(g, init, 0, update, 0, error) || !graph::connect_flow(g, update, 0, out, 0, error)) return false;
    if (!graph::add_block(g, init, "SetAttribute", -1, json_of(R"({"attribute": "lifetime"})"), id, error) || !graph::set_input(g, id, "value", json_of(R"({"value": [1]})"), error)) return false;
    if (!graph::add_block(g, init, "VelocityRandom", -1, Value(), id, error) || !graph::set_input(g, id, "speed", json_of(R"({"value": [2]})"), error)) return false;
    for (const auto& [kind, port] : update_blocks)
        if (!graph::add_block(g, update, kind, -1, Value(), id, error) || (!port.empty() && !graph::set_input(g, id, port, json_of(R"({"value": [0.5]})"), error))) return false;
    return true;
}

// The probe's graph, made from the node library: a steady stream under gravity and periodic bursts under turbulence and drag.
bool probe_graph_document(graph::Graph& g, std::string& error) {
    g = graph::new_graph("probe");
    return probe_system(g, 0, "steady", "ConstantRate", {{"rate", R"({"value": [40]})"}}, {{"Gravity", ""}}, error) &&
           probe_system(g, 400, "bursts", "PeriodicBurst", {{"count", R"({"value": [16]})"}, {"period", R"({"value": [0.25]})"}}, {{"Turbulence", "intensity"}, {"LinearDrag", "drag"}}, error);
}

// The probe: a graph of two systems plays headless on the CPU form, each system draws particles, and two runs give one hash.
bool probe_graph() {
    link_vfx_components();
    if (!jobs::started()) jobs::start();
    auto run = [](std::uint64_t& hash, std::string& error) {
        ecs::World w;
        scene::link_builtin_components();
        System& sys = system_for(w);
        graph::Graph g;
        if (!probe_graph_document(g, error)) return false;
        const std::uint64_t id = g_asset++;
        const std::shared_ptr<const BoundGraph> b = bind_graph(id, g);
        if (!b->ok) { error = "probe graph: " + b->error; return false; }
        const ecs::Entity e = place(w, id, {0, 1, 0}, 0, 3);
        scene::TransformSystem t;
        hash = 0;
        for (int f = 0; f < 90; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 60, 1);
            hash = hash * 31 + records_hash(sys);
        }
        const auto* st = w.get_read<ParticleGraphState>(e);
        if (st == nullptr || st->systems.size() != 2) { error = "probe graph: expected two systems"; return false; }
        for (std::size_t s = 0; s < st->systems.size(); ++s)
            if (st->systems[s].alive == 0) { error = "probe graph: system " + b->program.systems[s].name + " drew no particle in 90 frames"; return false; }
        release_system(w);
        return true;
    };
    std::uint64_t a = 0, b = 0;
    std::string error;
    if (!run(a, error) || !run(b, error)) { core::emit(core::Severity::Error, "vfx", error); return false; }
    if (a != b) { core::emit(core::Severity::Error, "vfx", "the probe graph is not deterministic"); return false; }
    return true;
}

}  // namespace

std::shared_ptr<const BoundGraph> bind_measure_graph(renderer::Renderer& rn, std::uint64_t id, const std::string& source, std::string& error) {
    Loaded l;
    if (!load(source, l, error)) return {};
    const auto refs = references_of(l);
    bind_textures(rn, l, refs);
    FolderSubgraphs files;
    files.folder = l.folder;
    const auto resolve = files.resolver();
    auto b = bind_graph(id, l.graph, refs, &resolve);
    if (!b->ok) { error = b->error; return {}; }
    return b;
}

}  // namespace jage::vfx

JAGE_COMMAND("vfxgraph", "vfx", "VFX graph effects: new documents, the node library, validation, compiling, edits, headless runs, renders and the bakes of point caches and signed distance fields",
             "new <name> --out <folder> | nodes [--json] | validate <file> [--profile <row>] [--json] | "
             "describe <file> [--profile <row>] | compile <file> [--profile <row>] [--out <file>] | check <file> --target <metal|spirv|hlsl|dxil> [--profile <name>] | "
             "apply <file> (--op <json> | --ops <file>) | upgrade <file> | simulate <file> [--seconds s] [--dt d] [--seed n] [--profile <row>] [--set Name=v[,v...]]... [--json] | "
             "render <file> [--out <png>] [--seconds s] [--size WxH] [--profile <name>] [--at x,y,z] [--yaw deg] [--seed n] [--frames <folder>] [--set Name=v[,v...]]... | "
             "bake-points <model> --out <file.pointcache> [--count n] [--seed n] | bake-sdf <model> --out <file.texture> [--resolution n] [--padding m] [--json]",
             &jage::vfx::cmd_vfxgraph, None,
             {.values = "profile target op seconds dt seed set size at yaw count resolution padding", .paths = "out ops frames", .flags = "json"});
JAGE_TEST_SCENE_PROBE("graph", "vfx", &jage::vfx::probe_graph);
