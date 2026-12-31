#include "jage/renderer/hlod_scene.hpp"
#include "jage/core/command_part.hpp"
#include "jage/renderer/hlod.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/work.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/stats.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "hlod_scene.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;
// ---- the acceptance scene ----------------------------------------------------------------

namespace {

// A deterministic stream of values in [0, 1)
struct Lcg {
    std::uint64_t state;
    float next() noexcept { state = state * 6364136223846793005ull + 1442695040888963407ull; return static_cast<float>(static_cast<double>(state >> 40) / 16777216.0); }
};

// The shapes' LOD chains switch on screen fractions that a rounding difference in a vertex moves, so strict assets places them
assets::MeshPrimitive offset_mesh(assets::MeshPrimitive m, float x, float y, float z, float sx, float sy, float sz) { return assets::scaled_primitive(std::move(m), {sx, sy, sz}, {x, y, z}); }
assets::MeshPrimitive merge(std::span<const assets::MeshPrimitive> parts) {
    assets::MeshPrimitive out;
    for (const assets::MeshPrimitive& p : parts) {
        const std::uint32_t base = static_cast<std::uint32_t>(out.positions.size());
        out.positions.insert(out.positions.end(), p.positions.begin(), p.positions.end());
        out.normals.insert(out.normals.end(), p.normals.begin(), p.normals.end());
        out.uv0.insert(out.uv0.end(), p.uv0.begin(), p.uv0.end());
        for (const std::uint32_t i : p.indices) out.indices.push_back(base + i);
    }
    out.bounds_min = out.bounds_max = out.positions.front();
    for (const assets::Vec3& v : out.positions) {
        out.bounds_min = {std::min(out.bounds_min.x, v.x), std::min(out.bounds_min.y, v.y), std::min(out.bounds_min.z, v.z)};
        out.bounds_max = {std::max(out.bounds_max.x, v.x), std::max(out.bounds_max.y, v.y), std::max(out.bounds_max.z, v.z)};
    }
    assets::generate_tangents(out);
    return out;
}

constexpr float kCityBlock = 64, kCityStreet = 16, kCitySlot = 16;
constexpr std::uint32_t kCityHouses = 8;  // per block, around a yard

std::uint32_t city_side(std::uint32_t instances) noexcept {
    const std::uint32_t blocks = (instances + kCityHouses - 1) / kCityHouses;
    std::uint32_t side = 1;
    while (side * side < blocks) ++side;
    return side;
}

}  // namespace

float hlod_scene_extent(const HlodSceneSpec& spec) noexcept {
    return spec.layout == HlodLayout::City ? static_cast<float>(city_side(spec.instances)) * kCityBlock : spec.extent;
}

std::vector<HlodPlacement> hlod_scene_placements(const HlodSceneSpec& spec) {
    const std::uint32_t variants = hlod_scene_variants(spec);
    Lcg rng{0x9E3779B97F4A7C15ull ^ spec.seed};
    std::vector<HlodPlacement> out;
    out.reserve(spec.instances);
    if (spec.layout == HlodLayout::Scatter || spec.layout == HlodLayout::Chapter) {
        for (std::uint32_t i = 0; i < spec.instances; ++i) {
            HlodPlacement p;
            p.x = (rng.next() - 0.5f) * spec.extent;
            p.z = (rng.next() - 0.5f) * spec.extent;
            p.yaw = rng.next() * 360.0f;
            p.scale = 0.8f + 0.5f * rng.next();
            p.variant = std::min(variants - 1, static_cast<std::uint32_t>(rng.next() * static_cast<float>(variants)));
            // the mansion's footprint and its yard stay free
            if (spec.occluders && std::fabs(p.x) < kMansionX * 0.5f + 12 && std::fabs(p.z) < kMansionZ * 0.5f + 12) continue;
            out.push_back(p);
        }
        return out;
    }
    std::vector<std::uint32_t> houses;
    for (std::uint32_t v = 2; v < variants; v += 3) houses.push_back(v);
    const std::uint32_t side = city_side(spec.instances);
    const float half = static_cast<float>(side) * kCityBlock * 0.5f;
    // the yard's ring of slots, each house facing its street
    static constexpr std::uint32_t kSlots[kCityHouses][2] = {{0, 0}, {1, 0}, {2, 0}, {2, 1}, {2, 2}, {1, 2}, {0, 2}, {0, 1}};
    for (std::uint32_t i = 0; i < spec.instances; ++i) {
        const std::uint32_t block = i / kCityHouses, sx = kSlots[i % kCityHouses][0], sz = kSlots[i % kCityHouses][1];
        HlodPlacement p;
        p.x = -half + static_cast<float>(block % side) * kCityBlock + kCityStreet * 0.5f + kCitySlot * 0.5f + static_cast<float>(sx) * kCitySlot;
        p.z = -half + static_cast<float>(block / side) * kCityBlock + kCityStreet * 0.5f + kCitySlot * 0.5f + static_cast<float>(sz) * kCitySlot;
        p.yaw = sz == 0 ? 180.0f : sz == 2 ? 0.0f : sx == 2 ? 90.0f : 270.0f;
        p.variant = houses[std::min(static_cast<std::uint32_t>(houses.size()) - 1, static_cast<std::uint32_t>(rng.next() * static_cast<float>(houses.size())))];
        p.scale = 0.8f + 0.4f * rng.next();
        out.push_back(p);
    }
    return out;
}

HlodCameraPose hlod_scene_camera(const HlodSceneSpec& spec, std::uint32_t frame) noexcept {
    const float extent = hlod_scene_extent(spec);
    HlodCameraPose pose;
    if (spec.camera == HlodCamera::Overview) { pose.y = 40; pose.z = -extent * 0.5f - 40; pose.pitch = -4; pose.yaw = 180; return pose; }
    if (spec.camera == HlodCamera::Open) { pose.y = extent * 0.25f; pose.pitch = -90; pose.yaw = 180; return pose; }
    // inside a ground-floor room facing its inner wall; at a window of the -z front looking out; in the grove; above the mansion
    if (spec.camera == HlodCamera::Room) { pose.x = -kMansionX * 0.5f + 4; pose.y = 1.7f; pose.z = -kMansionZ * 0.25f; pose.yaw = 270; return pose; }
    if (spec.camera == HlodCamera::Window) { pose.x = -kMansionX * 0.5f + 3.8f; pose.y = 1.7f; pose.z = -kMansionZ * 0.5f + 1.2f; pose.yaw = 0; return pose; }
    if (spec.camera == HlodCamera::Forest) { pose.x = kGroveX; pose.y = 1.8f; pose.z = 0; pose.yaw = 90; return pose; }
    if (spec.camera == HlodCamera::Above) { pose.y = 90; pose.z = -260; pose.pitch = -18; pose.yaw = 180; return pose; }
    // the street crossing nearest the centre
    if (spec.layout == HlodLayout::City) {
        const std::uint32_t side = city_side(spec.instances);
        pose.x = pose.z = -static_cast<float>(side) * kCityBlock * 0.5f + static_cast<float>(side / 2) * kCityBlock;
    }
    pose.y = 1.8f;
    pose.yaw = spec.camera == HlodCamera::Turn ? static_cast<float>((180 + 12 * (frame % 30)) % 360) : 180.0f;
    return pose;
}

bool parse_hlod_layout(std::string_view name, HlodLayout& out) noexcept {
    if (name == "scatter") out = HlodLayout::Scatter;
    else if (name == "city") out = HlodLayout::City;
    else if (name == "chapter") out = HlodLayout::Chapter;
    else return false;
    return true;
}

