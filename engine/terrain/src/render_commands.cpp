// `jage terrain render` and the terrain renderer's probes (manual 15, "Terrain"; manual 42, "Drawing").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/terrain/render.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/core/detmath.hpp"
#include "render_internal.hpp"

namespace jage::terrain {
namespace rn = renderer;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Object;
using core::json::Value;

namespace {
std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_option(std::span<const std::string_view> args, std::string_view name) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return true;
    return false;
}
bool flag(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }
bool vec3(const std::string& text, schema::Vec3& out) { return std::sscanf(text.c_str(), "%f,%f,%f", &out.x, &out.y, &out.z) == 3; }
double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
    return v[v.size() / 2];
}
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::unique_ptr<r::Device> device(std::string& error) {
    r::DeviceDesc dd;
    dd.name = "terrain-render";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "no native GPU backend"; return nullptr; }
    return dev;
}

// the chunks within `radius` of the camera's ground point, nearest first, up to `slots`
bool fill(TerrainRenderer& tr, WorldTiles& tiles, const schema::Vec3& eye, float radius, std::uint32_t slots, std::string& error) {
    const scene::WorldGrid& g = tiles.grid();
    struct Near { float d; std::uint32_t x, z; };
    std::vector<Near> near;
    for (std::uint32_t z = 0; z < g.count_z; ++z)
        for (std::uint32_t x = 0; x < g.count_x; ++x) {
            const float cx = static_cast<float>(g.origin_x + (x + 0.5) * g.cell), cz = static_cast<float>(g.origin_z + (z + 0.5) * g.cell);
            const float d = std::max(0.0f, core::detmath::hypotf(cx - eye.x, cz - eye.z) - static_cast<float>(g.cell) * 0.7072f);
            if (d <= radius) near.push_back({d, x, z});
        }
    std::sort(near.begin(), near.end(), [](const Near& a, const Near& b) { return a.d != b.d ? a.d < b.d : a.z != b.z ? a.z < b.z : a.x < b.x; });
    if (near.size() > slots) near.resize(slots);
    for (const Near& n : near) {
        RenderTile t;
        if (!tiles.bake(n.x, n.z, t, error) || !tr.add(std::move(t), error)) return false;
    }
    return true;
}

// The material of `jage terrain render`: generated layers for the world's table, or a layer table file (manual 42, "Material")
bool load_material(std::span<const std::string_view> args, WorldTiles& tiles, const rn::RenderSettings& s, TerrainMaterial& m, std::string& error, std::string_view project_assets_dir = {}) {
    m.layer_size = s.terrain_layer_size;
    m.normal_maps = s.terrain_normal_maps;
    take_masks(m, s, true);
    m.stochastic_sampling = s.terrain_stochastic;
    const bool comp_override = has_option(args, "--compression");
    const std::string compression = option(args, "--compression", "bc7");
    if (comp_override && compression != "bc7" && compression != "bc1" && compression != "none") { error = "--compression takes bc7, bc1 or none"; return false; }
    const std::string surface_material = option(args, "--surface-material", "");
    const std::string assets_dir = option(args, "--assets-dir", "");
    if (!surface_material.empty()) m.surface_material = surface_material;
    if (!assets_dir.empty()) m.assets_dir = assets_dir;
    else if (!project_assets_dir.empty()) m.assets_dir = std::string(project_assets_dir);
    const bool spec_off = flag(args, "--specular-off");
    if (spec_off) m.specular_off = true;
    const std::string layers = option(args, "--layers", "");
    const std::string cmap_arg = option(args, "--colour-map", "");
    if (layers.empty()) {
        if (!cmap_arg.empty()) { error = "--colour-map needs --layers"; return false; }
        if (has_option(args, "--masks")) { error = "--masks needs --layers synthetic"; return false; }
        if (has_option(args, "--height-blend")) { error = "--height-blend needs --layers"; return false; }
        return true;
    }
    const std::string masks = option(args, "--masks", "");
    if (has_option(args, "--masks") && (masks != "synthetic" || layers != "synthetic")) { error = "--masks takes synthetic, with --layers synthetic"; return false; }
    if (layers == "synthetic") {
        const auto texels = static_cast<std::uint32_t>(std::strtoul(option(args, "--layer-texels", "64").c_str(), nullptr, 10));
        m.layers = synthetic_layers(static_cast<std::uint32_t>(tiles.terrain().layers.size()), texels);
        if (m.mask_maps && masks == "synthetic") synthetic_masks(m.layers, texels);
    } else {
        if (!load_layer_table(layers, m, error)) return false;
        if (m.surface_material.empty()) {
            std::string table_surface;
            if (!read_layer_table_surface_material(layers, table_surface, error)) return false;
            if (!table_surface.empty()) m.surface_material = std::move(table_surface);
        }
    }
    if (spec_off) for (TerrainLayer& l : m.layers) l.specular_off = true;
    if (flag(args, "--stochastic")) { m.stochastic_sampling = true; m.stochastic.enabled = true; }
    if (flag(args, "--no-stochastic")) m.stochastic_sampling = false;
    if (has_option(args, "--stochastic-rotation")) {
        const std::string rotation = option(args, "--stochastic-rotation", "free");
        if (rotation != "free" && rotation != "quarter" && rotation != "none") { error = "--stochastic-rotation takes free, quarter or none"; return false; }
        m.stochastic.rotation = rotation == "free" ? rn::StochasticRotation::Free : rotation == "quarter" ? rn::StochasticRotation::Quarter : rn::StochasticRotation::None;
    }
    const auto unit = [&](const char* name, float lo, float hi, const char* range, float& out) {
        if (!has_option(args, name)) return true;
        const std::string text = option(args, name, "");
        char* end = nullptr;
        const float v = std::strtof(text.c_str(), &end);
        if (end == text.c_str() || *end != '\0' || !(v >= lo && v <= hi)) { error = std::string(name) + " takes a number from " + range; return false; }
        out = v;
        return true;
    };
    if (!unit("--height-blend", 0.0f, 1.0f, "0 to 1", m.height_blend)) return false;
    if (!unit("--stochastic-band", 0.0f, 1.0f, "0 to 1", m.stochastic.band) || !unit("--stochastic-jitter", 0.0f, rn::kStochasticMaxJitter, "0 to 0.85", m.stochastic.jitter) ||
        !unit("--stochastic-scale", 0.0625f, 15.9375f, "0.0625 to 15.9375", m.stochastic.scale))
        return false;
    if (comp_override) m.compression = compression == "bc1" ? LayerCompression::BC1 : compression == "none" ? LayerCompression::None : LayerCompression::BC7;
    if (!cmap_arg.empty()) m.colour_map_file = cmap_arg;
    if (flag(args, "--unorm")) {
        m.albedo_srgb = false;
        if (m.colour_map_file.empty()) m.colour_map_srgb = false;
    }
    if (flag(args, "--colour-map-unorm")) m.colour_map_srgb = false;
    if (!m.colour_map_file.empty()) return detail::load_colour_map_image(m.colour_map_file, m.colour_map_smoothness, m.colour_map, error);
    const auto texels = static_cast<std::uint32_t>(std::strtoul(option(args, "--colour-texels", "64").c_str(), nullptr, 10));
    return texels == 0 || bake_colour_map(tiles, m, texels, m.colour_map, error);
}

// The ground patches of `--patches <file>`: images beside the file laid along ways of points (manual 42, "Ground patches")
bool load_patches(const std::string& path, rn::Renderer& rnd, std::vector<rn::GroundPatchDraw>& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    Value doc;
    core::json::ParseError pe;
    const Value* list = nullptr;
    if (!platform::read_file(path, bytes) || !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) || doc.type() != core::json::Type::Object ||
        (list = doc.find("patches")) == nullptr || list->type() != core::json::Type::Array) { error = "cannot read the ground patches of " + path; return false; }
    const std::string dir(platform::parent_path(path));
    for (const Value& e : list->as_array()) {
        const auto number = [&](const char* key, float fallback) { const Value* v = e.find(key); return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback; };
        rn::GpuMaterial m;
        const auto image = [&](const char* key, assets::TextureRole role, std::uint32_t& to) {
            const Value* v = e.find(key);
            if (v == nullptr) return true;
            const std::string file = v->type() == core::json::Type::String ? platform::join(dir, v->as_string()) : std::string();
            std::vector<std::uint8_t> data;
            assets::Image img;
            if (file.empty() || !platform::read_file(file, data) || !assets::decode_image(data, img, error) || (img.format != assets::PixelFormat::RGBA8 && img.format != assets::PixelFormat::RGBA16)) { error = path + ": '" + key + "' is no image of 8 or 16 bits"; return false; }
            img.srgb = role == assets::TextureRole::Color;
            to = rnd.textures().add_mips(file, assets::build_mips(img, role, 0));
            if (role == assets::TextureRole::Height && img.format == assets::PixelFormat::RGBA16 && img.channels == 1) m.features |= rn::GpuMaterial::kFeatureParallaxRed;
            return to != 0;
        };
        assets::SamplerSettings across;
        across.filter = assets::TextureFilter::Trilinear;
        across.aniso = 16;
        across.wrap_u = assets::TextureWrap::Clamp;
        m.sampler = rnd.textures().material_sampler(across);
        m.metallic = number("metallic", 0);
        m.smoothness = number("smoothness", 1);
        m.normal_scale = number("normal_scale", 1);
        m.occlusion_strength = number("occlusion", 1);
        if (e.type() != core::json::Type::Object || !image("albedo", assets::TextureRole::Color, m.base_map) || !image("normal", assets::TextureRole::Normal, m.bump_map) || !image("mask", assets::TextureRole::Mask, m.metallic_gloss_map) || !image("height", assets::TextureRole::Height, m.parallax_map)) return false;
        m.occlusion_map = m.metallic_gloss_map;
        rn::GroundPatchDraw d;
        d.material = rnd.materials().add(path + "#" + std::to_string(out.size()), m, "lit.slang", false, false);
        d.repeat = number("repeat", d.repeat);
        d.depth = number("depth", d.depth);
        d.level = number("level", d.level);
        d.edge = number("edge", d.edge);
        d.water = number("water", d.water);
        std::vector<schema::Vec3d> way;
        if (const Value* points = e.find("points"); points != nullptr && points->type() == core::json::Type::Array)
            for (const Value& p : points->as_array())
                if (p.type() == core::json::Type::Array && p.as_array().size() == 2 && p.as_array()[0].is_number() && p.as_array()[1].is_number()) way.push_back({p.as_array()[0].as_double(), 0, p.as_array()[1].as_double()});
        d.cuts = rn::ground_patch_cuts(way, number("width", 3));
        if (d.cuts.empty()) { error = path + ": a patch needs 'points', two or more places [x, z]"; return false; }
        out.push_back(std::move(d));
    }
    return true;
}

