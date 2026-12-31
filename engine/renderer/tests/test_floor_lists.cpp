#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/reflection_probes.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#if JAGE_PRIVATE_TESTS
#include "private_scenes.hpp"
#endif

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace sc = jage::schema;
using jage::ecs::Entity;
using jage::ecs::TypeId;

namespace {

struct Floor {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    bool start() {
        device = jage::test::try_create_native_device("floor-tests", true);
        if (!jage::test::require_graphics_device(device != nullptr, "the renderer's floor forms")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        JAGE_CHECK(renderer->init(error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        return renderer != nullptr && error.empty();
    }
};

std::uint32_t next(std::uint32_t& s) { s = s * 1664525u + 1013904223u; return s >> 8; }
float unit(std::uint32_t& s) { return static_cast<float>(next(s) & 0xFFFFu) / 65535.0f; }

std::uint64_t add_cube(rn::Renderer& renderer, std::uint64_t id, float red, float green, float blue) {
    std::array<jage::assets::Image, 6> faces;
    for (jage::assets::Image& f : faces) {
        f.width = f.height = 4;
        f.format = jage::assets::PixelFormat::RGBA32F;
        f.srgb = false;
        f.pixels.resize(16 * 16);
        for (int t = 0; t < 16; ++t) { const float c[4] = {red, green, blue, 1}; std::memcpy(f.pixels.data() + t * 16, c, 16); }
    }
    const std::string key = "floor/cube-" + std::to_string(id);
    (void)renderer.textures().add_cube(key, faces);
    renderer.bind_reflection_cubemap(id, key);
    return id;
}

// a sun, 48 points and spots in front of the camera, two reflection probes, one of them turned
void lights_and_probes(rn::Renderer& renderer, jage::ecs::World& world, bool ortho) {
    const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    rn::Camera* cam = world.get<rn::Camera>(world.create(ct));
    cam->near_plane = 0.3f; cam->far_plane = 60; cam->msaa = 1;
    if (ortho) { cam->orthographic = true; cam->ortho_size = 8; }
    const TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    {
        const Entity sun = world.create(lt);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; l->intensity = 1.5f; l->shadows = false;
    }
    std::uint32_t seed = 2142;
    for (int k = 0; k < 48; ++k) {
        const Entity e = world.create(lt);
        world.get<jage::scene::Transform>(e)->position = {unit(seed) * 24 - 12, unit(seed) * 8 - 4, -2 - unit(seed) * 40};
        world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(unit(seed) * 180 - 90, unit(seed) * 360, 0);
        rn::Light* l = world.get<rn::Light>(e);
        l->kind = k % 3 == 0 ? rn::LightKind::Spot : rn::LightKind::Point;
        l->intensity = 0.5f + unit(seed) * 2; l->range = 1 + unit(seed) * 6; l->shadows = false;
        l->spot_angle = 30 + unit(seed) * 60;
        l->color = {0.5f + unit(seed) * 0.5f, 0.5f + unit(seed) * 0.5f, 0.5f + unit(seed) * 0.5f, 1};
    }
    const TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    for (int k = 0; k < 2; ++k) {
        rn::ReflectionProbe probe;
        probe.type = rn::ReflectionProbeType::Custom;
        probe.custom_cubemap.id = add_cube(renderer, 2142 + static_cast<std::uint64_t>(k), k == 0 ? 1.0f : 0.0f, k == 0 ? 0.0f : 1.0f, 0);
        probe.box_size = {6, 4, 10};
        probe.blend_distance = 1;
        const Entity e = world.create(pt);
        world.get<jage::scene::Transform>(e)->position = {k == 0 ? -3.37f : 4.21f, 0.13f, k == 0 ? -8.0f : -20.0f};  // no box face on a cluster plane
        world.get<jage::scene::Transform>(e)->rotation = k == 0 ? sc::Quat{} : rn::quat_from_euler_degrees(0, 35, 0);
        *world.get<rn::ReflectionProbe>(e) = probe;
    }
    world.advance_tick();
}

// the lists of one frame: the light words and the probe words, read back from the device
bool lists(rn::Renderer& renderer, jage::ecs::World& world, const rn::RenderSettings& settings, bool cpu, std::vector<std::uint32_t>& lights, std::vector<std::uint32_t>& probes) {
    renderer.set_cpu_cluster_lists(cpu);
    std::vector<std::uint8_t> pixels;
    std::string error;
    const bool ok = renderer.render_to_image(world, settings, pixels, error) && renderer.read_clusters(lights) && renderer.read_cluster_probes(probes);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return ok;
}

std::size_t first_difference(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) if (a[i] != b[i]) return i;
    return a.size() == b.size() ? a.size() : std::min(a.size(), b.size());
}

float word_float(std::uint32_t u) { float f = 0; std::memcpy(&f, &u, 4); return f; }

// the light lists' first differing count or index word; the fold's three floats are compared relative to the cluster's largest of them
std::size_t first_list_difference(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, double& fold_error) {
    fold_error = 0;
    if (a.size() != b.size()) return std::min(a.size(), b.size());
    for (std::size_t c = 0; c + rn::kClusterStride <= a.size(); c += rn::kClusterStride) {
        const bool folded = (a[c] & rn::kClusterFoldBit) != 0 && (b[c] & rn::kClusterFoldBit) != 0;
        const std::size_t f = c + 65;
        double scale = 1e-12;
        if (folded) for (std::size_t k = f; k < f + 3; ++k) scale = std::max({scale, static_cast<double>(std::fabs(word_float(a[k]))), static_cast<double>(std::fabs(word_float(b[k])))});
        for (std::size_t i = c; i < c + rn::kClusterStride; ++i) {
            if (i >= f + 3) {
                const double x = static_cast<double>(word_float(a[i])), y = static_cast<double>(word_float(b[i]));
                fold_error = std::max(fold_error, std::abs(x - y) / std::max({std::abs(x), std::abs(y), 1e-12}));
                continue;
            }
            if (folded && i >= f) { fold_error = std::max(fold_error, static_cast<double>(std::fabs(word_float(a[i]) - word_float(b[i]))) / scale); continue; }
            if (a[i] != b[i]) return i;
        }
    }
    return a.size();
}

}  // namespace

// The cluster lists without compute are cluster_cull.slang's, every count and index word, over the cap, the fold, Disabled,
// probes and both projections; the fold's floats differ by the GPU's pow and fused arithmetic, bounded here
JAGE_TEST(floor, the_cpu_cluster_lists_equal_the_gpu_lists_word_for_word) {
    Floor f;
    if (!f.start()) return;
    rn::Renderer& renderer = *f.renderer;
    const r::Capabilities& caps = f.device->capabilities();
    const bool gpu = caps.compute && caps.compute_buffers;
    struct Case { const char* name; std::uint32_t cap; bool fold; bool disabled; bool rotation; bool ortho; bool temporal; };
    const Case cases[] = {
        {"cap 8, fold", 8, true, false, false, false, false}, {"cap 8, no fold", 8, false, false, false, false, false}, {"cap 64", 64, true, false, false, false, false},
        {"additional lights disabled", 8, true, true, false, false, false}, {"probe rotation, cap 16", 16, false, false, true, false, false},
        {"orthographic", 8, true, false, true, true, false}, {"temporal pad", 12, true, false, false, false, true},
    };
    for (const Case& c : cases) {
        jage::ecs::World world;
        lights_and_probes(renderer, world, c.ortho);
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.shadows = false;
        settings.max_lights_per_cluster = c.cap;
        settings.light_fold = c.fold;
        settings.reflection_probe_rotation = c.rotation;
        if (c.disabled) settings.additional_lights = rn::AdditionalLights::Disabled;
        if (c.temporal) settings.aa_method = rn::AaMethod::Temporal;
        std::vector<std::uint32_t> cpu_lights, cpu_probes;
        JAGE_CHECK(lists(renderer, world, settings, true, cpu_lights, cpu_probes));
        JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull);
        std::size_t listed = 0, folded = 0, probed = 0;
        for (std::size_t k = 0; k + rn::kClusterStride <= cpu_lights.size(); k += rn::kClusterStride) { listed += cpu_lights[k] & 0xFFFFu; folded += (cpu_lights[k] & rn::kClusterFoldBit) != 0 ? 1u : 0u; }
        for (std::size_t k = 0; k + rn::kMaxVisibleReflectionProbes + 1 <= cpu_probes.size(); k += rn::kMaxVisibleReflectionProbes + 1) probed += cpu_probes[k];
        std::printf("    %s: %zu list entries, %zu clusters with a fold, %zu probe entries\n", c.name, listed, folded, probed);
        JAGE_CHECK(listed > 0 && probed > 0 && (c.fold || folded == 0) && (!c.fold || c.cap > 8 || folded > 0));
        if (!gpu) continue;
        std::vector<std::uint32_t> gpu_lights, gpu_probes;
        JAGE_CHECK(lists(renderer, world, settings, false, gpu_lights, gpu_probes));
        JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);
        double fold_error = 0;
        const std::size_t dl = first_list_difference(cpu_lights, gpu_lights, fold_error), dp = first_difference(cpu_probes, gpu_probes);
        if (dl != cpu_lights.size() || cpu_lights.size() != gpu_lights.size()) std::printf("    light words differ first at %zu (cluster %zu): cpu %u, gpu %u\n", dl, dl / rn::kClusterStride, dl < cpu_lights.size() ? cpu_lights[dl] : 0u, dl < gpu_lights.size() ? gpu_lights[dl] : 0u);
        if (dp != cpu_probes.size() || cpu_probes.size() != gpu_probes.size()) std::printf("    probe words differ first at %zu\n", dp);
        std::printf("    fold floats: largest relative difference %.2e\n", fold_error);
        JAGE_CHECK(dl == cpu_lights.size() && cpu_lights.size() == gpu_lights.size() && cpu_probes == gpu_probes && fold_error < 1e-2);
    }
    if (!gpu) std::printf("    the device has no compute_buffers: the CPU lists are the only ones, compared on a compute device\n");
    renderer.set_cpu_cluster_lists(false);
}