bool parse_hlod_camera(std::string_view name, HlodCamera& out) noexcept {
    if (name == "overview") out = HlodCamera::Overview;
    else if (name == "street") out = HlodCamera::Street;
    else if (name == "turn") out = HlodCamera::Turn;
    else if (name == "box") out = HlodCamera::Box;
    else if (name == "open") out = HlodCamera::Open;
    else if (name == "room") out = HlodCamera::Room;
    else if (name == "window") out = HlodCamera::Window;
    else if (name == "forest") out = HlodCamera::Forest;
    else if (name == "above") out = HlodCamera::Above;
    else return false;
    return true;
}

namespace {
// The occluders of `occluders`: a two-storey mansion of six rooms a storey with windows and doors, hills and a grove of trunks.
void add_hlod_occluders(Renderer& renderer, ecs::World& world, const GpuMaterial& plaster, HlodScene& out) {
    const std::uint32_t cube = renderer.meshes().add_primitive("hlod-scene/occluder-cube", make_cube(1));
    const std::uint32_t hill = renderer.meshes().add_primitive("hlod-scene/occluder-hill", make_sphere(1, 48, 24));
    GpuMaterial earth;
    earth.base_color[0] = 0.3f; earth.base_color[1] = 0.27f; earth.base_color[2] = 0.18f; earth.smoothness = 0.1f;
    GpuMaterial bark;
    bark.base_color[0] = 0.22f; bark.base_color[1] = 0.15f; bark.base_color[2] = 0.1f; bark.smoothness = 0.2f;
    renderer.bind_mesh(0x48E0010, cube);
    renderer.bind_mesh(0x48E0011, hill);
    renderer.bind_material(0x48E0012, renderer.materials().add("hlod-scene/occluder-plaster", plaster, "Lit", false, false));
    renderer.bind_material(0x48E0013, renderer.materials().add("hlod-scene/occluder-earth", earth, "Lit", false, false));
    renderer.bind_material(0x48E0014, renderer.materials().add("hlod-scene/occluder-bark", bark, "Lit", false, false));
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const auto add = [&](std::uint64_t mesh, std::uint64_t material, float x, float y, float z, float sx, float sy, float sz) {
        const ecs::Entity e = world.create(types);
        scene::Transform* tr = world.get<scene::Transform>(e);
        tr->position = {x, y, z};
        tr->scale = {sx, sy, sz};
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = mesh;
        mr->material.id = material;
        out.occluders.push_back(e);
    };
    // a box from (x0, y0, z0) to (x1, y1, z1) of the unit cube centred at the origin
    const auto box = [&](float x0, float y0, float z0, float x1, float y1, float z1) { add(0x48E0010, 0x48E0012, (x0 + x1) * 0.5f, (y0 + y1) * 0.5f, (z0 + z1) * 0.5f, x1 - x0, y1 - y0, z1 - z0); };
    constexpr float t = 0.4f, hx = kMansionX * 0.5f, hz = kMansionZ * 0.5f, window = 1.6f, sill = 0.9f, lintel = 2.4f, door = 1.2f;
    for (std::uint32_t s = 0; s <= kMansionStoreys; ++s) box(-hx, static_cast<float>(s) * kMansionStorey - (s == 0 ? 0.0f : t), -hz, hx, static_cast<float>(s) * kMansionStorey + (s == 0 ? t : 0.0f), hz);
    for (std::uint32_t s = 0; s < kMansionStoreys; ++s) {
        const float y0 = static_cast<float>(s) * kMansionStorey + (s == 0 ? t : 0.0f), y1 = static_cast<float>(s + 1) * kMansionStorey - t;
        // the fronts along x: piers between windows every 6 m, a sill below and a lintel above each window
        for (const float z : {-hz, hz - t}) {
            float x = -hx;
            for (float w = -hx + 3; w + window < hx - 1; w += 6) {
                box(x, y0, z, w, y1, z + t);
                box(w, y0, z, w + window, y0 + sill, z + t);
                box(w, y0 + lintel, z, w + window, y1, z + t);
                x = w + window;
            }
            box(x, y0, z, hx, y1, z + t);
        }
        // the sides along z, the -x side with a door on the ground storey
        for (const float x : {-hx, hx - t}) {
            if (x < 0 && s == 0) { box(x, y0, -hz + t, x + t, y1, -door * 0.5f); box(x, y0 + lintel, -door * 0.5f, x + t, y1, door * 0.5f); box(x, y0, door * 0.5f, x + t, y1, hz - t); }
            else box(x, y0, -hz + t, x + t, y1, hz - t);
        }
        // the inner walls: two across x and one along it, a door into each room
        for (const float x : {-kMansionX / 6, kMansionX / 6})
            for (const float c : {-hz * 0.5f, hz * 0.5f}) {
                const float za = c < 0 ? -hz + t : t * 0.5f, zb = c < 0 ? -t * 0.5f : hz - t;
                box(x - t * 0.5f, y0, za, x + t * 0.5f, y1, c - door * 0.5f);
                box(x - t * 0.5f, y0 + lintel, c - door * 0.5f, x + t * 0.5f, y1, c + door * 0.5f);
                box(x - t * 0.5f, y0, c + door * 0.5f, x + t * 0.5f, y1, zb);
            }
        for (const float c : {-kMansionX / 3, 0.0f, kMansionX / 3}) {
            const float xa = c < -1 ? -hx + t : c < 1 ? -kMansionX / 6 + t * 0.5f : kMansionX / 6 + t * 0.5f, xb = c < -1 ? -kMansionX / 6 - t * 0.5f : c < 1 ? kMansionX / 6 - t * 0.5f : hx - t;
            box(xa, y0, -t * 0.5f, c - door * 0.5f, y1, t * 0.5f);
            box(c - door * 0.5f, y0 + lintel, -t * 0.5f, c + door * 0.5f, y1, t * 0.5f);
            box(c + door * 0.5f, y0, -t * 0.5f, xb, y1, t * 0.5f);
        }
    }
    // hills on a ring around the mansion, deterministic
    Lcg rng{0xC0FFEEull};
    for (std::uint32_t h = 0; h < kHills; ++h) {
        const float a = static_cast<float>(h) / static_cast<float>(kHills) * 6.2831853f + rng.next() * 0.3f, r = 320 + 260 * rng.next();
        const float sx = 70 + 50 * rng.next(), sy = 22 + 14 * rng.next(), sz = 45 + 30 * rng.next();
        add(0x48E0011, 0x48E0013, static_cast<float>(core::detmath::cos(static_cast<double>(a))) * r, -4, static_cast<float>(core::detmath::sin(static_cast<double>(a))) * r, sx, sy, sz);
    }
    // the grove: trunks on a jittered disc
    for (std::uint32_t i = 0; i < kGroveTrunks; ++i) {
        const float a = rng.next() * 6.2831853f, r = kGroveRadius * std::sqrt(rng.next());
        const float x = kGroveX + static_cast<float>(core::detmath::cos(static_cast<double>(a))) * r, z = static_cast<float>(core::detmath::sin(static_cast<double>(a))) * r;
        if (std::fabs(x - kGroveX) < 2 && std::fabs(z) < 2) continue;  // the forest camera's own spot
        const float wx = 0.9f + 0.6f * rng.next(), wz = 0.9f + 0.6f * rng.next();
        add(0x48E0010, 0x48E0014, x, 6, z, wx, 12, wz);
    }
}
}  // namespace