bool is_shadow_pass(std::string_view name) noexcept {
    return name == "shadows" || name.starts_with("shadow-") || name.starts_with("local-shadow") || name.starts_with("contact-shadows");
}

struct Cost { double frame_gpu = 0, shadows_gpu = 0, forward_gpu = 0, select_cpu = 0, record_cpu = 0; };
// medians over `frames` frames through one graph, so the GPU timestamps of the earlier frames resolve
bool measure(r::Device& dev, rn::Renderer& rnd, TerrainRenderer& tr, ecs::World& world, const rn::RenderSettings& s, std::uint32_t frames, Cost& out, std::string& error) {
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "terrain-timing-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<double> all, shadows, forward, select, record;
    for (std::uint32_t f = 0; f < frames + 8; ++f) {
        const std::int64_t t0 = platform::monotonic_ns();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "terrain-timing-target");
        rnd.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; break; }
        graph.execute();
        dev.end_frame();
        if (f < 8) continue;
        record.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        select.push_back(static_cast<double>(tr.stats().select_ns) / 1e6);
        std::uint64_t a = 0, sh = 0, fw = 0;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            a += p.gpu_ns;
            if (is_shadow_pass(p.name)) sh += p.gpu_ns;
            if (p.name.starts_with("forward")) fw += p.gpu_ns;
        }
        if (a > 0) { all.push_back(static_cast<double>(a) / 1e6); shadows.push_back(static_cast<double>(sh) / 1e6); forward.push_back(static_cast<double>(fw) / 1e6); }
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    out = Cost{median(all), median(shadows), median(forward), median(select), median(record)};
    return error.empty();
}

// Interleaves the four sample-cost modes frame-by-frame with one Graph per mode so all four see the same GPU clock state.
bool measure_sample_modes(r::Device& dev, rn::Renderer& rnd, TerrainRenderer& tr, ecs::World& world, ecs::Entity slab_e,
                          std::uint64_t mat_const, std::uint64_t mat_zero, std::uint64_t mat_reach, const rn::RenderSettings& s,
                          std::uint32_t frames, double (&forward_ms)[4], double& block_cpu_us, std::uint64_t& sample_bytes, std::string& error) {
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "terrain-sample-cost-target";
    const r::TextureHandle target = dev.create_texture(td);
    std::unique_ptr<rg::Graph> graphs[4];
    for (int m = 0; m < 4; ++m) {
        graphs[m] = std::make_unique<rg::Graph>(dev);
        graphs[m]->set_gpu_timing(rg::GpuTiming::On);
    }
    const std::uint64_t mats[4] = {mat_const, mat_zero, mat_zero, mat_reach};
    const rn::TerrainSample modes[4] = {rn::TerrainSample::Off, rn::TerrainSample::Colour, rn::TerrainSample::Full, rn::TerrainSample::Full};
    std::vector<double> fw_samples[4];
    std::vector<double> cpu_ns;
    sample_bytes = 0;
    for (std::uint32_t f = 0; f < frames + 8; ++f) {
        for (int m = 0; m < 4; ++m) {
            rn::RenderSettings s_run = s;
            s_run.terrain = true;
            s_run.terrain_sample = modes[m];
            world.get<rn::MeshRenderer>(slab_e)->material.id = mats[m];
            world.advance_tick();
            dev.begin_frame();
            graphs[m]->begin();
            const rg::TextureId id = graphs[m]->import_texture(target, r::ResourceState::Common, "terrain-sample-cost-target");
            rnd.render(world, *graphs[m], id, s_run);
            graphs[m]->export_resource(id, r::ResourceState::Common);
            if (!graphs[m]->compile()) { error = "render graph did not compile"; break; }
            graphs[m]->execute();
            dev.end_frame();
            if (f < 8) continue;
            if (m == 2) {
                sample_bytes = tr.stats().sample_bytes;
                cpu_ns.push_back(static_cast<double>(tr.stats().sample_ns));
            }
            std::uint64_t fw = 0;
            for (const rg::PassStats& p : graphs[m]->frame_data().passes)
                if (p.name.starts_with("forward")) fw += p.gpu_ns;
            if (fw > 0) fw_samples[m].push_back(static_cast<double>(fw) / 1e6);
        }
        if (!error.empty()) break;
    }
    dev.wait_idle();
    for (int m = 0; m < 4; ++m) graphs[m]->release();
    dev.destroy(target);
    for (int m = 0; m < 4; ++m) forward_ms[m] = median(fw_samples[m]);
    double cpu_sum = 0.0;
    for (const double v : cpu_ns) cpu_sum += v;
    block_cpu_us = cpu_ns.empty() ? 0.0 : (cpu_sum / static_cast<double>(cpu_ns.size())) / 1000.0;
    return error.empty();
}

bool parse_sample_points(std::string_view spec, std::vector<float>& xyz) {
    xyz.clear();
    std::size_t pos = 0;
    while (pos <= spec.size()) {
        const std::size_t sep = spec.find(';', pos);
        const std::string_view part = sep == std::string_view::npos ? spec.substr(pos) : spec.substr(pos, sep - pos);
        if (part.empty()) return false;
        schema::Vec3 v{};
        const std::string tok(part);
        if (!vec3(tok, v)) return false;
        xyz.push_back(v.x);
        xyz.push_back(v.y);
        xyz.push_back(v.z);
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
    }
    return !xyz.empty();
}

bool holes_pass(const HolesReport& h) {
    return h.cut_quads > 0 && h.hole_chunks >= 1 && h.footprint > 0 && h.open == h.footprint && h.open_outside == 0 && h.far_level > 0 && h.far_footprint > 0 && h.far_open == h.far_footprint && h.prepass_open == h.prepass_footprint && h.prepass_footprint > 0 && h.prepass_outside == 0 &&
           h.receiver_lit * 10 >= h.receiver * 9 && h.control_lit * 100 <= h.receiver;
}