// A texture slots device binds each texture with the sampler its record names, so a checker sampled point, linear and
// repeated draws as it does on every device; a missing registration draws it with linear clamp
JAGE_TEST(floor, a_checker_texture_keeps_its_point_linear_and_repeat_samplers_in_unlit_and_lit) {
    Floor f;
    if (!f.start()) return;
    rn::Renderer& renderer = *f.renderer;
    std::string error;
    jage::ecs::World meshes_only;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, meshes_only, ts, error));
    std::vector<std::uint8_t> px(8 * 8 * 4);
    for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 8; ++x) { const std::uint8_t v = ((x + y) & 1u) != 0 ? 255 : 0; std::uint8_t* p = px.data() + (y * 8 + x) * 4; p[0] = p[1] = p[2] = v; p[3] = 255; }
    const std::uint32_t checker = renderer.textures().add_rgba8("floor/checker-8", 8, 8, px, false);
    jage::assets::SamplerSettings point;
    point.filter = jage::assets::TextureFilter::Point;
    jage::assets::SamplerSettings linear;
    linear.filter = jage::assets::TextureFilter::Bilinear;
    for (const char* shader : {"Unlit", "Lit"}) {
        for (const bool is_point : {true, false}) {
            rn::GpuMaterial m;
            m.base_map = checker;
            m.sampler = renderer.textures().material_sampler(is_point ? point : linear, "floor/checker-8");
            m.tiling_offset[0] = m.tiling_offset[1] = 2;  // the checker twice across the plane: the repeat wrap shows
            m.smoothness = 0;
            const std::string key = std::string("floor/checker-") + shader + (is_point ? "-point" : "-linear");
            const std::uint32_t mat = renderer.materials().add(key, m, shader, false, false);
            jage::ecs::World world;
            const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const Entity plane = world.create(mt);
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(plane);
            mr->mesh.id = 21421; mr->material.id = 21422;
            renderer.bind_mesh(21421, ts.mesh_plane);
            renderer.bind_material(21422, mat);
            const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
            const Entity camera = world.create(ct);
            world.get<jage::scene::Transform>(camera)->position = {0, 4, 0};
            world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Camera* cam = world.get<rn::Camera>(camera);
            cam->fov = 60; cam->msaa = 1; cam->near_plane = 0.5f; cam->far_plane = 20; cam->post_processing = false;
            const TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const Entity sun = world.create(lt);
            world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-60, 0, 0);
            world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
            rn::set_reference_intensity(*world.get<rn::Light>(sun), 1.0f);
            world.get<rn::Light>(sun)->shadows = false;
            world.advance_tick();
            rn::RenderSettings settings = rn::test_scene_settings();
            settings.width = settings.height = 128;
            settings.msaa = 1;
            settings.shadows = false;
            settings.post = false;
            std::vector<std::uint8_t> img;
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
            if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
            // point sampling leaves two levels only, linear blends between them; repeat shows the checker twice, so a row crosses 15 or more edges
            std::uint8_t lo = 255, hi = 0;
            for (std::size_t i = 1; i < img.size(); i += 4) { lo = std::min(lo, img[i]); hi = std::max(hi, img[i]); }
            std::size_t between = 0, edges = 0;
            for (std::size_t i = 1; i < img.size(); i += 4) if (img[i] > lo + (hi - lo) / 8 && img[i] < hi - (hi - lo) / 8) ++between;
            for (std::uint32_t y = 0; y < 128; ++y) {
                std::size_t row = 0;
                int last = -1;
                for (std::uint32_t x = 0; x < 128; ++x) {
                    const int lit = img[(y * 128 + x) * 4 + 1] > (lo + hi) / 2 ? 1 : 0;
                    if (last >= 0 && lit != last) ++row;
                    last = lit;
                }
                edges = std::max(edges, row);
            }
            const double share = static_cast<double>(between) / (128.0 * 128.0);
            std::printf("    %s %s: levels %u to %u, %.3f of the pixels between them, %zu edges in a row, %u draws\n", shader, is_point ? "point" : "linear", lo, hi, share, edges, renderer.stats().draws);
            JAGE_CHECK(hi > lo + 64);
            JAGE_CHECK(is_point ? share < 0.02 : share > 0.1);
            JAGE_CHECK(edges >= 15);
        }
    }
}