RenderSettings hlod_scene_settings(std::uint32_t width, std::uint32_t height) {
    RenderSettings s;
    s.width = width; s.height = height;
    s.shadow_atlas = 2048;
    s.shadow_distance = 1500;
    s.depth_normals_prepass = false;  // contact shadows and the default prepass have their own scenes (manual 15, "Contact shadows")
    s.contact_shadows = ContactShadowsTier::Off;
    return s;
}

std::uint32_t hlod_scene_variants(const HlodSceneSpec& spec) noexcept { return spec.layout == HlodLayout::Chapter ? kChapterMeshes : std::clamp(spec.variants, 3u, 48u); }

namespace {

// Deterministic procedural LOD chains depend only on the shape count; cache them across builds in one process.
const std::vector<assets::MeshBlob>& cached_hlod_shapes(std::uint32_t shapes) {
    static std::mutex mu;
    static std::map<std::uint32_t, std::vector<assets::MeshBlob>> cache;
    std::lock_guard<std::mutex> lock(mu);
    const auto it = cache.find(shapes);
    if (it != cache.end()) return it->second;
    std::vector<assets::MeshBlob> blobs(shapes);
    for (std::uint32_t v = 0; v < shapes; ++v) {
        const std::uint32_t kind = v % 3;
        const float t = static_cast<float>(v) / static_cast<float>(shapes);
        assets::MeshPrimitive mesh;
        if (kind == 0) {
            const assets::MeshPrimitive crown = offset_mesh(make_sphere(3.0f + t, 32, 22), 0, 7, 0, 1, 1.3f, 1), trunk = offset_mesh(make_cube(1), 0, 2.5f, 0, 0.6f, 5, 0.6f);
            const assets::MeshPrimitive both[] = {crown, trunk};
            mesh = merge(both);
        } else if (kind == 1) {
            const assets::MeshPrimitive rock[] = {offset_mesh(make_sphere(2.0f, 28, 18), 0, 0.8f, 0, 1.4f + t, 0.7f, 1.1f)};
            mesh = merge(rock);
        } else {
            const assets::MeshPrimitive house[] = {offset_mesh(make_cube(1), 0, 2.5f, 0, 8, 5, 10), offset_mesh(make_sphere(1, 8, 4), 0, 5.0f, 0, 5.5f, 2.5f, 6.5f)};
            mesh = merge(house);
        }
        mesh.name = "hlod-scene/" + std::to_string(v);
        blobs[v] = assets::build_lod_chain(mesh, assets::MeshTarget{});
    }
    return cache.emplace(shapes, std::move(blobs)).first->second;
}

}  // namespace

bool build_hlod_scene(Renderer& renderer, ecs::World& world, const HlodSceneSpec& spec, const RenderSettings& settings, HlodScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = HlodScene{};
    const std::uint32_t variants = hlod_scene_variants(spec);
    const bool chapter = spec.layout == HlodLayout::Chapter;
    // the chapter's meshes repeat the 48 shapes as their own meshes; a kit of kChapterKit meshes shares kChapterKitMaterials materials
    const std::uint32_t shapes = chapter ? 48u : variants;
    const std::vector<assets::MeshBlob>& shape_blobs = cached_hlod_shapes(shapes);
    std::vector<GpuMaterial> shape_materials(shapes);
    std::vector<std::uint32_t> kit_materials;
    const float extent = hlod_scene_extent(spec);
    std::uint32_t box_mesh = 0;
    GpuMaterial box_material;
    // the kinds: trees (a crown on a trunk), rocks (a squashed sphere), houses (a box with a roof); each variant its own colour
    std::vector<assets::ImpostorPart> sources(variants);
    std::vector<std::uint32_t> meshes(variants), materials(variants);
    // the houses' plaster: courses of two tones, the texture the bake averages into the vertices
    std::vector<std::uint8_t> checker(64 * 64 * 4);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const bool joint = y % 8 == 0 || (x + (y / 8 % 2) * 8) % 16 == 0;
            const std::uint8_t c[4] = {static_cast<std::uint8_t>(joint ? 176 : 214), static_cast<std::uint8_t>(joint ? 168 : 160), static_cast<std::uint8_t>(joint ? 156 : 132), 255};
            std::memcpy(checker.data() + (static_cast<std::size_t>(y) * 64 + x) * 4, c, 4);
        }
    assets::Image checker_image;
    checker_image.width = checker_image.height = 64;
    checker_image.format = assets::PixelFormat::RGBA8;
    checker_image.srgb = true;
    checker_image.pixels = checker;
    const std::uint32_t checker_texture = renderer.textures().add_rgba8("hlod-scene/checker", 64, 64, checker, true);
    for (std::uint32_t v = 0; v < variants; ++v) {
        const std::uint32_t shape = v % shapes, kind = shape % 3;
        const float t = static_cast<float>(shape) / static_cast<float>(shapes);
        GpuMaterial m;
        if (v >= shapes) m = shape_materials[shape];
        else if (kind == 0) {
            m.base_color[0] = 0.12f + 0.1f * t; m.base_color[1] = 0.35f + 0.2f * t; m.base_color[2] = 0.1f; m.smoothness = 0.15f;
        } else if (kind == 1) {
            m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.35f + 0.25f * t; m.smoothness = 0.3f;
        } else {
            m.base_color[0] = 1; m.base_color[1] = 0.85f + 0.15f * t; m.base_color[2] = 0.8f; m.smoothness = 0.4f; m.metallic = kind == 2 && v % 2 == 0 ? 0.5f : 0.0f;
            m.base_map = checker_texture; m.sampler = renderer.textures().sampler();
            if (box_mesh == 0) { box_mesh = 0x48C0000 + v; box_material = m; }
        }
        const std::string name = "hlod-scene/" + std::to_string(v);
        if (v < shapes) shape_materials[v] = m;
        const assets::MeshBlob& blob = shape_blobs[shape];
        meshes[v] = renderer.meshes().add(name, blob);
        if (!chapter) materials[v] = renderer.materials().add(name, m, "Lit", false, false);
        else {
            const std::uint32_t k = v / kChapterKit * kChapterKitMaterials + v % kChapterKitMaterials;
            if (k >= kit_materials.size()) kit_materials.resize(k + 1, 0);
            if (kit_materials[k] == 0) kit_materials[k] = renderer.materials().add("hlod-scene/kit-" + std::to_string(k), m, "Lit", false, false);
            materials[v] = kit_materials[k];
        }
        if (meshes[v] == 0 || renderer.materials().record(materials[v]) == nullptr) { error = "the acceptance scene's meshes or materials did not upload"; return false; }
        renderer.bind_mesh(0x48C0000 + v, meshes[v]);
        renderer.bind_material(0x48D0000 + v, materials[v]);
        if (!spec.bake) continue;
        // the bake's source: the lowest LOD with the material as the GPU draws it
        sources[v].mesh = blob.lods.back().mesh;
        ImpostorMaps maps;
        if (kind == 2) maps.base = &checker_image;
        sources[v].surface = impostor_surface(*renderer.materials().record(materials[v]), false, maps);
    }
    // the ground: one plane under everything, not static
    {
        const std::uint32_t plane = renderer.meshes().add_primitive("hlod-scene/ground", make_plane(extent * 1.1f, 32));
        GpuMaterial g;
        g.base_color[0] = 0.28f; g.base_color[1] = 0.32f; g.base_color[2] = 0.22f; g.smoothness = 0.1f;
        const std::uint32_t gm = renderer.materials().add("hlod-scene/ground", g, "Lit", false, false);
        renderer.bind_mesh(0x48E0001, plane);
        renderer.bind_material(0x48E0002, gm);
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        out.ground = world.create(types);
        MeshRenderer* mr = world.get<MeshRenderer>(out.ground);
        mr->mesh.id = 0x48E0001; mr->material.id = 0x48E0002;
    }
    // the props, placed by a seeded stream
    std::vector<HlodPart> parts;
    parts.reserve(spec.instances);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const ecs::TypeId prop_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>(), ecs::type_id<ecs::StableId>()};
    for (const HlodPlacement& pl : hlod_scene_placements(spec)) {
        const std::uint32_t v = pl.variant;
        const ecs::Entity e = world.create(prop_types);
        world.get<ecs::StableId>(e)->value = kHlodScenePropStable + out.props.size();
        scene::Transform* tr = world.get<scene::Transform>(e);
        tr->position = {pl.x, 0, pl.z};
        tr->rotation = quat_from_euler_degrees(0, pl.yaw, 0);
        tr->scale = {pl.scale, pl.scale, pl.scale};
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = 0x48C0000 + v; mr->material.id = 0x48D0000 + v;
        mr->is_static = true;
        mr->lod_fade_width = 0.2f;
        out.props.push_back(e);
        HlodPart p;
        p.source = v;
        const auto matrix = scene::local_matrix(*tr);
        std::memcpy(p.world.m, matrix.m, sizeof(p.world.m));
        p.stable = world.get_read<ecs::StableId>(e)->value;
        parts.push_back(p);
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(extra);
        world.get<scene::Transform>(out.sun)->rotation = quat_from_euler_degrees(-35, 40, 0);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.2f); sun->color = {1, 0.96f, 0.88f, 1}; sun->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(extra);
        scene::Transform* tr = world.get<scene::Transform>(out.camera);
        const HlodCameraPose pose = hlod_scene_camera(spec, 0);
        tr->position = {pose.x, pose.y, pose.z};
        tr->rotation = quat_from_euler_degrees(pose.pitch, pose.yaw, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 55; cam->clear_color = {0.5f, 0.62f, 0.8f, 1}; cam->clear_flags = CameraClearFlags::SolidColor; cam->msaa = 1; cam->near_plane = 0.5f; cam->far_plane = extent * 1.6f;
        if (spec.camera == HlodCamera::Box) {
            // a house drawn from inside too, around the camera, not a member of any cell
            const std::uint32_t walls = renderer.materials().add("hlod-scene/box", box_material, "Lit", false, true);
            renderer.bind_material(0x48E0003, walls);
            out.box = world.create(types);
            world.get<scene::Transform>(out.box)->position = {pose.x, 0, pose.z};
            MeshRenderer* mr = world.get<MeshRenderer>(out.box);
            mr->mesh.id = box_mesh; mr->material.id = 0x48E0003;
        }
    }
    if (spec.occluders) add_hlod_occluders(renderer, world, box_material, out);
    if (!spec.bake) { world.advance_tick(); return true; }
    // the bake, all cells
    std::vector<core::Sha256> digests(variants);
    for (std::uint32_t v = 0; v < variants; ++v) digests[v] = core::sha256(sources[v].mesh.name + std::to_string(v));
    const assets::HlodSettings hs = hlod_settings(settings);
    const std::vector<HlodCellPlan> plans = plan_hlod_cells(parts, digests, hs);
    std::vector<double> ms;
    const auto start = std::chrono::steady_clock::now();
    if (!bake_hlod_plans(sources, parts, plans, hs, out.proxies, ms, error)) return false;
    out.bake_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    for (const assets::HlodProxy& p : out.proxies) { out.proxy_triangles += p.indices.size() / 3; out.source_triangles += p.source_triangles; }
    if (!renderer.add_hlod_proxies("hlod-scene", out.proxies, error)) return false;
    world.advance_tick();
    return true;
}