int render_command(std::span<const std::string_view> args) {
    const bool json = flag(args, "--json");
    std::vector<std::string> pos;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i].starts_with("--")) {
            static constexpr std::string_view kFlags[] = {"--json", "--no-lod", "--no-shadows", "--off", "--levels", "--cracks", "--normals", "--twin", "--leaks", "--timing", "--sample-cost", "--holes", "--surface", "--no-layers", "--relief", "--no-relief", "--no-normal-maps", "--no-mask-maps", "--no-stochastic", "--unorm", "--colour-map-unorm", "--specular-off", "--stochastic"};
            if (std::find(std::begin(kFlags), std::end(kFlags), args[i]) == std::end(kFlags)) ++i;
            continue;
        }
        pos.emplace_back(args[i]);
    }
    std::string error;
    WorldTiles tiles;
    // the platform profile's or quality tier's shaders and renderer values (deck: low tier settings with desktop shaders)
    const std::string profile = option(args, "--profile", "");
    std::string tier = option(args, "--tier", "");
    rn::RenderSettings base;
    if (!option(args, "--hole-chunk", "").empty() && !flag(args, "--holes")) { std::printf("--hole-chunk goes with --holes\n"); return 2; }
    if (flag(args, "--sample-cost") && !flag(args, "--timing")) { std::printf("--sample-cost goes with --timing\n"); return 2; }
    if (flag(args, "--stochastic") && flag(args, "--no-stochastic")) { std::printf("--stochastic and --no-stochastic cannot be combined\n"); return 2; }
    const std::string sample_at_arg = option(args, "--sample-at", "");
    std::vector<float> sample_at_xyz;
    if (flag(args, "--sample-at") && (!has_option(args, "--sample-at") || !parse_sample_points(sample_at_arg, sample_at_xyz))) {
        std::printf("--sample-at takes \"x,y,z[;x,y,z...]\"\n");
        return 2;
    }
    const std::string previous_profile = shaders::default_profile();
    struct Restore { std::string p; ~Restore() { shaders::set_default_profile(p); } } restore{previous_profile};
    if (!tier.empty()) {
        constexpr std::string_view kTiers[] = {"low", "medium", "high", "deck"};
        tier = core::named_choice(kTiers, tier);
        if (tier.empty()) { std::printf("--tier takes low, medium, high or deck\n"); return 2; }
        const std::string effective_profile = !profile.empty() ? profile : (tier == "low" ? "low" : "desktop");
        if (effective_profile != "low" && effective_profile != "desktop" && effective_profile != "deck") { std::printf("--profile takes desktop, low or deck\n"); return 2; }
        shaders::set_default_profile(effective_profile == "low" ? "low" : "desktop");
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier == "deck" ? "low" : tier), base, issues);
    } else if (!profile.empty()) {
        if (profile != "low" && profile != "desktop" && profile != "deck") { std::printf("--profile takes desktop, low or deck\n"); return 2; }
        shaders::set_default_profile(profile == "low" ? "low" : "desktop");
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_profile_defaults(profile), base, issues);
    }
    if (flag(args, "--no-mask-maps")) base.terrain_mask_maps = false;
    if (flag(args, "--stochastic")) base.terrain_stochastic = true;
    if (flag(args, "--no-stochastic")) base.terrain_stochastic = false;
    scene::Project project;
    bool has_project = false;
    std::string project_assets_dir;
    const std::string synthetic = option(args, "--synthetic", "");
    if (!synthetic.empty()) {
        const auto n = static_cast<std::uint32_t>(std::strtoul(synthetic.c_str(), nullptr, 10));
        const auto paint = static_cast<std::uint32_t>(std::strtoul(option(args, "--paint", "0").c_str(), nullptr, 10));
        if (n == 0 || paint > kCutQuad || !tiles.open_synthetic(n, n, 512, 513, 1, error, paint)) { std::printf("%s\n", error.empty() ? "--synthetic takes the chunks per axis, --paint at most 255 layers" : error.c_str()); return 2; }
    } else {
        if (pos.size() < 2) { std::printf("name the project and the world, or --synthetic <n>\n"); return 2; }
        if (!project.open(pos[0], error) || !tiles.open(project, pos[1], error)) { std::printf("%s\n", error.c_str()); return 2; }
        has_project = true;
        project_assets_dir = platform::join(std::string(project.folder()), "assets");
    }
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) { std::printf("%s\n", error.c_str()); return 1; }
    Object report;
    bool ok = true;
    const scene::WorldGrid& g = tiles.grid();
    if (flag(args, "--cracks")) {
        CrackOptions o;
        o.borders = static_cast<std::uint32_t>(std::strtoul(option(args, "--borders", "0").c_str(), nullptr, 10));
        o.seed = std::strtoull(option(args, "--seed", "1").c_str(), nullptr, 10);
        CrackReport c;
        if (!check_cracks(*dev, tiles, o, c, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && c.cracks == 0 && c.ridge_cracks == 0 && c.failures.empty();
        core::json::Array pv;
        for (const std::uint32_t v : c.pair_views) pv.push_back(whole(v));
        core::json::Array fails;
        for (const std::string& f : c.failures) fails.push_back(Value(f));
        report.emplace_back("cracks", Value(Object{{"borders", whole(c.borders)}, {"views", whole(c.views)}, {"pairs_matched", whole(c.pairs_matched)}, {"pair_views", Value(std::move(pv))}, {"covered", whole(c.covered)}, {"crack_pixels", whole(c.cracks)}, {"silhouette_pixels", whole(c.silhouette)}, {"seconds", Value(c.seconds)}, {"failures", Value(std::move(fails))},
                                                       {"ridge", Value(Object{{"tiles", whole(c.ridge_tiles)}, {"long_chains_x", whole(c.ridge_long_chains[0])}, {"long_chains_z", whole(c.ridge_long_chains[1])}, {"two_apart", whole(c.ridge_two_apart)},
                                                                              {"covered", whole(c.ridge_covered)}, {"crack_pixels", whole(c.ridge_cracks)}, {"silhouette_pixels", whole(c.ridge_silhouette)}})}}));
        if (!json) std::printf("cracks: %u borders at a seeded level pair and %u pair views (L / L + 1, L = 0..5), %u of %u views showed their pair; %llu pixels both uniform views cover, %llu crack pixels, %llu silhouette pixels; %.1f s\n", c.borders, c.views - c.borders, c.pairs_matched, c.views,
                               static_cast<unsigned long long>(c.covered), static_cast<unsigned long long>(c.cracks), static_cast<unsigned long long>(c.silhouette), c.seconds);
        if (!json) std::printf("ridge view: %u tiles, border vertices through two levels or more %u on x and %u on z, %u node edges two levels apart; %llu pixels both uniform views cover, %llu crack pixels, %llu silhouette pixels\n", c.ridge_tiles,
                               c.ridge_long_chains[0], c.ridge_long_chains[1], c.ridge_two_apart, static_cast<unsigned long long>(c.ridge_covered), static_cast<unsigned long long>(c.ridge_cracks), static_cast<unsigned long long>(c.ridge_silhouette));
        for (const std::string& f : c.failures) if (!json) std::printf("  %s\n", f.c_str());
    }
    if (flag(args, "--normals")) {
        NormalsReport n;
        const std::uint32_t block = std::min({4u, g.count_x, g.count_z});
        if (!check_normals(*dev, tiles, (g.count_x - block) / 2, (g.count_z - block) / 2, block, n, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && n.gpu_cpu_unequal == 0 && n.sides_unequal == 0;
        report.emplace_back("normals", Value(Object{{"samples", whole(n.samples)}, {"gpu_cpu_unequal", whole(n.gpu_cpu_unequal)}, {"sides_unequal", whole(n.sides_unequal)}}));
        if (!json) std::printf("normals: %u shared samples (both tiles), %u shader normals off the CPU model's bits, %u border samples whose two tiles differ\n", n.samples, n.gpu_cpu_unequal, n.sides_unequal);
    }
    if (flag(args, "--twin")) {
        TwinReport t;
        auto layers = static_cast<std::uint32_t>(std::strtoul(option(args, "--twin-layers", "0").c_str(), nullptr, 10));
        TerrainMaterial m;
        if (!option(args, "--layers", "").empty() && !load_material(args, tiles, base, m, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!m.layers.empty()) layers = static_cast<std::uint32_t>(m.layers.size());
        if (!compare_twin_tiles(*dev, 640, 360, t, error, layers, 600, m.layers.empty() ? nullptr : &m.layers)) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && t.max_difference <= 1;
        report.emplace_back("twin", Value(Object{{"layers", whole(layers)}, {"max_difference", whole(t.max_difference)}, {"differing_bytes", whole(t.differing)}}));
        if (!json) std::printf("twin tiles: 2 x 2 tiles of 513 against one of 1025, lit with shadows, %u layers, 640 x 360: the largest difference %u of 255, %llu bytes differ\n", layers, t.max_difference, static_cast<unsigned long long>(t.differing));
    }
    if (flag(args, "--surface")) {
        TerrainMaterial m;
        if (!load_material(args, tiles, base, m, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (m.layers.empty()) { std::printf("--surface needs --layers\n"); return 2; }
        SurfaceBorderReport b;
        const std::uint32_t block = std::min({3u, g.count_x, g.count_z});
        if (!check_surface_borders(*dev, tiles, m, (g.count_x - block) / 2, (g.count_z - block) / 2, block, 7, b, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && b.unequal == 0;
        report.emplace_back("surface", Value(Object{{"points", whole(b.points)}, {"mips", whole(b.mips)}, {"unequal", whole(b.unequal)}, {"largest", Value(static_cast<double>(b.largest))}}));
        if (!json) std::printf("layer blend at the borders: %u points from both tiles at mips 0 to %u, %u values unequal (largest %g)\n", b.points, b.mips - 1, b.unequal, static_cast<double>(b.largest));
    }
    if (flag(args, "--holes")) {
        HolesReport h;
        const std::string chunk = option(args, "--hole-chunk", "");
        unsigned hx = 0, hz = 0;
        if (!chunk.empty() && (std::sscanf(chunk.c_str(), "%u_%u", &hx, &hz) != 2 || hx >= g.count_x || hz >= g.count_z)) { std::printf("--hole-chunk takes a chunk key of the world such as 022_026\n"); return 2; }
        if (!(chunk.empty() ? check_holes(*dev, 256, h, error) : check_holes(*dev, tiles, hx, hz, 256, h, error))) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && holes_pass(h);
        report.emplace_back("holes", Value(Object{{"cut_quads", whole(h.cut_quads)}, {"hole_chunks", whole(h.hole_chunks)}, {"hole_nodes", whole(h.hole_nodes)}, {"hole_draws", whole(h.hole_draws)}, {"footprint", whole(h.footprint)}, {"open", whole(h.open)}, {"open_outside", whole(h.open_outside)},
                                                   {"far_level", whole(h.far_level)}, {"far_footprint", whole(h.far_footprint)}, {"far_open", whole(h.far_open)}, {"prepass_footprint", whole(h.prepass_footprint)}, {"prepass_open", whole(h.prepass_open)}, {"prepass_outside", whole(h.prepass_outside)}, {"receiver", whole(h.receiver)}, {"receiver_lit", whole(h.receiver_lit)}, {"control_lit", whole(h.control_lit)}}));
        if (!json) std::printf("holes: %u cut quads, the holes variant on %u chunk (%u nodes, %u draws over the passes); forward %llu of %llu footprint pixels open, %llu open elsewhere; from 300 m higher at level %u %llu of %llu; prepass %llu of %llu open, %llu elsewhere; casters: %llu of %llu receiver pixels lit, %llu with the casters uncut\n",
                               h.cut_quads, h.hole_chunks, h.hole_nodes, h.hole_draws, static_cast<unsigned long long>(h.open), static_cast<unsigned long long>(h.footprint), static_cast<unsigned long long>(h.open_outside), h.far_level, static_cast<unsigned long long>(h.far_open), static_cast<unsigned long long>(h.far_footprint), static_cast<unsigned long long>(h.prepass_open), static_cast<unsigned long long>(h.prepass_footprint), static_cast<unsigned long long>(h.prepass_outside),
                               static_cast<unsigned long long>(h.receiver_lit), static_cast<unsigned long long>(h.receiver), static_cast<unsigned long long>(h.control_lit));
    }
    if (flag(args, "--leaks")) {
        LeakReport l;
        if (!check_grazing_leaks(*dev, 512, l, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ok = ok && l.leaks == 0 && l.shadowed > 0 && l.offview_leaks == 0 && l.offview_shadowed > 0 && l.cascade_leaks == 0 && l.cascade_shadowed > 0;
        report.emplace_back("leaks", Value(Object{{"shadowed", whole(l.shadowed)}, {"leaks", whole(l.leaks)}, {"offview_shadowed", whole(l.offview_shadowed)}, {"offview_leaks", whole(l.offview_leaks)}, {"cascade_shadowed", whole(l.cascade_shadowed)}, {"cascade_leaks", whole(l.cascade_leaks)}, {"cascades", whole(l.cascades)}, {"border_levels", Value(core::json::Array{whole(l.border_level_fine), whole(l.border_level_coarse)})}}));
        if (!json) std::printf("grazing sun at 5 degrees: %llu pixels inside the ridge's shadow, %llu lit (leaks); the ridge crosses the border at levels %u / %u; the ridge out of view: %llu in its shadow, %llu lit; in perspective over %u cascades: %llu in its shadow, %llu lit\n", static_cast<unsigned long long>(l.shadowed), static_cast<unsigned long long>(l.leaks), l.border_level_fine, l.border_level_coarse, static_cast<unsigned long long>(l.offview_shadowed), static_cast<unsigned long long>(l.offview_leaks), l.cascades, static_cast<unsigned long long>(l.cascade_shadowed), static_cast<unsigned long long>(l.cascade_leaks));
    }
    const std::string out = option(args, "--out", "");
    const bool timing = flag(args, "--timing");
    const bool sample_cost = flag(args, "--sample-cost");
    if (!out.empty() || timing || !sample_at_xyz.empty()) {
        std::uint32_t width = 1920, height = 1080;
        (void)std::sscanf(option(args, "--size", "1920x1080").c_str(), "%ux%u", &width, &height);
        const float cx = static_cast<float>(g.origin_x + g.cell * g.count_x / 2.0), cz = static_cast<float>(g.origin_z + g.cell * g.count_z / 2.0);
        schema::Vec3 eye{cx - 900, 300, cz - 700}, target{cx, 30, cz};
        (void)vec3(option(args, "--eye", ""), eye);
        (void)vec3(option(args, "--target", ""), target);
        const auto slots = static_cast<std::uint32_t>(std::strtoul(option(args, "--slots", "64").c_str(), nullptr, 10));
        const float radius = std::strtof(option(args, "--radius", "4096").c_str(), nullptr);
        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
        TerrainMaterial material;
        if (!load_material(args, tiles, base, material, error, project_assets_dir)) { std::printf("%s\n", error.c_str()); return 1; }
        const rn::TextureStore::DerivedSource prev_derived = rnd.textures().derived_source();
        std::unique_ptr<assets::Database> surface_db;
        bool installed_derived = false;
        if (has_project && !material.surface_material.empty()) {
            surface_db = std::make_unique<assets::Database>(project.resolved_root());
            if (surface_db->open()) {
                surface_db->ensure_indexed();
                const rn::ProjectTextureLoaders loaders = rn::project_texture_loaders(*surface_db, rnd);
                material.surface_texture_load = loaders.load;
                material.surface_texture_import_load = loaders.load_import;
                if (!prev_derived) {
                    rnd.textures().set_derived_source(rn::project_derived_source(*surface_db, rnd.textures()));
                    installed_derived = true;
                }
            }
        }
        std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), g, slots, material, error);
        if (installed_derived) rnd.textures().set_derived_source(prev_derived);
        if (tr == nullptr || !fill(*tr, tiles, eye, radius, slots, error)) { std::printf("%s\n", error.c_str()); return 1; }
        tr->set_level_tint(flag(args, "--levels"));
        if (has_option(args, "--patches")) {
            std::vector<rn::GroundPatchDraw> patches;
            if (!load_patches(option(args, "--patches", ""), rnd, patches, error)) { std::printf("%s\n", error.c_str()); return 2; }
            rnd.set_ground_patches(std::move(patches));
        }
        detail::Stage stage;
        schema::Vec3 sun{-0.55f, -0.42f, -0.72f};
        if (!option(args, "--sun", "").empty() && (!vec3(option(args, "--sun", ""), sun) || (sun.x == 0 && sun.y == 0 && sun.z == 0))) { std::printf("--sun takes the direction the light travels, x,y,z, not zero\n"); return 2; }
        detail::stage_view(stage, schema::Color{0.45f, 0.58f, 0.78f, 1}, 60.0f, 24000.0f, sun);
        detail::aim(stage, eye, target);
        rn::RenderSettings s = base;
        s.width = width; s.height = height;
        s.shadow_distance = std::strtof(option(args, "--shadow-distance", "1500").c_str(), nullptr);
        s.terrain_relief = (base.terrain_relief || flag(args, "--relief")) && !flag(args, "--no-relief");
        if (s.terrain_relief && base.terrain_relief_detail <= 1) s.terrain_relief_detail = 8;
        s.terrain_lod_distance = std::strtof(option(args, "--lod-distance", std::to_string(base.terrain_lod_distance).c_str()).c_str(), nullptr);
        s.terrain_colour_distance = std::strtof(option(args, "--colour-distance", std::to_string(base.terrain_colour_distance).c_str()).c_str(), nullptr);
        s.terrain_layers = !flag(args, "--no-layers");
        s.terrain_normal_maps = base.terrain_normal_maps && !flag(args, "--no-normal-maps");
        s.terrain_stochastic = (base.terrain_stochastic || flag(args, "--stochastic")) && !flag(args, "--no-stochastic");
        s.terrain_lod = !flag(args, "--no-lod");
        s.terrain_shadows = !flag(args, "--no-shadows");
        s.terrain = !flag(args, "--off");
        if (!out.empty()) {
            std::vector<std::uint8_t> pixels;
            for (int f = 0; f < 2 || (s.terrain_relief && !tr->relief_settled() && f < 600); ++f) if (!rnd.render_to_image(stage.world, s, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
            assets::Image img;
            img.width = width; img.height = height; img.pixels = std::move(pixels);
            if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
            if (!json) std::printf("wrote %s (%ux%u, %u chunks resident, %u nodes drawn)\n", out.c_str(), width, height, tr->stats().resident, tr->stats().camera_nodes);
        }
        if (timing) {
            const auto frames = static_cast<std::uint32_t>(std::strtoul(option(args, "--frames", "120").c_str(), nullptr, 10));
            Cost on, off;
            rn::RenderSettings without = s;
            without.terrain = false;
            if (!measure(*dev, rnd, *tr, stage.world, s, frames, on, error)) { std::printf("%s\n", error.c_str()); return 1; }
            const TerrainStats st = tr->stats();
            if (!measure(*dev, rnd, *tr, stage.world, without, frames, off, error)) { std::printf("%s\n", error.c_str()); return 1; }
            core::json::Array levels;
            for (const std::uint32_t v : st.per_level) levels.push_back(whole(v));
            report.emplace_back("timing", Value(Object{{"width", whole(width)}, {"height", whole(height)}, {"frames", whole(frames)}, {"resident", whole(st.resident)}, {"camera_nodes", whole(st.camera_nodes)}, {"shadow_nodes", whole(st.shadow_nodes)},
                                                        {"per_level", Value(std::move(levels))}, {"vertices", whole(st.vertices)}, {"gpu_frame_ms", Value(on.frame_gpu)}, {"gpu_shadows_ms", Value(on.shadows_gpu)}, {"gpu_forward_ms", Value(on.forward_gpu)},
                                                        {"gpu_frame_off_ms", Value(off.frame_gpu)}, {"gpu_shadows_off_ms", Value(off.shadows_gpu)}, {"gpu_forward_off_ms", Value(off.forward_gpu)}, {"select_cpu_ms", Value(on.select_cpu)},
                                                        {"record_cpu_ms", Value(on.record_cpu)}, {"gpu_bytes", whole(st.gpu_bytes)}, {"slots", whole(st.slots)}, {"hole_nodes", whole(st.hole_nodes)}, {"relief_nodes", whole(st.relief_nodes)}, {"relief_bytes", whole(st.relief_bytes)},
                                                        {"layers", whole(st.layers)}, {"layer_size", whole(st.layer_size)}, {"layer_bytes", whole(st.layer_bytes)}, {"mask_layers", whole(st.mask_layers)}, {"mask_bytes", whole(st.mask_bytes)},
                                                        {"colour_bytes", whole(st.colour_bytes)}, {"surface_bytes", whole(st.surface_bytes)}, {"encode_ms", Value(st.encode_ms)}}));
            if (!json) std::printf("timing %ux%u, %u frames: %u chunks resident, %u camera nodes, %u shadow nodes; GPU frame %.3f ms (terrain off %.3f), shadows %.3f (%.3f), forward %.3f (%.3f); CPU selection %.3f ms, frame recording %.3f ms; GPU bytes %llu in %u slots; %u layers of %u texels, %llu bytes, encoded in %.0f ms; colour map %llu bytes\n",
                                   width, height, frames, st.resident, st.camera_nodes, st.shadow_nodes, on.frame_gpu, off.frame_gpu, on.shadows_gpu, off.shadows_gpu, on.forward_gpu, off.forward_gpu, on.select_cpu, on.record_cpu,
                                   static_cast<unsigned long long>(st.gpu_bytes), st.slots, st.layers, st.layer_size, static_cast<unsigned long long>(st.layer_bytes), st.encode_ms, static_cast<unsigned long long>(st.colour_bytes));
            if (sample_cost) {
                const std::array<std::uint32_t, 2> scaled = rn::render_scale_size(s, width, height);
                rn::RenderSettings px_s = detail::check_settings(scaled[0], scaled[1]);
                px_s.shadows = false;
                px_s.terrain_lod = s.terrain_lod;
                px_s.terrain_lod_distance = s.terrain_lod_distance;
                px_s.terrain_layers = s.terrain_layers;
                px_s.terrain_normal_maps = s.terrain_normal_maps;
                px_s.terrain_mask_maps = s.terrain_mask_maps;
                px_s.terrain_stochastic = s.terrain_stochastic;
                px_s.terrain_colour_distance = s.terrain_colour_distance;
                px_s.terrain = true;
                auto* cam = stage.world.get<rn::Camera>(stage.camera);
                const schema::Color saved_bg = cam != nullptr ? cam->clear_color : schema::Color{};
                if (cam != nullptr) cam->clear_color = detail::kClearColor;
                std::vector<std::uint8_t> terr_px;
                if (!rnd.render_to_image(stage.world, px_s, terr_px, error)) { std::printf("%s\n", error.c_str()); return 1; }
                std::uint64_t terrain_pixels = 0;
                for (std::size_t i = 0; i + 3 < terr_px.size(); i += 4)
                    if (!(terr_px[i] > 240 && terr_px[i + 1] < 15 && terr_px[i + 2] > 240)) ++terrain_pixels;

                const schema::Vec3 cam_z = detail::unit({eye.x - target.x, eye.y - target.y, eye.z - target.z});
                const schema::Vec3 cam_x = detail::unit(detail::cross({0.0f, 1.0f, 0.0f}, cam_z));
                const schema::Vec3 cam_y = detail::cross(cam_z, cam_x);
                const float slab_d = 4.0f;
                const float half_h = static_cast<float>(static_cast<double>(slab_d) * core::detmath::tan(30.0 * (3.14159265358979323846 / 180.0)));
                const float half_w = half_h * (static_cast<float>(width) / static_cast<float>(height));
                const auto slab_pt = [&](float u, float v) -> assets::Vec3 {
                    return {eye.x - cam_z.x * slab_d + cam_x.x * u + cam_y.x * v,
                            eye.y - cam_z.y * slab_d + cam_x.y * u + cam_y.y * v,
                            eye.z - cam_z.z * slab_d + cam_x.z * u + cam_y.z * v};
                };
                assets::MeshPrimitive slab;
                slab.positions = {slab_pt(-half_w, -half_h), slab_pt(half_w, -half_h), slab_pt(half_w, 0.0f), slab_pt(-half_w, 0.0f)};
                slab.normals = {4, {cam_z.x, cam_z.y, cam_z.z}};
                slab.uv0 = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
                slab.indices = {0, 1, 2, 0, 2, 3};
                const std::uint32_t slab_mesh = rnd.meshes().add_primitive("terrain-sample-cost-slab", slab);

                const char* const_graph_src = R"({
  "format": "jage-shadergraph", "version": 1, "name": "SampleCostConst", "kind": "shader",
  "target": { "material": "unlit", "surface": "opaque", "render_face": "both", "alpha_clip": false },
  "fragment_blocks": ["b1"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" }, "inputs": { "0": { "value": [0.0, 1.0, 1.0] } } }
  ],
  "edges": []
})";
                const char* sample_graph_src = R"({
  "format": "jage-shadergraph", "version": 1, "name": "SampleCostNode", "kind": "shader",
  "target": { "material": "unlit", "surface": "opaque", "render_face": "both", "alpha_clip": false },
  "properties": [
    { "id": "p_reach", "name": "Reach", "reference": "_Reach", "type": "float", "value": [0.0], "exposed": true, "declaration": "per_material" }
  ],
  "fragment_blocks": ["b1"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" } },
    { "id": "n_pos", "kind": "Position", "settings": { "space": "world" } },
    { "id": "n_r", "kind": "Property", "settings": { "property": "p_reach" } },
    { "id": "n_ts", "kind": "TerrainSurfaceAtPosition", "settings": { "footprint": "pixel" } },
    { "id": "n_cf", "kind": "CustomFunction", "settings": {
        "source_type": "string", "function": "SampleCostCombine",
        "body": "OutColor = Albedo + NormalWS * 0.01 + float3(Smoothness, Height * 0.001, Valid) * 0.01;",
        "inputs": [
          { "id": 0, "name": "Albedo", "type": "vector3" },
          { "id": 1, "name": "NormalWS", "type": "vector3" },
          { "id": 2, "name": "Smoothness", "type": "float" },
          { "id": 3, "name": "Height", "type": "float" },
          { "id": 4, "name": "Valid", "type": "float" }
        ],
        "outputs": [ { "id": 5, "name": "OutColor", "type": "vector3" } ]
      }
    }
  ],
  "edges": [
    { "from": ["n_pos", 0], "to": ["n_ts", 13] },
    { "from": ["n_r", 0], "to": ["n_ts", 14] },
    { "from": ["n_ts", 1], "to": ["n_cf", 0] },
    { "from": ["n_ts", 2], "to": ["n_cf", 1] },
    { "from": ["n_ts", 3], "to": ["n_cf", 2] },
    { "from": ["n_ts", 0], "to": ["n_cf", 3] },
    { "from": ["n_ts", 4], "to": ["n_cf", 4] },
    { "from": ["n_cf", 5], "to": ["b1", 0] }
  ]
})";
                Value j_const, j_sample;
                core::json::ParseError jerr;
                shadergraph::Graph g_const, g_sample;
                if (!core::json::parse(const_graph_src, j_const, jerr) || !core::json::parse(sample_graph_src, j_sample, jerr)) {
                    std::printf("%s\n", jerr.message.c_str());
                    return 1;
                }
                if (!g_const.from_json(j_const, error) || !g_sample.from_json(j_sample, error)) {
                    std::printf("%s\n", error.c_str());
                    return 1;
                }
                shadergraph::GenerateOptions gopts;
                std::vector<std::string> gissues;
                const Value mat_zero(Object{{"properties", Value(Object{{"_Reach", Value(0.0)}})}});
                const Value mat_reach(Object{{"properties", Value(Object{{"_Reach", Value(0.25)}})}});
                const std::uint32_t m_const = rn::add_graph_material(rnd.materials(), rnd.textures(), "terrain-sample-cost-const", g_const, "terrain-sample-cost-const", Value(Object{}), {}, gopts, gissues);
                const std::uint32_t m_zero = rn::add_graph_material(rnd.materials(), rnd.textures(), "terrain-sample-cost-zero", g_sample, "terrain-sample-cost-node", mat_zero, {}, gopts, gissues);
                const std::uint32_t m_reach = rn::add_graph_material(rnd.materials(), rnd.textures(), "terrain-sample-cost-reach", g_sample, "terrain-sample-cost-node", mat_reach, {}, gopts, gissues);
                if (m_const == 0u || m_zero == 0u || m_reach == 0u) { std::printf("could not build sample-cost graph materials\n"); return 1; }

                rnd.bind_mesh(884001, slab_mesh);
                rnd.bind_material(884011, m_const);
                rnd.bind_material(884012, m_zero);
                rnd.bind_material(884013, m_reach);
                const ecs::Entity slab_e = stage.world.create<scene::Transform, rn::MeshRenderer>();
                auto* slab_mr = stage.world.get<rn::MeshRenderer>(slab_e);
                slab_mr->mesh.id = 884001;
                slab_mr->material.id = 884011;
                slab_mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
                stage.world.advance_tick();

                std::vector<std::uint8_t> slab_px;
                if (!rnd.render_to_image(stage.world, px_s, slab_px, error)) { std::printf("%s\n", error.c_str()); return 1; }
                std::uint64_t slab_pixels = 0;
                for (std::size_t i = 0; i + 3 < slab_px.size(); i += 4)
                    if (slab_px[i] < 15 && slab_px[i + 1] > 240 && slab_px[i + 2] > 240) ++slab_pixels;
                if (cam != nullptr) cam->clear_color = saved_bg;
                if (slab_pixels == 0) { std::printf("sample-cost: slab covered 0 pixels\n"); return 1; }

                double fwd_ms[4] = {};
                double block_cpu_us = 0.0;
                std::uint64_t sample_bytes = 0;
                if (!measure_sample_modes(*dev, rnd, *tr, stage.world, slab_e, 884011, 884012, 884013, s, frames, fwd_ms, block_cpu_us, sample_bytes, error)) {
                    std::printf("%s\n", error.c_str());
                    return 1;
                }
                const double terr_fwd_ms = std::max(0.0, on.forward_gpu - off.forward_gpu);
                const double terr_ns_px = terrain_pixels > 0 ? terr_fwd_ms * 1e6 / static_cast<double>(terrain_pixels) : 0.0;
                const double colour_ns = slab_pixels > 0 ? (fwd_ms[1] - fwd_ms[0]) * 1e6 / static_cast<double>(slab_pixels) : 0.0;
                const double full_ns = slab_pixels > 0 ? (fwd_ms[2] - fwd_ms[0]) * 1e6 / static_cast<double>(slab_pixels) : 0.0;
                const double reach_ns = slab_pixels > 0 ? (fwd_ms[3] - fwd_ms[0]) * 1e6 / static_cast<double>(slab_pixels) : 0.0;

                report.emplace_back("sample_cost", Value(Object{
                    {"width", whole(width)}, {"height", whole(height)}, {"render_width", whole(scaled[0])}, {"render_height", whole(scaled[1])},
                    {"frames", whole(frames)}, {"slab_pixels", whole(slab_pixels)}, {"terrain_pixels", whole(terrain_pixels)},
                    {"sample_bytes", whole(sample_bytes)}, {"block_cpu_us", Value(block_cpu_us)},
                    {"const_forward_ms", Value(fwd_ms[0])}, {"colour_forward_ms", Value(fwd_ms[1])},
                    {"full_forward_ms", Value(fwd_ms[2])}, {"reach_forward_ms", Value(fwd_ms[3])},
                    {"colour_ns_per_sample", Value(colour_ns)}, {"full_ns_per_sample", Value(full_ns)}, {"reach_ns_per_sample", Value(reach_ns)},
                    {"terrain_forward_ms", Value(terr_fwd_ms)}, {"terrain_ns_per_pixel", Value(terr_ns_px)}
                }));
                if (!json) std::printf("sample-cost %ux%u (render %ux%u), %u frames: slab %llu px, terrain %llu px; forward ms const=%.3f colour=%.3f full=%.3f reach=%.3f; ns/sample colour=%.3f full=%.3f reach=%.3f (terrain=%.3f ns/px); block=%llu B (%.2f us CPU)\n",
                                       width, height, scaled[0], scaled[1], frames, static_cast<unsigned long long>(slab_pixels), static_cast<unsigned long long>(terrain_pixels),
                                       fwd_ms[0], fwd_ms[1], fwd_ms[2], fwd_ms[3],
                                       colour_ns, full_ns, reach_ns, terr_ns_px, static_cast<unsigned long long>(sample_bytes), block_cpu_us);
            }
        }
        if (!sample_at_xyz.empty()) {
            std::vector<float> sample_out;
            if (!tr->read_sample_at(sample_at_xyz, 0.0f, sample_out, error)) { std::printf("%s\n", error.c_str()); return 1; }
            const std::size_t n_pts = sample_at_xyz.size() / 3u;
            core::json::Array pts_json;
            for (std::size_t i = 0; i < n_pts; ++i) {
                const std::size_t b = i * 10u;
                const int src = core::saturate_cast<int>(sample_out[b]);
                const int terr_flag = src != 0 ? 1 : 0;
                const int valid_flag = sample_out[b + 9u] != 0.0f ? 1 : 0;
                pts_json.push_back(Value(Object{
                    {"position", Value(core::json::Array{Value(static_cast<double>(sample_at_xyz[i * 3u])), Value(static_cast<double>(sample_at_xyz[i * 3u + 1u])), Value(static_cast<double>(sample_at_xyz[i * 3u + 2u]))})},
                    {"source", Value(static_cast<std::int64_t>(src))},
                    {"terrain", Value(static_cast<std::int64_t>(terr_flag))},
                    {"valid", Value(static_cast<std::int64_t>(valid_flag))},
                    {"height", Value(static_cast<double>(sample_out[b + 1u]))},
                    {"albedo", Value(core::json::Array{Value(static_cast<double>(sample_out[b + 2u])), Value(static_cast<double>(sample_out[b + 3u])), Value(static_cast<double>(sample_out[b + 4u]))})},
                    {"normal_ws", Value(core::json::Array{Value(static_cast<double>(sample_out[b + 5u])), Value(static_cast<double>(sample_out[b + 6u])), Value(static_cast<double>(sample_out[b + 7u]))})},
                    {"smoothness", Value(static_cast<double>(sample_out[b + 8u]))}
                }));
                if (!json) std::printf("sample_at (%.3f, %.3f, %.3f): source=%d terrain=%d valid=%d height=%.4f albedo=(%.4f, %.4f, %.4f) normal=(%.4f, %.4f, %.4f) smoothness=%.4f\n",
                                       static_cast<double>(sample_at_xyz[i * 3u]), static_cast<double>(sample_at_xyz[i * 3u + 1u]), static_cast<double>(sample_at_xyz[i * 3u + 2u]),
                                       src, terr_flag, valid_flag, static_cast<double>(sample_out[b + 1u]),
                                       static_cast<double>(sample_out[b + 2u]), static_cast<double>(sample_out[b + 3u]), static_cast<double>(sample_out[b + 4u]),
                                       static_cast<double>(sample_out[b + 5u]), static_cast<double>(sample_out[b + 6u]), static_cast<double>(sample_out[b + 7u]),
                                       static_cast<double>(sample_out[b + 8u]));
            }
            report.emplace_back("sample_at", Value(std::move(pts_json)));
        }
    }
    if (json) std::printf("%s\n", core::json::write(Value(std::move(report))).c_str());
    return ok ? 0 : 1;
}

// terrain/render: the twin tiles equal at 160 x 90 and one border at each pair L / L + 1 without a crack, where a GPU exists
bool probe_render() {
    std::string error;
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) return true;
    TwinReport t;
    if (!compare_twin_tiles(*dev, 160, 90, t, error) || t.max_difference > 1) { core::emit(core::Severity::Error, "terrain", "terrain/render: twin tiles " + (error.empty() ? std::to_string(t.max_difference) + " levels apart" : error)); return false; }
    WorldTiles tiles;
    CrackOptions o;
    o.width = 192; o.height = 108; o.borders = 1;
    CrackReport c;
    if (!tiles.open_synthetic(2, 1, 512, 513, 1, error) || !check_cracks(*dev, tiles, o, c, error) || c.cracks != 0 || c.ridge_cracks != 0 || !c.failures.empty()) {
        core::emit(core::Severity::Error, "terrain", "terrain/render: " + (error.empty() ? std::to_string(c.cracks) + " crack pixels" + (c.failures.empty() ? std::string() : ", " + c.failures.front()) : error));
        return false;
    }
    return true;
}

// terrain/render-off: off draws nothing, the LOD off draws each chunk's coarsest nodes whole, shadows off casts none
bool probe_render_off() {
    std::string error;
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) return true;
    WorldTiles tiles;
    rn::Renderer rnd(*dev);
    if (!tiles.open_synthetic(2, 2, 512, 513, 1, error) || !rnd.init(error)) { core::emit(core::Severity::Error, "terrain", "terrain/render-off: " + error); return false; }
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, TerrainMaterial{}, error);
    if (tr == nullptr || !fill(*tr, tiles, {512, 0, 512}, 4096, 4, error)) { core::emit(core::Severity::Error, "terrain", "terrain/render-off: " + error); return false; }
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 50.0f, 4000.0f);
    detail::aim(stage, {200, 200, 200}, {600, 0, 600});
    rn::RenderSettings s = detail::check_settings(96, 54);
    std::vector<std::uint8_t> px;
    bool ok = rnd.render_to_image(stage.world, s, px, error);
    const std::uint32_t lod_nodes = tr->stats().camera_nodes, shadow_nodes = tr->stats().shadow_nodes;
    s.terrain_lod = false;
    ok = ok && rnd.render_to_image(stage.world, s, px, error);
    const std::uint32_t coarse = tr->stats().camera_nodes, coarse_level = tr->stats().per_level[kMaxLevels - 1];
    s.terrain_lod = true;
    s.terrain_shadows = false;
    ok = ok && rnd.render_to_image(stage.world, s, px, error);
    const std::uint32_t no_casters = tr->stats().shadow_nodes;
    s.terrain = false;
    ok = ok && rnd.render_to_image(stage.world, s, px, error);
    const std::uint32_t off = tr->stats().camera_nodes;
    if (!ok || lod_nodes <= coarse || coarse != coarse_level || shadow_nodes == 0 || no_casters != 0 || off != 0) {
        core::emit(core::Severity::Error, "terrain", "terrain/render-off: nodes " + std::to_string(lod_nodes) + " with the LOD, " + std::to_string(coarse) + " without (" + std::to_string(coarse_level) + " coarsest), shadow nodes " + std::to_string(shadow_nodes) + " and " + std::to_string(no_casters) + " without casters, " + std::to_string(off) + " off" + (error.empty() ? "" : ": " + error));
        return false;
    }
    return true;
}

// terrain/material: eight layers' twin tiles within one level, their blend equal across the borders of 2 x 2 chunks, a hole in every pass
bool probe_material() {
    std::string error;
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) return true;
    TwinReport t;
    if (!compare_twin_tiles(*dev, 160, 90, t, error, 8, 600) || t.max_difference > 1) { core::emit(core::Severity::Error, "terrain", "terrain/material: twin tiles " + (error.empty() ? std::to_string(t.max_difference) + " levels apart" : error)); return false; }
    WorldTiles tiles;
    TerrainMaterial m;
    SurfaceBorderReport b;
    if (!tiles.open_synthetic(2, 2, 512, 513, 1, error, 8)) { core::emit(core::Severity::Error, "terrain", "terrain/material: " + error); return false; }
    m.layers = synthetic_layers(8, 16);
    if (dev->capabilities().compute && dev->capabilities().compute_buffers) {
        if (!check_surface_borders(*dev, tiles, m, 0, 0, 2, 5, b, error) || b.unequal != 0) { core::emit(core::Severity::Error, "terrain", "terrain/material: " + (error.empty() ? std::to_string(b.unequal) + " blend values differ across a border" : error)); return false; }
    }
    HolesReport h;
    if (!check_holes(*dev, 128, h, error) || !holes_pass(h)) { core::emit(core::Severity::Error, "terrain", "terrain/material: holes " + (error.empty() ? std::to_string(h.open) + " of " + std::to_string(h.footprint) + " open, prepass " + std::to_string(h.prepass_open) + ", lit " + std::to_string(h.receiver_lit) + " of " + std::to_string(h.receiver) : error)); return false; }
    return true;
}

// terrain/surface-hook: Unlit and Lit terrain surface graphs with TerrainSurface draw terrain on rendering layer 0x2 and keep cut quads open.
bool probe_surface_hook() {
    std::string error;
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) return true;
    platform::ScopedTempDir tmp("terrain-surface-hook-probe");
    const std::string& dir = tmp.path();
    const char* graph_json = R"({
  "format": "jage-shadergraph",
  "version": 1,
  "name": "ProbeTerrainHook",
  "kind": "shader",
  "target": { "material": "unlit", "surface": "opaque", "alpha_clip": false },
  "fragment_blocks": ["b1"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" } },
    { "id": "n1", "kind": "TerrainSurface" },
    { "id": "n2", "kind": "Position", "settings": { "space": "world" } },
    { "id": "n3", "kind": "CustomFunction", "settings": {
        "source_type": "string",
        "function": "ProbeTerrainShade",
        "body": "float3 lc; float sh; float3 ld = sg_main_light(PosWS, NrmWS, lc, sh); OutColor = Albedo * (lc * saturate(dot(NrmWS, ld)) * sh + float3(0.05, 0.05, 0.05));",
        "inputs": [
          { "id": 0, "name": "Albedo", "type": "vector3" },
          { "id": 1, "name": "NrmWS", "type": "vector3" },
          { "id": 2, "name": "PosWS", "type": "vector3" }
        ],
        "outputs": [
          { "id": 3, "name": "OutColor", "type": "vector3" }
        ]
      }
    }
  ],
  "edges": [
    { "from": ["n1", 0], "to": ["n3", 0] },
    { "from": ["n1", 1], "to": ["n3", 1] },
    { "from": ["n2", 0], "to": ["n3", 2] },
    { "from": ["n3", 3], "to": ["b1", 0] }
  ]
})";
    const char* lit_graph_json = R"({
  "format": "jage-shadergraph",
  "version": 1,
  "name": "ProbeTerrainLitHook",
  "kind": "shader",
  "target": { "material": "lit", "surface": "opaque", "alpha_clip": false },
  "fragment_blocks": ["b1", "b2", "b3", "b4"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" } },
    { "id": "b2", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.NormalWS" } },
    { "id": "b3", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.Smoothness" } },
    { "id": "b4", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.Metallic" } },
    { "id": "n1", "kind": "TerrainSurface" }
  ],
  "edges": [
    { "from": ["n1", 0], "to": ["b1", 0] },
    { "from": ["n1", 1], "to": ["b2", 0] },
    { "from": ["n1", 5], "to": ["b3", 0] },
    { "from": ["n1", 6], "to": ["b4", 0] }
  ]
})";
    const char* mat_json = R"({"shader":"ShaderGraph","graph":"probe_hook.shadergraph.json","properties":{}})";
    const char* lit_mat_json = R"({"shader":"ShaderGraph","graph":"probe_lit_hook.shadergraph.json","properties":{}})";
    if (!platform::write_text(platform::join(dir, "probe_hook.shadergraph.json"), graph_json) ||
        !platform::write_text(platform::join(dir, "probe_hook.material.json"), mat_json) ||
        !platform::write_text(platform::join(dir, "probe_lit_hook.shadergraph.json"), lit_graph_json) ||
        !platform::write_text(platform::join(dir, "probe_lit_hook.material.json"), lit_mat_json)) {
        core::emit(core::Severity::Error, "terrain", "terrain/surface-hook: could not write probe graph");
        return false;
    }
    scene::WorldTerrain wt;
    wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
    wt.layers = {"layer0"};
    scene::WorldGrid wg;
    wg.cell = 64.0; wg.count_x = 1; wg.count_z = 1;
    WorldTiles tiles;
    auto flat = [](std::int64_t, std::int64_t, const void*) { return 0.0f; };
    auto quads = [](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t { return (qx >= 6 && qx < 10 && qz >= 6 && qz < 10) ? kCutQuad : 0u; };
    if (!tiles.open_function(wt, wg, flat, nullptr, error)) { core::emit(core::Severity::Error, "terrain", "terrain/surface-hook: " + error); return false; }
    tiles.set_quads(quads, nullptr);
    for (const char* mat_name : {"probe_hook.material.json", "probe_lit_hook.material.json"}) {
        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) { core::emit(core::Severity::Error, "terrain", "terrain/surface-hook: " + error); return false; }
        TerrainMaterial tm;
        tm.layers = synthetic_layers(1, 16);
        tm.compression = LayerCompression::None;
        tm.surface_material = mat_name;
        tm.assets_dir = dir;
        std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        RenderTile tile;
        if (tr == nullptr || !tiles.bake(0, 0, tile, error) || !tr->add(std::move(tile), error)) { core::emit(core::Severity::Error, "terrain", "terrain/surface-hook: " + error); return false; }
        tr->set_rendering_layers(2u);
        detail::Stage stage;
        detail::stage_view(stage, detail::kClearColor, 50.0f, 500.0f, {0.0f, -1.0f, 0.0f});
        stage.world.get<rn::Light>(stage.sun)->layers = 2u;
        detail::aim(stage, {32.0f, 40.0f, 32.0f}, {32.0f, 0.0f, 32.0f}, {0.0f, 0.0f, -1.0f});
        rn::RenderSettings s = detail::check_settings(64, 64);
        std::vector<std::uint8_t> px;
        if (!rnd.render_to_image(stage.world, s, px, error)) { core::emit(core::Severity::Error, "terrain", "terrain/surface-hook: " + error); return false; }
        const auto is_clear = [&](std::uint32_t x, std::uint32_t y) {
            const std::size_t off = (static_cast<std::size_t>(y) * 64 + x) * 4;
            return px[off] > 240 && px[off + 1] < 15 && px[off + 2] > 240;
        };
        const bool center_open = is_clear(32, 32);
        const std::size_t edge = (12u * 64u + 12u) * 4u;
        const bool lit_terrain = !is_clear(12, 12) && (px[edge] > 30 || px[edge + 1] > 30 || px[edge + 2] > 30);
        if (!center_open || !lit_terrain) {
            core::emit(core::Severity::Error, "terrain", std::string("terrain/surface-hook (") + mat_name + "): center_open=" + std::to_string(center_open) + " lit_terrain=" + std::to_string(lit_terrain));
            return false;
        }
        if (dev->gpu_errors() != 0) {
            core::emit(core::Severity::Error, "terrain", std::string("terrain/surface-hook (") + mat_name + "): gpu_errors=" + std::to_string(dev->gpu_errors()));
            return false;
        }
    }
    return true;
}