// A window holds 16 textures on a texture slots device; a material with more is refused by name, never drawn white
JAGE_TEST(floor, a_material_over_the_slot_limit_is_refused_by_name) {
    Floor f;
    if (!f.start()) return;
    rn::Renderer& renderer = *f.renderer;
    if (f.device->capabilities().binding != r::BindingModel::TextureSlots) { std::printf("    the device has no texture slots: its windows hold %u textures\n", f.device->capabilities().table_textures); return; }
    std::vector<std::uint32_t> textures;
    for (std::uint32_t k = 0; k < 17; ++k) {
        const std::uint8_t px[4] = {static_cast<std::uint8_t>(k * 15), 0, 0, 255};
        textures.push_back(renderer.textures().add_rgba8("floor/slot-" + std::to_string(k), 1, 1, px, false));
    }
    rn::GpuMaterial at_limit;
    std::uint32_t* fields[] = {&at_limit.base_map, &at_limit.metallic_gloss_map, &at_limit.bump_map, &at_limit.occlusion_map, &at_limit.emission_map, &at_limit.detail_albedo_map, &at_limit.detail_normal_map, &at_limit.detail_mask,
                               &at_limit.parallax_map, &at_limit.clear_coat_map, &at_limit.holes_map, &at_limit.splat_array, &at_limit.normal_array, &at_limit.mask_array, &at_limit.control_array};
    for (std::size_t k = 0; k < std::size(fields); ++k) *fields[k] = textures[k];
    std::uint64_t at_limit_errors = 0;
    {
        jage::core::ThreadErrorScope scope;
        (void)renderer.materials().add("floor/fifteen-textures", at_limit, "Lit", false, false);
        at_limit_errors = scope.errors();
    }
    rn::GpuMaterial over = at_limit;
    rn::MaterialRecord ext;
    ext.bytes.assign(16, 0);
    ext.textures = {0, 4};
    ext.samplers = {rn::MaterialRecord::kNoSampler, rn::MaterialRecord::kNoSampler};
    std::memcpy(ext.bytes.data(), &textures[15], 4);
    std::memcpy(ext.bytes.data() + 4, &textures[16], 4);
    jage::core::ThreadErrorScope scope;
    (void)renderer.materials().add("floor/seventeen-textures", over, "Lit", false, false, rn::MaterialStore::kAnyWindow, {}, 0, &ext);
    const std::string first(scope.first_error());
    std::printf("    %s\n", first.c_str());
    JAGE_CHECK(at_limit_errors == 0 && scope.errors() >= 1 && first.find("floor/seventeen-textures") != std::string::npos && first.find("17") != std::string::npos);
}