// ---- jage hlod ----------------------------------------------------------------------------

namespace {

struct ZoneCoverage {
    double frame_ns = 0, coverage = 0, leaf_coverage = 0;
};

ZoneCoverage hlod_zone_coverage(const std::vector<core::ZoneRow>& rows) {
    static constexpr std::string_view kDivided[] = {
        "bench.step/frame", "bench.step/frame/render", "bench.step/frame/render/begin-frame",
        "bench.step/frame/render/record-frame", "bench.step/frame/render/record-frame/build-frame",
        "bench.step/frame/render/record-frame/build-shadows"
    };
    ZoneCoverage out;
    double unnamed = 0, parents = 0;
    for (const core::ZoneRow& r : rows) {
        if (r.path == "bench.step/frame") out.frame_ns = r.mean_ns;
        if (r.leaf || !(r.path == "bench.step/frame" || r.path.starts_with("bench.step/frame/"))) continue;
        parents += r.self_ns;
        if (std::find(std::begin(kDivided), std::end(kDivided), r.path) != std::end(kDivided)) unnamed += r.self_ns;
    }
    out.coverage = out.frame_ns > 0 ? 1.0 - unnamed / out.frame_ns : 0;
    out.leaf_coverage = out.frame_ns > 0 ? 1.0 - parents / out.frame_ns : 0;
    return out;
}

bool parse_uint(std::string_view text, std::uint32_t& out) {
    if (text.empty() || text.size() > 10 || text.find_first_not_of("0123456789") != std::string_view::npos) return false;
    const unsigned long long v = std::strtoull(std::string(text).c_str(), nullptr, 10);
    if (v > 4294967295ULL) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool parse_size_arg(std::string_view text, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = text.find('x');
    return x != std::string_view::npos && parse_uint(text.substr(0, x), w) && parse_uint(text.substr(x + 1), h);
}

constexpr core::BenchParameter kHlodParams[] = {
    {"instances", "20000", "prop count"},
    {"layout", "scatter", "scatter, city or chapter"},
    {"camera", "overview", "overview, street, turn, box, open, room, window, forest or above"},
    {"proxies", "off", "on, off, none or streamed"},
    {"extent", "4096", "scatter square side in metres"},
    {"variants", "12", "distinct prop variants (3 to 48)"},
    {"seed", "1", "placement seed"},
    {"upscaler", "none", "none, fsr, xess, or bicubic-fsr and bicubic-xess: the bicubic upscale at that backend's render scale of the mode"},
    {"upscaler_mode", "quality", "native_aa, quality, balanced, performance or ultra_performance"},
};

core::BenchOutcome run_hlod_bench(core::BenchSession& session, const void* user, std::string& error) {
    HlodSceneSpec spec;
    std::int64_t instances = 0, variants = 0, seed = 0, extent = 0;
    if (!session.integer("instances", 1, 1000000, instances, error) ||
        !session.integer("variants", 3, 48, variants, error) ||
        !session.integer("seed", 0, 4294967295LL, seed, error) ||
        !session.integer("extent", 16, 1000000, extent, error)) {
        return core::BenchOutcome::BadInput;
    }
    spec.instances = static_cast<std::uint32_t>(instances);
    spec.variants = static_cast<std::uint32_t>(variants);
    spec.seed = static_cast<std::uint32_t>(seed);
    spec.extent = static_cast<float>(extent);
    if (!parse_hlod_layout(session.text("layout"), spec.layout)) {
        error = "layout is scatter, city or chapter";
        return core::BenchOutcome::BadInput;
    }
    if (!parse_hlod_camera(session.text("camera"), spec.camera)) {
        error = "camera is overview, street, turn, box, open, room, window, forest or above";
        return core::BenchOutcome::BadInput;
    }
    const std::string_view proxies = session.text("proxies");
    if (proxies != "on" && proxies != "off" && proxies != "none" && proxies != "streamed") {
        error = "proxies is on, off, none or streamed";
        return core::BenchOutcome::BadInput;
    }

    const auto* req = static_cast<const HlodSceneRequest*>(user);
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<r::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    RenderSettings settings = hlod_scene_settings(session.setup().width, session.setup().height);
    settings.hlod = proxies == "on";
    spec.bake = proxies != "none";
    if (!apply_upscaler_bench_params(session, settings, error)) return core::BenchOutcome::BadInput;
    if (req != nullptr) {
        settings.debug_view = req->debug_view;
        settings.cull_stage = req->cull_stage;
        settings.draw_count = req->draw_count;
        settings.occlusion = req->occlusion;
        settings.occlusion_view_level = req->occlusion_level;
        settings.occlusion_shadows = req->occlusion_shadows;
        settings.sun_shadow_cache = settings.local_shadow_cache = req->shadow_cache;
        settings.occlusion_depth_normals = req->occlusion_depth_normals;
        settings.depth_normals_prepass = req->depth_normals;
        spec.occluders = req->occluders;
    }
    HlodScene hs;
    if (!build_hlod_scene(renderer, world, spec, settings, hs, error)) return core::BenchOutcome::Failed;
    if (proxies == "none" || proxies == "streamed") renderer.remove_hlod_proxies("hlod-scene");
    if (proxies == "streamed") {
        std::map<std::pair<std::int32_t, std::int32_t>, std::vector<assets::HlodProxy>> sets;
        for (const assets::HlodProxy& p : hs.proxies)
            sets[{p.cell_x >= 0 ? p.cell_x / 2 : (p.cell_x - 1) / 2, p.cell_z >= 0 ? p.cell_z / 2 : (p.cell_z - 1) / 2}].push_back(p);
        for (const auto& [at, list] : sets) {
            const std::string key = "chunk:" + std::to_string(at.first) + "_" + std::to_string(at.second);
            if (!renderer.add_streamed_hlod_set(key, Renderer::prepare_hlod_proxies(list), error)) return core::BenchOutcome::Failed;
            renderer.set_streamed_hlod_sources(key, true);
        }
    }
    if (req != nullptr && !req->still.empty()) {
        std::vector<std::uint8_t> pixels;
        if (!renderer.render_to_image(world, settings, pixels, error)) return core::BenchOutcome::Failed;
        assets::Image img;
        img.width = settings.width;
        img.height = settings.height;
        img.pixels = std::move(pixels);
        if (!platform::write_file(std::string(req->still), assets::encode_png(img))) {
            error = "cannot write " + std::string(req->still);
            return core::BenchOutcome::Failed;
        }
    }

    using core::json::Value;
    session.fact("extent", Value(static_cast<double>(hlod_scene_extent(spec))));
    session.fact("cells", Value(static_cast<std::int64_t>(hs.proxies.size())));
    session.fact("proxy_triangles", Value(static_cast<std::int64_t>(hs.proxy_triangles)));
    session.fact("source_triangles", Value(static_cast<std::int64_t>(hs.source_triangles)));
    session.fact("bake_ms", Value(hs.bake_ms));

    struct HookState {
        const HlodSceneSpec* spec;
        ecs::World* world;
        ecs::Entity camera;
        Renderer* renderer;
        RenderSettings* settings;
        std::uint32_t freeze_from;
        HlodSceneRun* run;
    } state{&spec, &world, hs.camera, &renderer, &settings, req != nullptr ? req->freeze_from : 0xFFFFFFFFu, req != nullptr ? req->run : nullptr};
    BenchFrameHooks hooks;
    hooks.user = &state;
    if (spec.camera == HlodCamera::Turn || state.freeze_from != 0xFFFFFFFFu) {
        hooks.before_step = [](void* u, std::uint64_t step) {
            auto* st = static_cast<HookState*>(u);
            st->settings->freeze_culling = step >= st->freeze_from;
            if (st->spec->camera == HlodCamera::Turn) {
                const HlodCameraPose pose = hlod_scene_camera(*st->spec, static_cast<std::uint32_t>(step + 1));
                st->world->get<scene::Transform>(st->camera)->rotation = quat_from_euler_degrees(pose.pitch, pose.yaw, 0);
                st->world->advance_tick();
            }
        };
    }
    if (state.run != nullptr) {
        state.run->reserve(session.setup().warmup + session.setup().steps);
        hooks.after_step = [](void* u, std::uint64_t) {
            auto* st = static_cast<HookState*>(u);
            st->run->add(st->renderer->stats(), st->renderer->shadow_views(), st->renderer->shadow_buckets());
        };
    }
    const core::BenchOutcome out = run_bench_frames(session, *dev, renderer, world, settings, hooks, error);
    if (out == core::BenchOutcome::Ran && state.run != nullptr) {
        state.run->zones = session.zones();
        state.run->last = renderer.stats();
    }
    return out;
}

int hlod_scene_command(std::span<const std::string_view> args) {
    std::uint32_t width = 1280, height = 720, frames = 30, debug_view = 0, freeze_from = 0xFFFFFFFFu;
    std::map<std::string, std::string> params;
    params["proxies"] = "on";
    bool zones = false, profiler = true, extent_given = false, camera_given = false, occluders = false;
    CullStage stage = CullStage::Auto;
    bool draw_count = true;
    Occlusion occlusion = Occlusion::Off, occlusion_shadows = Occlusion::Auto, occlusion_depth_normals = Occlusion::Auto;
    bool shadow_cache = true, depth_normals = false;
    std::uint32_t occlusion_level = 0;
    std::string out_png, report;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--instances" && has) { params["instances"] = next; ++i; }
        else if (args[i] == "--extent" && has) { params["extent"] = next; extent_given = true; ++i; }
        else if (args[i] == "--variants" && has) { params["variants"] = next; ++i; }
        else if (args[i] == "--seed" && has) { params["seed"] = next; ++i; }
        else if (args[i] == "--frames" && has && parse_uint(next, frames)) ++i;
        else if (args[i] == "--debug-view" && has && parse_uint(next, debug_view)) ++i;
        else if (args[i] == "--size" && has && parse_size_arg(next, width, height)) ++i;
        else if (args[i] == "--proxies" && has) { params["proxies"] = next; ++i; }
        else if (args[i] == "--layout" && has) { params["layout"] = next; ++i; }
        else if (args[i] == "--camera" && has) { params["camera"] = next; camera_given = true; ++i; }
        else if (args[i] == "--profiler" && has && (next == "on" || next == "off")) { profiler = next == "on"; ++i; }
        else if (args[i] == "--cull-stage" && has && (next == "auto" || next == "cpu" || next == "gpu")) { stage = next == "gpu" ? CullStage::Gpu : next == "cpu" ? CullStage::Cpu : CullStage::Auto; ++i; }
        else if (args[i] == "--draw-count" && has && (next == "on" || next == "off")) { draw_count = next == "on"; ++i; }
        else if (args[i] == "--occlusion" && has && (next == "auto" || next == "on" || next == "off")) { occlusion = next == "on" ? Occlusion::On : next == "off" ? Occlusion::Off : Occlusion::Auto; ++i; }
        else if (args[i] == "--occlusion-level" && has && parse_uint(next, occlusion_level)) ++i;
        else if (args[i] == "--occlusion-shadows" && has && (next == "auto" || next == "on" || next == "off")) { occlusion_shadows = next == "on" ? Occlusion::On : next == "off" ? Occlusion::Off : Occlusion::Auto; ++i; }
        else if (args[i] == "--shadow-cache" && has && (next == "on" || next == "off")) { shadow_cache = next == "on"; ++i; }
        else if (args[i] == "--occlusion-depth-normals" && has && (next == "auto" || next == "on" || next == "off")) { occlusion_depth_normals = next == "on" ? Occlusion::On : next == "off" ? Occlusion::Off : Occlusion::Auto; ++i; }
        else if (args[i] == "--depth-normals" && has && (next == "on" || next == "off")) { depth_normals = next == "on"; ++i; }
        else if (args[i] == "--occluders") occluders = true;
        else if (args[i] == "--freeze-culling" && has && parse_uint(next, freeze_from)) ++i;
        else if (args[i] == "--zones") zones = true;
        else if (args[i] == "--out" && has) { out_png = next; ++i; }
        else if (args[i] == "--report" && has) { report = next; ++i; }
        else { std::printf("unknown argument %s\n", std::string(args[i]).c_str()); return 2; }
    }
    if (width == 0 || height == 0 || frames == 0) {
        std::printf("--frames and --size must be positive\n");
        return 2;
    }
    const bool is_city = params.contains("layout") && params["layout"] == "city";
    if (is_city && extent_given) { std::printf("--extent sizes the scatter layout: the city's square follows --instances\n"); return 2; }
    if (zones && !profiler) { std::printf("--zones reads the profiler: it cannot be off\n"); return 2; }
    if (!camera_given && is_city) params["camera"] = "street";

    core::BenchOptions options;
    options.steps = frames;
    options.warmup = 0;
    options.width = width;
    options.height = height;
    options.cpu_zones = profiler;
    for (const auto& [k, v] : params) options.parameters.emplace_back(k, v);

    HlodSceneRun run;
    run.draw_count = draw_count;
    run.occluders = occluders;
    run.occlusion = occlusion;
    HlodSceneRequest request{debug_view, out_png, &run, stage, draw_count, occlusion, occlusion_level, occluders, freeze_from, occlusion_shadows, shadow_cache, occlusion_depth_normals, depth_normals};
    core::BenchScene scene = *core::find_bench_scene("renderer/hlod");
    scene.user = &request;
    core::BenchSetup setup;
    std::string error;
    if (!core::make_bench_setup(scene, options, setup, error)) { std::printf("%s\n", error.c_str()); return 2; }
    core::json::Value record;
    const core::BenchOutcome out = core::run_bench_setup(scene, setup, record, error);
    if (out == core::BenchOutcome::BadInput) { std::printf("%s\n", error.c_str()); return 2; }
    if (out != core::BenchOutcome::Ran) { std::printf("%s\n", error.c_str()); return 1; }
    run.record = std::move(record);

    const core::json::Value& rec = run.record;
    const core::json::Value& rp = *rec.find("parameters");
    const core::json::Value& rf = *rec.find("facts");
    const core::json::Value& metrics = *rec.find("metrics");
    const core::json::Value& frame_ms = *metrics.find("frame_ms");
    const core::json::Value* gpu_frame = metrics.find("gpu_frame_ms");
    const double cpu_ms = frame_ms.find("p50")->as_double();
    const double hlod_ms = core::quantile_nearest_rank(run.hlod_ms, 0.50);
    const RenderStats& st = run.last;
    const double n = static_cast<double>(std::max(1u, frames));
    const auto instances_n = static_cast<unsigned>(std::strtoull(rp.find("instances")->as_string().c_str(), nullptr, 10));
    const std::string& layout_s = rp.find("layout")->as_string();
    const auto variants_n = layout_s == "chapter" ? 4600u : static_cast<unsigned>(std::strtoull(rp.find("variants")->as_string().c_str(), nullptr, 10));
    const std::string& mode = rp.find("proxies")->as_string();
    const std::string& backend_s = rec.find("machine")->find("backend")->as_string();
    std::printf("acceptance scene: %u props of %u kinds (%s) over %.0f m square, %lld cells of %.0f m, baked in %.1f ms: %lld proxy triangles from %lld source triangles\n",
                instances_n, variants_n, layout_s.c_str(), rf.find("extent")->as_double(), static_cast<long long>(rf.find("cells")->as_int()),
                static_cast<double>(hlod_scene_settings().hlod_cell_size), rf.find("bake_ms")->as_double(),
                static_cast<long long>(rf.find("proxy_triangles")->as_int()), static_cast<long long>(rf.find("source_triangles")->as_int()));
    std::printf("proxies %s at %ux%u: %u draws, %llu triangles, %u visible, %u proxy draws (%llu triangles), %u sources behind proxies, %u cells fading, %u shadow draws (%u of proxies), %llu shadow triangles\n",
                mode.c_str(), width, height, st.draws, static_cast<unsigned long long>(st.triangles), st.visible, st.hlod_proxy_draws,
                static_cast<unsigned long long>(st.hlod_proxy_triangles), st.hlod_culled_sources, st.hlod_fading_cells, st.shadow_draws, st.hlod_shadow_draws,
                static_cast<unsigned long long>(st.shadow_triangles));
    std::printf("instance store: %u records, %.1f written and %.0f bytes uploaded a frame (%llu at most), %.1f frame records, %.0f list bytes\n",
                st.store_records, run.store_written / n, run.store_bytes / n, static_cast<unsigned long long>(st.store_bytes_peak), run.frame_records / n, run.list_bytes / n);
    if (run.occlusion_frames > 0) {
        const double on = run.occlusion_frames;
        std::printf("occlusion on %.0f of %u frames (%.0f cuts): %.1f tested, %.1f culled (%.0f of %.0f triangles), %.1f in phase one (%.0f triangles, %.1f prepass draws), %.1f in phase two a frame\n", on, frames, run.cuts, run.tested / on, run.occluded / on,
                    run.occluded_triangles / on, run.tested_triangles / on, run.phase_one / on, run.phase_one_triangles / on, run.prepass_draws / on, run.phase_two / on);
    }
    if (run.dn_frames > 0) {
        const double on = run.dn_frames;
        std::printf("depth-normals prepass on the occlusion lists on %.0f of %u frames: %.1f entries (%.0f triangles) left out a frame\n", on, frames, run.dn_culled / on, run.dn_culled_triangles / on);
    }
    if (run.shadow_test_frames > 0) {
        const double on = run.shadow_test_frames;
        std::printf("shadow views tested on %.0f of %u frames: %.1f froxels reached, %.1f casters tested, %.1f culled (%.0f of %.0f triangles) a frame\n", on, frames, run.froxels / on, run.shadow_tested / on, run.shadow_culled / on,
                    run.shadow_culled_triangles / on, run.shadow_tested_triangles / on);
    }
    if (freeze_from != 0xFFFFFFFFu) std::printf("culling frozen from frame %u: %.1f visible a frame while frozen\n", freeze_from, frames > freeze_from ? run.visible_frozen / static_cast<double>(frames - freeze_from) : 0.0);
    if (gpu_frame != nullptr)
        std::printf("frame over %u frames: CPU median %.3f ms, GPU median %.3f ms, far-field bookkeeping median %.4f ms (%s)\n", frames, cpu_ms, gpu_frame->find("p50")->as_double(), hlod_ms, backend_s.c_str());
    else
        std::printf("frame over %u frames: CPU median %.3f ms, GPU median not measured, far-field bookkeeping median %.4f ms (%s)\n", frames, cpu_ms, hlod_ms, backend_s.c_str());
    if (zones) {
        const std::vector<core::ZoneRow> rows = run.zones.rows();
        const ZoneCoverage cov = hlod_zone_coverage(rows);
        const bool zones_complete = rec.find("conditions")->find("cpu_zones_complete")->as_bool();
        for (const core::ZoneRow& r : rows)
            if (r.mean_ns >= cov.frame_ns * 0.01)
                std::printf("zone %s: mean %.3f ms, p50 %.3f, p99 %.3f, self %.3f, %.2f calls a frame\n", r.path.c_str(), r.mean_ns / 1e6, r.p50_ns / 1e6, r.p99_ns / 1e6, r.self_ns / 1e6, r.calls_per_frame);
        std::printf("zones name %.1f %% of the frame, its leaves %.1f %%%s\n", cov.coverage * 100, cov.leaf_coverage * 100, zones_complete ? "" : " (a ring dropped zones: fewer frames between captures)");
    }
    if (!report.empty()) {
        if (!platform::write_text(report, core::json::write(hlod_scene_report(run, zones)) + "\n")) { std::printf("cannot write %s\n", report.c_str()); return 1; }
    }
    return 0;
}

// The acceptance scene at 2000 props: proxies draw beyond the switch distance, a band cross-fades, two frames are equal.
bool probe_far_field_proxies() {
    constexpr std::string_view kProbe = "far-field-proxies";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;  // no image on the null backend
    const jobs::ScopedStart pool;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    const RenderSettings settings = hlod_scene_settings();
    HlodSceneSpec spec;
    spec.instances = 2000;
    spec.extent = 2048;
    HlodScene hs;
    if (!build_hlod_scene(renderer, world, spec, settings, hs, error)) return probe_failed(kProbe, "scene: " + error);
    std::vector<std::uint8_t> first, second;
    if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, "first frame: " + error);
    const RenderStats st = renderer.stats();
    if (st.hlod_proxy_draws == 0 || st.hlod_culled_sources == 0 || st.hlod_shadow_draws == 0 || st.hlod_stale_cells != 0)
        return probe_failed(kProbe, std::to_string(st.hlod_proxy_draws) + " proxy draws, " + std::to_string(st.hlod_culled_sources) + " culled sources, " + std::to_string(st.hlod_shadow_draws) + " shadow draws, " + std::to_string(st.hlod_stale_cells) + " stale cells");
    if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, "second frame: " + error);
    return probe_frames_equal(kProbe, "far field", first, second, settings.width);
}