// terrain/sample-at: mesh graph with TerrainSurfaceAtPosition matches terrain albedo at 64 points at 160 x 90.
bool probe_sample_at() {
    std::string error;
    std::unique_ptr<r::Device> dev = device(error);
    if (dev == nullptr) return true;
    platform::ScopedTempDir tmp("terrain-sample-at-probe");
    const std::string& dir = tmp.path();
    const char* terr_graph = R"({
  "format": "jage-shadergraph", "version": 1, "name": "ProbeTerrainAlbedo", "kind": "shader",
  "target": { "material": "unlit", "surface": "opaque", "alpha_clip": false },
  "fragment_blocks": ["b1"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" } },
    { "id": "n1", "kind": "TerrainSurface" }
  ],
  "edges": [ { "from": ["n1", 0], "to": ["b1", 0] } ]
})";
    const char* mesh_graph = R"({
  "format": "jage-shadergraph", "version": 1, "name": "ProbeTerrainAtPos", "kind": "shader",
  "target": { "material": "unlit", "surface": "opaque", "alpha_clip": false },
  "properties": [
    { "id": "p_marker", "name": "Marker", "reference": "_Marker", "type": "float", "value": [0.0], "exposed": true, "declaration": "per_material" }
  ],
  "fragment_blocks": ["b1"],
  "nodes": [
    { "id": "b1", "kind": "Block", "settings": { "descriptor": "SurfaceDescription.BaseColor" } },
    { "id": "n_pos", "kind": "Position", "settings": { "space": "world" } },
    { "id": "n_ts", "kind": "TerrainSurfaceAtPosition", "settings": { "footprint": "pixel" }, "inputs": { "14": { "value": [0.75] } } },
    { "id": "n_mk", "kind": "Property", "settings": { "property": "p_marker" } },
    { "id": "n_cf", "kind": "CustomFunction", "settings": {
        "source_type": "string", "function": "ProbeTerrainAtBlend",
        "body": "float w = saturate(1.0 - (PosWS.y - Height) / 0.75) * HasT; float3 c = lerp(float3(0.15, 0.25, 0.85), Albedo, w); OutColor = (Marker > 0.5) ? float3(0.0, 1.0, 0.5) : c;",
        "inputs": [
          { "id": 0, "name": "PosWS", "type": "vector3" },
          { "id": 1, "name": "Height", "type": "float" },
          { "id": 2, "name": "Albedo", "type": "vector3" },
          { "id": 3, "name": "HasT", "type": "float" },
          { "id": 4, "name": "Marker", "type": "float" }
        ],
        "outputs": [ { "id": 5, "name": "OutColor", "type": "vector3" } ]
      }
    }
  ],
  "edges": [
    { "from": ["n_pos", 0], "to": ["n_ts", 13] },
    { "from": ["n_pos", 0], "to": ["n_cf", 0] },
    { "from": ["n_ts", 0], "to": ["n_cf", 1] },
    { "from": ["n_ts", 1], "to": ["n_cf", 2] },
    { "from": ["n_ts", 12], "to": ["n_cf", 3] },
    { "from": ["n_mk", 0], "to": ["n_cf", 4] },
    { "from": ["n_cf", 5], "to": ["b1", 0] }
  ]
})";
    const char* terr_mat_json = R"({"shader":"ShaderGraph","graph":"probe_albedo.shadergraph.json","properties":{}})";
    const char* mesh_mat_json = R"({"shader":"ShaderGraph","graph":"probe_at.shadergraph.json","properties":{"_Marker":0.0}})";
    const char* marker_mat_json = R"({"shader":"ShaderGraph","graph":"probe_at.shadergraph.json","properties":{"_Marker":1.0}})";
    if (!platform::write_text(platform::join(dir, "probe_albedo.shadergraph.json"), terr_graph) ||
        !platform::write_text(platform::join(dir, "probe_albedo.material.json"), terr_mat_json) ||
        !platform::write_text(platform::join(dir, "probe_at.shadergraph.json"), mesh_graph)) {
        core::emit(core::Severity::Error, "terrain", "terrain/sample-at: could not write probe graphs");
        return false;
    }
    scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 256.0;
    wt.layers = {"grass", "path"};
    scene::WorldGrid wg;
    wg.cell = 128.0; wg.count_x = 2; wg.count_z = 2;
    auto plane_h = [](std::int64_t sx, std::int64_t sz, const void*) -> float { return static_cast<float>(sx * 3 + sz * 2) * (1.0f / 64.0f); };
    auto h_at = [](float x, float z) -> float { return (3.0f * x + 2.0f * z) * (1.0f / 64.0f); };
    auto path_q = [](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t { return std::abs(qx - qz) <= 1 ? 1u : 0u; };
    WorldTiles tiles;
    if (!tiles.open_function(wt, wg, plane_h, nullptr, error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
    tiles.set_quads(path_q, nullptr);

    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
    TerrainMaterial tm;
    tm.layers = synthetic_layers(2, 64);
    tm.layers[0].tile_x = tm.layers[0].tile_z = 4.0f;
    tm.layers[1].tile_x = tm.layers[1].tile_z = 4.0f;
    tm.compression = LayerCompression::None;
    tm.surface_material = "probe_albedo.material.json";
    tm.assets_dir = dir;
    if (!bake_colour_map(tiles, tm, 64, tm.colour_map, error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
    auto terr = TerrainRenderer::create(rnd, wt, wg, 8, tm, error);
    if (terr == nullptr) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) {
            RenderTile tile;
            if (!tiles.bake(cx, cz, tile, error) || !terr->add(std::move(tile), error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
        }

    constexpr std::uint32_t kW = 160, kH = 90;
    const float hc = h_at(56.0f, 56.0f);
    const double rad35 = 35.0 * (3.14159265358979323846 / 180.0);
    const schema::Vec3 eye{56.0f, hc + static_cast<float>(12.0 * core::detmath::sin(rad35)), 56.0f + static_cast<float>(12.0 * core::detmath::cos(rad35))};
    const schema::Vec3 target{56.0f, hc, 56.0f};
    const schema::Vec3 up{0.0f, 1.0f, 0.0f};
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 50.0f, 500.0f);
    detail::aim(stage, eye, target, up);
    rn::RenderSettings s = detail::check_settings(kW, kH);
    s.shadows = false; s.terrain_layers = true; s.terrain_sample = rn::TerrainSample::Full;

    std::vector<std::uint8_t> fa, fb, fc;
    stage.world.advance_tick();
    if (!rnd.render_to_image(stage.world, s, fa, error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }

    Value mj, mkj;
    core::json::ParseError parse_err;
    if (!core::json::parse(mesh_mat_json, mj, parse_err) || !core::json::parse(marker_mat_json, mkj, parse_err)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + parse_err.message); return false; }
    std::vector<std::string> issues;
    const std::uint32_t m_blend = rn::load_graph_material(rnd.materials(), rnd.textures(), "probe/sample-at-blend", mj, dir, {}, issues);
    const std::uint32_t m_mark = rn::load_graph_material(rnd.materials(), rnd.textures(), "probe/sample-at-mark", mkj, dir, {}, issues);
    if (!issues.empty()) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + issues.front()); return false; }

    assets::MeshPrimitive plate = rn::make_plane(10.0f, 1);
    const schema::Vec3 pn = detail::unit({-3.0f / 64.0f, 1.0f, -2.0f / 64.0f});
    for (std::size_t i = 0; i < plate.positions.size(); ++i) {
        const float wx = 56.0f + plate.positions[i].x, wz = 56.0f + plate.positions[i].z;
        plate.positions[i] = {wx, h_at(wx, wz) + 0.001f, wz};
        plate.normals[i] = {pn.x, pn.y, pn.z};
    }
    rnd.bind_mesh(883001, rnd.meshes().add_primitive("probe/sample-at-plate", plate));
    rnd.bind_mesh(883002, rnd.meshes().add_primitive("probe/sample-at-box", rn::make_cube(1.0f)));
    rnd.bind_material(883011, m_blend);
    rnd.bind_material(883012, m_mark);
    const ecs::Entity pe = stage.world.create<scene::Transform, rn::MeshRenderer>();
    stage.world.get<rn::MeshRenderer>(pe)->mesh.id = 883001;
    stage.world.get<rn::MeshRenderer>(pe)->material.id = 883011;
    const ecs::Entity be = stage.world.create<scene::Transform, rn::MeshRenderer>();
    auto* bt = stage.world.get<scene::Transform>(be);
    bt->position = {52.5f, h_at(52.5f, 52.5f) + 1.5f, 52.5f};
    bt->rotation = rn::quat_from_euler_degrees(0.0f, 20.0f, 0.0f);
    bt->scale = {6.0f, 4.0f, 6.0f};
    stage.world.get<rn::MeshRenderer>(be)->mesh.id = 883002;
    stage.world.get<rn::MeshRenderer>(be)->material.id = 883011;

    stage.world.advance_tick();
    if (!rnd.render_to_image(stage.world, s, fb, error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }
    stage.world.get<rn::MeshRenderer>(pe)->material.id = 883012;
    stage.world.get<rn::MeshRenderer>(be)->material.id = 883012;
    stage.world.advance_tick();
    if (!rnd.render_to_image(stage.world, s, fc, error)) { core::emit(core::Severity::Error, "terrain", "terrain/sample-at: " + error); return false; }

    const schema::Vec3 cam_z = detail::unit({eye.x - target.x, eye.y - target.y, eye.z - target.z});
    const schema::Vec3 cam_x = detail::unit(detail::cross(up, cam_z));
    const schema::Vec3 cam_y = detail::cross(cam_z, cam_x);
    const float focal = static_cast<float>(1.0 / core::detmath::tan(25.0 * (3.14159265358979323846 / 180.0)));
    const float aspect = static_cast<float>(kW) / static_cast<float>(kH);
    int worst = 0;
    for (int iz = 0; iz < 8; ++iz) {
        for (int ix = 0; ix < 8; ++ix) {
            const float wx = 54.0f + static_cast<float>(ix) * 0.85f;
            const float wz = 56.7f + static_cast<float>(iz) * 0.48f;
            const float wy = h_at(wx, wz) + 0.001f;
            const schema::Vec3 d{wx - eye.x, wy - eye.y, wz - eye.z};
            const float vx = d.x * cam_x.x + d.y * cam_x.y + d.z * cam_x.z;
            const float vy = d.x * cam_y.x + d.y * cam_y.y + d.z * cam_y.z;
            const float vz = -(d.x * cam_z.x + d.y * cam_z.y + d.z * cam_z.z);
            const int px = std::clamp(core::saturate_cast<int>(std::floor(((vx * focal / aspect) / vz * 0.5f + 0.5f) * static_cast<float>(kW))), 0, static_cast<int>(kW) - 1);
            const int py = std::clamp(core::saturate_cast<int>(std::floor((0.5f - (vy * focal) / vz * 0.5f) * static_cast<float>(kH))), 0, static_cast<int>(kH) - 1);
            const std::size_t off = (static_cast<std::size_t>(py) * kW + static_cast<std::size_t>(px)) * 4u;
            if (!(fc[off] < 15 && fc[off + 1] > 240 && fc[off + 2] > 170)) {
                core::emit(core::Severity::Error, "terrain", "terrain/sample-at: marker missing at probe point");
                return false;
            }
            if (fa[off] > 240 && fa[off + 1] < 15 && fa[off + 2] > 240) {
                core::emit(core::Severity::Error, "terrain", "terrain/sample-at: terrain frame cleared at probe point");
                return false;
            }
            for (std::size_t c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(fb[off + c]) - static_cast<int>(fa[off + c])));
        }
    }
    if (worst > 2 || dev->gpu_errors() != 0) {
        core::emit(core::Severity::Error, "terrain", "terrain/sample-at: max diff=" + std::to_string(worst) + " gpu_errors=" + std::to_string(dev->gpu_errors()));
        return false;
    }
    return true;
}

[[maybe_unused]] const bool g_command = (set_render_command(&render_command), true);
}  // namespace
}  // namespace jage::terrain

JAGE_TEST_SCENE_PROBE("render", "terrain", &jage::terrain::probe_render);
JAGE_TEST_SCENE_PROBE("material", "terrain", &jage::terrain::probe_material);
JAGE_TEST_SCENE_PROBE("render-off", "terrain", &jage::terrain::probe_render_off);
JAGE_TEST_SCENE_PROBE("surface-hook", "terrain", &jage::terrain::probe_surface_hook);
JAGE_TEST_SCENE_PROBE("sample-at", "terrain", &jage::terrain::probe_sample_at);