#if JAGE_PRIVATE_TESTS
// Texture slots: a material's global property textures (a graph's, the ground splat form's maps) enter its window, else they read white
JAGE_TEST(floor, global_property_textures_reach_graph_and_ground_splat_draws_on_gl31_and_gl30) {
    if (!jage::jobs::started()) jage::jobs::start();
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        const char* name = cls == r::DeviceClass::Gl31 ? "gl31" : "gl30";
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, cls == r::DeviceClass::Gl31 ? "gl31 global property textures" : "gl30 global property textures");
        if (dev == nullptr) continue;
        for (int form = 0; form < 3; ++form) {
            const bool sea = form < 2;
            const char* label = form == 0 ? "sea graph" : form == 1 ? "sea graph derived for a property block" : "ground splat";
            const std::vector<std::string_view> globals = sea ? std::vector<std::string_view>{"_TpSeaCoast", "_TpSeaDepthMap"} : std::vector<std::string_view>{"_PtSandMap", "_PtGrassMap", "_PtJungleMap", "_PtRockMap"};
            std::vector<std::uint8_t> frames[2];
            std::uint64_t errors = 0;
            std::string first;
            bool derived = form != 1;
            for (int dark = 0; dark < 2; ++dark) {
                rn::Renderer renderer(*dev);
                std::string error;
                JAGE_CHECK(renderer.init(error));
                jage::ecs::World world;
                rn::SeaPortScene scene;
                JAGE_CHECK(sea ? rn::build_sea_port_scene(renderer, world, scene, error) : rn::build_ground_splat_scene(renderer, world, scene, error));
                if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
                if (form == 1) {
                    // the material a property block's texture override derives (Renderer::resolve_material_override)
                    rn::MaterialStore& ms = renderer.materials();
                    const std::uint32_t base = scene.sea_material;
                    const std::span<const std::uint32_t> bw = ms.graph_block_words(base), tw = ms.graph_texture_words(base);
                    const std::vector<std::uint32_t> words(bw.begin(), bw.end()), texture_words(tw.begin(), tw.end());
                    const rn::GpuMaterial record = *ms.record(base);
                    const std::uint32_t derived_index = ms.add_graph("floor/sea-derived", record, std::string(ms.shader_of(base)), ms.transparent(base), ms.double_sided(base), words, texture_words);
                    ms.copy_graph_variants(base, derived_index);
                    renderer.bind_material(world.get<rn::MeshRenderer>(scene.sea)->material.id, derived_index);
                    derived = derived_index != base;
                }
                if (dark == 1) {
                    const std::uint8_t px[4] = {0, 0, 0, 255};
                    const std::uint32_t black = renderer.textures().add_rgba8("floor/global-black", 1, 1, px, false, r::BindlessResidency::Global);
                    for (const std::string_view g : globals) renderer.set_global_texture(g, black, 1, 1);
                }
                jage::core::ThreadErrorScope scope;
                JAGE_CHECK(renderer.render_to_image(world, rn::sea_port_scene_settings(), frames[dark], error));
                errors += scope.errors();
                if (first.empty()) first = scope.first_error();
            }
            std::size_t moved = 0;
            for (std::size_t i = 0; i + 3 < frames[0].size() && i + 3 < frames[1].size(); i += 4)
                if (std::max({std::abs(frames[0][i] - frames[1][i]), std::abs(frames[0][i + 1] - frames[1][i + 1]), std::abs(frames[0][i + 2] - frames[1][i + 2])}) > 8) ++moved;
            std::printf("    %s %s: %zu of %zu pixels move with black global textures, %llu errors%s%s\n", name, label, moved, frames[0].size() / 4,
                        static_cast<unsigned long long>(errors), first.empty() ? "" : ", first: ", first.c_str());
            JAGE_CHECK(errors == 0 && moved > 5000 && derived);
        }
    }
}
#endif