// The proxy program under the low profile (its material block bound, no bindless): its variant and every bit, all compile clean.
bool probe_far_field_proxies_low_profile() {
    const std::string lib = shaders::engine_library_path();
    RenderSettings s;
    std::vector<std::string> issues;
    render_settings_from_json(renderer_profile_defaults("low"), s, issues);
    const std::uint32_t profile_variant = hlod_variant(s, GpuMaterial{}, false, true);
    const std::uint32_t every = profile_variant | kLitLodFade | kLitDebug | kLitProbeBlend | kLitVertexLights;
    for (const std::uint32_t v : {profile_variant, every}) {
        const std::string generic = "<" + std::to_string(v & ~static_cast<std::uint32_t>(kLitSpecialised)) + ">";
        const std::pair<std::string, shaders::Stage> entries[] = {{"vsHlod" + generic, shaders::Stage::Vertex}, {"fsHlod" + generic, shaders::Stage::Fragment}, {"fsHlodDepthNormals" + generic, shaders::Stage::Fragment}};
        for (const auto& [entry, stage] : entries) {
            shaders::CompileRequest req;
            req.source_path = platform::join(platform::join(lib, "renderer"), "hlod.slang");
            req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
            req.entry = entry;
            req.stage = stage;
            req.target = shaders::Target::Spirv;
            req.profile = "low";
            if (!probe_compiles_clean("far-field-proxies-low-profile", req)) return false;
        }
    }
    return true;
}

}  // namespace