#if JAGE_PRIVATE_TESTS
// Texture slots: the ground's global maps sit in its own window, so a Lit material with four maps draws beside it in one shadowed pass
JAGE_TEST(floor, a_ground_splat_and_a_four_map_lit_material_draw_in_one_shadowed_pass_on_gl31) {
    if (!jage::jobs::started()) jage::jobs::start();
    std::unique_ptr<r::Device> dev = jage::test::create_gles_device(r::DeviceClass::Gl31, "gl31 ground beside four maps");
    if (dev == nullptr) return;
    std::vector<std::uint8_t> frames[3];
    std::uint64_t errors = 0;
    std::string first;
    for (int run = 0; run < 3; ++run) {
        // 0: ground and box, 1: the ground's maps black, 2: no box
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::SeaPortScene scene;
        JAGE_CHECK(rn::build_ground_splat_scene(renderer, world, scene, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        world.get<rn::Light>(scene.sun)->shadows = true;
        if (run != 2) {
            rn::GpuMaterial m;
            m.sampler = renderer.textures().sampler();
            std::uint32_t* maps[] = {&m.base_map, &m.metallic_gloss_map, &m.bump_map, &m.occlusion_map};
            const std::uint8_t texels[4][4] = {{200, 40, 40, 255}, {0, 0, 0, 128}, {128, 128, 255, 255}, {255, 255, 255, 255}};
            for (std::size_t k = 0; k < 4; ++k) *maps[k] = renderer.textures().add_rgba8("floor/box-map-" + std::to_string(k), 1, 1, texels[k], k == 0);
            const std::uint32_t mat = renderer.materials().add("floor/box-four-maps", m, "Lit", false, false);
            const std::uint32_t mesh = renderer.meshes().add_primitive("floor/box", rn::make_cube(1));
            const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const Entity box = world.create(mt);
            world.get<jage::scene::Transform>(box)->position = {0, 22, 0};
            world.get<jage::scene::Transform>(box)->scale = {12, 12, 12};
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(box);
            mr->mesh.id = 21501; mr->material.id = 21502;
            mr->shadow_casting_mode = rn::ShadowCastingMode::On;
            renderer.bind_mesh(21501, mesh);
            renderer.bind_material(21502, mat);
        }
        if (run == 1) {
            const std::uint8_t px[4] = {0, 0, 0, 255};
            const std::uint32_t black = renderer.textures().add_rgba8("floor/global-black", 1, 1, px, false, r::BindlessResidency::Global);
            for (const char* g : {"_PtSandMap", "_PtGrassMap", "_PtJungleMap", "_PtRockMap"}) renderer.set_global_texture(g, black, 1, 1);
        }
        world.advance_tick();
        rn::RenderSettings settings = rn::sea_port_scene_settings();
        settings.shadows = true;
        jage::core::ThreadErrorScope scope;
        JAGE_CHECK(renderer.render_to_image(world, settings, frames[run], error));
        errors += scope.errors();
        if (first.empty()) first = scope.first_error();
    }
    const auto moved = [&](int a, int b) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < frames[a].size() && i + 3 < frames[b].size(); i += 4)
            if (std::max({std::abs(frames[a][i] - frames[b][i]), std::abs(frames[a][i + 1] - frames[b][i + 1]), std::abs(frames[a][i + 2] - frames[b][i + 2])}) > 8) ++n;
        return n;
    };
    const std::size_t ground = moved(0, 1), box = moved(0, 2);
    std::printf("    gl31: %zu pixels move with the ground's maps black, %zu with the box gone, %llu errors%s%s\n", ground, box, static_cast<unsigned long long>(errors), first.empty() ? "" : ", first: ", first.c_str());
    JAGE_CHECK(errors == 0 && ground > 5000 && box > 1000);
}
#endif