void HlodSceneRun::reserve(std::uint32_t steps) {
    hlod_ms.reserve(steps);
}

void HlodSceneRun::add(const RenderStats& st, std::span<const ShadowView> views, std::span<const Bucket> buckets) {
    hlod_ms.push_back(static_cast<double>(st.hlod_ns) / 1e6);
    instances += st.instances;
    visible += st.visible;
    draws += st.draws;
    triangles += static_cast<double>(st.triangles);
    shadow_views += st.shadow_views;
    shadow_casters += st.shadow_casters;
    shadow_draws += st.shadow_draws;
    shadow_triangles += static_cast<double>(st.shadow_triangles);
    store_written += st.store_written;
    store_bytes += static_cast<double>(st.store_bytes);
    frame_records += st.store_frame_records;
    list_bytes += static_cast<double>(st.visible_bytes);
    visible_frozen += st.culling_frozen ? st.visible : 0;
    if (st.occlusion) {
        occlusion_frames += 1;
        tested += st.occlusion_tested;
        occluded += st.occlusion_culled;
        phase_one += st.occlusion_phase_one;
        phase_two += st.occlusion_phase_two;
        prepass_draws += st.occlusion_prepass_draws;
        tested_triangles += static_cast<double>(st.occlusion_tested_triangles);
        occluded_triangles += static_cast<double>(st.occlusion_culled_triangles);
        phase_one_triangles += static_cast<double>(st.occlusion_phase_one_triangles);
        cuts += st.occlusion_cut ? 1 : 0;
    }
    if (st.occlusion_depth_normals) {
        dn_frames += 1;
        dn_culled += st.occlusion_depth_normals_culled;
        dn_culled_triangles += static_cast<double>(st.occlusion_depth_normals_culled_triangles);
    }
    if (st.occlusion_shadows) {
        shadow_test_frames += 1;
        froxels += st.occlusion_shadow_froxels;
        shadow_tested += st.occlusion_shadow_casters_tested;
        shadow_culled += st.occlusion_shadow_casters_culled;
        shadow_tested_triangles += static_cast<double>(st.occlusion_shadow_tested_triangles);
        shadow_culled_triangles += static_cast<double>(st.occlusion_shadow_culled_triangles);
    }
    if (casters_per_view.size() < views.size()) casters_per_view.resize(views.size(), 0);
    for (std::size_t v = 0; v < views.size(); ++v)
        for (std::uint32_t b = views[v].first_bucket; b < views[v].first_bucket + views[v].bucket_count && b < buckets.size(); ++b)
            casters_per_view[v] += buckets[b].instance_count;
}

core::json::Value hlod_scene_report(const HlodSceneRun& run, bool zones) {
    using core::json::Value;
    const Value& rec = run.record;
    const Value& r_run = *rec.find("run");
    const Value& rp = *rec.find("parameters");
    const Value& rf = *rec.find("facts");
    const Value& rc = *rec.find("conditions");
    const Value& rm = *rec.find("metrics");
    const Value& fm = *rm.find("frame_ms");
    const Value* gm = rm.find("gpu_frame_ms");
    const std::int64_t steps = r_run.find("steps")->as_int();
    const double n = static_cast<double>(std::max<std::int64_t>(1, steps));
    const RenderStats& st = run.last;
    core::json::Object o;
    o.emplace_back("layout", *rp.find("layout"));
    o.emplace_back("camera", *rp.find("camera"));
    o.emplace_back("extent", *rf.find("extent"));
    o.emplace_back("width", *r_run.find("width"));
    o.emplace_back("height", *r_run.find("height"));
    o.emplace_back("frames", Value(steps));
    o.emplace_back("profiler", *rc.find("cpu_zones"));
    o.emplace_back("proxies", *rp.find("proxies"));
    o.emplace_back("instances", Value(static_cast<std::int64_t>(std::strtoll(rp.find("instances")->as_string().c_str(), nullptr, 10))));
    o.emplace_back("cells", *rf.find("cells"));
    o.emplace_back("bake_ms", *rf.find("bake_ms"));
    o.emplace_back("proxy_triangles", *rf.find("proxy_triangles"));
    o.emplace_back("source_triangles", *rf.find("source_triangles"));
    o.emplace_back("draws", Value(static_cast<std::int64_t>(st.draws)));
    o.emplace_back("triangles", Value(static_cast<std::int64_t>(st.triangles)));
    o.emplace_back("proxy_draws", Value(static_cast<std::int64_t>(st.hlod_proxy_draws)));
    o.emplace_back("culled_sources", Value(static_cast<std::int64_t>(st.hlod_culled_sources)));
    o.emplace_back("shadow_draws", Value(static_cast<std::int64_t>(st.shadow_draws)));
    o.emplace_back("draw_count", Value(run.draw_count));
    o.emplace_back("occluders", Value(run.occluders));
    o.emplace_back("occlusion", Value(run.occlusion == Occlusion::On ? "on" : run.occlusion == Occlusion::Off ? "off" : "auto"));
    {
        const double on = std::max(1.0, run.occlusion_frames);
        core::json::Object occ;
        occ.emplace_back("frames", Value(run.occlusion_frames));
        occ.emplace_back("cuts", Value(run.cuts));
        occ.emplace_back("tested", Value(run.tested / on));
        occ.emplace_back("culled", Value(run.occluded / on));
        occ.emplace_back("tested_triangles", Value(run.tested_triangles / on));
        occ.emplace_back("culled_triangles", Value(run.occluded_triangles / on));
        occ.emplace_back("phase_one", Value(run.phase_one / on));
        occ.emplace_back("phase_one_triangles", Value(run.phase_one_triangles / on));
        occ.emplace_back("phase_two", Value(run.phase_two / on));
        occ.emplace_back("prepass_draws", Value(run.prepass_draws / on));
        o.emplace_back("occlusion_stats", Value(std::move(occ)));
    }
    o.emplace_back("draw_runs", Value(static_cast<std::int64_t>(st.draw_runs)));
    o.emplace_back("run_keys", Value(static_cast<std::int64_t>(st.run_keys)));
    o.emplace_back("run_draws", Value(static_cast<std::int64_t>(st.run_draws)));
    o.emplace_back("cpu_ms", *fm.find("p50"));
    o.emplace_back("cpu_mean_ms", *fm.find("mean"));
    o.emplace_back("cpu_p99_ms", *fm.find("p99"));
    if (gm != nullptr) o.emplace_back("gpu_ms", *gm->find("p50"));
    std::vector<double> hlod_copy = run.hlod_ms;
    o.emplace_back("hlod_ms", Value(core::quantile_nearest_rank(hlod_copy, 0.50)));
    o.emplace_back("streamed_sets", Value(static_cast<std::int64_t>(st.hlod_streamed_sets)));
    core::json::Object per_frame;
    per_frame.emplace_back("extracted_instances", Value(run.instances / n));
    per_frame.emplace_back("visible", Value(run.visible / n));
    per_frame.emplace_back("draws", Value(run.draws / n));
    per_frame.emplace_back("triangles", Value(run.triangles / n));
    per_frame.emplace_back("shadow_views", Value(run.shadow_views / n));
    per_frame.emplace_back("shadow_casters", Value(run.shadow_casters / n));
    per_frame.emplace_back("shadow_draws", Value(run.shadow_draws / n));
    per_frame.emplace_back("shadow_triangles", Value(run.shadow_triangles / n));
    per_frame.emplace_back("store_written", Value(run.store_written / n));
    per_frame.emplace_back("store_bytes", Value(run.store_bytes / n));
    per_frame.emplace_back("frame_records", Value(run.frame_records / n));
    per_frame.emplace_back("list_bytes", Value(run.list_bytes / n));
    o.emplace_back("store", store_stats_json(st));
    core::json::Array casters;
    for (const double c : run.casters_per_view) casters.emplace_back(c / n);
    per_frame.emplace_back("casters_per_view", Value(std::move(casters)));
    o.emplace_back("per_frame", Value(std::move(per_frame)));
    struct PassRow { std::string name; double p50_ms; std::int64_t frames; };
    std::vector<PassRow> passes;
    for (const Value& p : rm.find("gpu_passes")->as_array())
        passes.push_back({p.find("name")->as_string(), p.find("p50_ms")->as_double(), p.find("frames")->as_int()});
    std::stable_sort(passes.begin(), passes.end(), [](const PassRow& a, const PassRow& b) { return a.p50_ms > b.p50_ms; });
    core::json::Array pass_rows;
    for (const PassRow& p : passes) {
        core::json::Object row;
        row.emplace_back("name", Value(p.name));
        row.emplace_back("gpu_ms", Value(p.p50_ms));
        row.emplace_back("frames", Value(p.frames));
        pass_rows.emplace_back(std::move(row));
    }
    o.emplace_back("passes", Value(std::move(pass_rows)));
    if (zones) {
        const ZoneCoverage cov = hlod_zone_coverage(run.zones.rows());
        o.emplace_back("zone_coverage", Value(cov.coverage));
        o.emplace_back("zone_leaf_coverage", Value(cov.leaf_coverage));
        o.emplace_back("zones_complete", *rc.find("cpu_zones_complete"));
        o.emplace_back("zones", run.zones.to_json());
    }
    return Value(std::move(o));
}

}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/hlod",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "far-field proxy acceptance scene over scatter, city or chapter layouts",
    .steps = 600,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = {},
    .parameters = jage::renderer::kHlodParams,
    .run = &jage::renderer::run_hlod_bench,
});

JAGE_TEST_SCENE_PROBE("far-field-proxies", "renderer", &jage::renderer::probe_far_field_proxies);
JAGE_TEST_SCENE_PROBE("far-field-proxies-low-profile", "renderer", &jage::renderer::probe_far_field_proxies_low_profile);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"hlod", "scene", "[--instances N] [--extent M] [--variants N] [--seed N] [--layout scatter|city|chapter] [--camera overview|street|turn|box|open|room|window|forest|above] [--occluders] [--size WxH] [--frames N] [--proxies on|off|none|streamed] [--cull-stage auto|cpu|gpu] [--draw-count on|off] [--occlusion auto|on|off] [--occlusion-shadows auto|on|off] [--shadow-cache on|off] [--occlusion-depth-normals auto|on|off] [--depth-normals on|off] [--occlusion-level N] [--freeze-culling <frame>] [--profiler on|off] [--zones] [--debug-view N] [--out <png>] [--report <file>]", &jage::renderer::hlod_scene_command, {.values = "instances extent variants seed layout camera size frames proxies cull-stage draw-count occlusion occlusion-shadows shadow-cache "
                          "occlusion-depth-normals depth-normals occlusion-level freeze-culling profiler debug-view",
              .paths = "out",
              .flags = "occluders zones"}});
