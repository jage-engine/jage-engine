#include "jage/renderer/ambient_occlusion_scene.hpp"
// source: w3c2026, own, manual 15 "Temporal anti-aliasing scenes"

// The temporal anti-aliasing's acceptance scenes, their ground truth and metrics, `jage aa` and the probe (manual 15, "Temporal anti-aliasing scenes").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/aa_flight.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr float kFov = 60.0f;
constexpr std::uint64_t kVolumeProfile = 2010900;
constexpr float kWallZ = -8.0f, kBarZ = -7.8f;
constexpr int kGraphCardCount = 8;
constexpr float kRunZ = -3.2f;      // the figure the camera runs beside
constexpr float kRunPixels = 8.0f;  // a frame, of the wall behind it
constexpr float kGraphCardStartX = -1.4f, kGraphCardSpacing = 0.4f, kGraphCardStep = 0.1f, kGraphCardWidth = 0.1f;

double focal_pixels(std::uint32_t height) { return 0.5 * static_cast<double>(height) / std::tan(0.5 * static_cast<double>(kFov) * kPi / 180.0); }

ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}

std::uint32_t hash_cell(std::uint32_t x, std::uint32_t y) {
    std::uint32_t h = x * 0x9E3779B1u ^ (y + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h;
}

std::vector<std::uint8_t> checker_texture(std::uint32_t size, std::uint32_t checks) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    const std::uint32_t cell = size / checks;
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const std::uint8_t v = ((x / cell + y / cell) & 1u) != 0 ? 150 : 105;
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = v; p[1] = v; p[2] = v; p[3] = 255;
    }
    return px;
}

// dark cells of 4 texels, each its own grey
std::vector<std::uint8_t> wall_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const std::uint32_t h = hash_cell(x / 4, y / 4);
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = static_cast<std::uint8_t>(40 + (h & 63u)); p[1] = static_cast<std::uint8_t>(40 + ((h >> 6) & 63u)); p[2] = static_cast<std::uint8_t>(48 + ((h >> 12) & 63u)); p[3] = 255;
    }
    return px;
}

std::vector<std::uint8_t> bar_texture(std::uint32_t size, std::uint32_t bars) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    const std::uint32_t cell = size / (bars * 2);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const bool on = ((x / cell) & 1u) != 0;
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = on ? 170 : 110; p[1] = on ? 160 : 115; p[2] = on ? 140 : 130; p[3] = 255;
    }
    return px;
}

std::vector<std::uint8_t> leaf_card_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(size), v = (static_cast<double>(y) + 0.5) / static_cast<double>(size);
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = 70; p[1] = 130; p[2] = 45; p[3] = ao_leaf_opaque(u, v) ? 255 : 0;
    }
    return px;
}

// seven tapering blades a card, each its own green
std::vector<std::uint8_t> grass_card_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(size), up = 1.0 - (static_cast<double>(y) + 0.5) / static_cast<double>(size);
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = 74; p[1] = 112; p[2] = 40; p[3] = 0;
        for (std::uint32_t b = 0; b < 7; ++b) {
            const std::uint32_t h = hash_cell(b, 91);
            const double tall = 0.6 + 0.4 * static_cast<double>(h & 255u) / 255.0, lean = (static_cast<double>((h >> 8) & 255u) / 255.0 - 0.5) * 0.25;
            if (up >= tall) continue;
            const double t = up / tall;
            if (std::fabs(u - ((static_cast<double>(b) + 0.5) / 7.0 + lean * t * t)) > 0.034 * (1.0 - t)) continue;
            p[0] = static_cast<std::uint8_t>(60 + ((h >> 16) & 31u)); p[1] = static_cast<std::uint8_t>(100 + ((h >> 21) & 63u)); p[2] = static_cast<std::uint8_t>(34 + ((h >> 27) & 15u)); p[3] = 255;
        }
    }
    return px;
}

// stones of 128 x 64 texels in a running bond, each its own grey with a grain of single texels
std::vector<std::uint8_t> stone_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const std::uint32_t row = y / 64, along = (x + (row & 1u) * 64u) % size;
        const bool joint = y % 64 < 3 || along % 128 < 3;
        const std::uint32_t v = joint ? 62u : 118u + (hash_cell(along / 128, row) & 47u) + (hash_cell(x, y) & 31u);
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = static_cast<std::uint8_t>(v); p[1] = static_cast<std::uint8_t>(v - v / 24u); p[2] = static_cast<std::uint8_t>(v - v / 10u); p[3] = 255;
    }
    return px;
}

// a texture with its mip chain, as an imported one has; a cut-out one keeps its coverage down the chain, as vegetation does
std::uint32_t mipped(Renderer& renderer, const char* key, std::uint32_t size, std::vector<std::uint8_t> px, bool cut_out = false) {
    assets::Image img;
    img.width = img.height = size;
    img.pixels = std::move(px);
    assets::MipSettings chain;
    chain.preserve_coverage = cut_out;
    const std::vector<assets::Image> mips = assets::build_mips(img, assets::TextureRole::Color, 0, chain);
    return renderer.textures().add_mips(key, mips);
}

// A world point's pixel under the scene's camera at a yaw (pitch 0); false behind the camera.
bool project(const AaScene& s, float yaw_degrees, const schema::Vec3& p, double& px, double& py) {
    const double a = static_cast<double>(yaw_degrees) * kPi / 180.0;
    const double dx = static_cast<double>(p.x - s.eye.x), dy = static_cast<double>(p.y - s.eye.y), dz = static_cast<double>(p.z - s.eye.z);
    // the camera looks along -z turned by yaw about y
    const double vx = std::cos(a) * dx - std::sin(a) * dz, vz = std::sin(a) * dx + std::cos(a) * dz;
    if (vz > -0.05) return false;
    const double f = focal_pixels(s.height);
    px = 0.5 * static_cast<double>(s.width) + f * vx / -vz;
    py = 0.5 * static_cast<double>(s.height) - f * dy / -vz;
    return true;
}

float yaw_at(const AaScene& s, std::uint32_t frame) { return s.yaw + s.yaw_step * (static_cast<float>(frame) - 56.5f); }

// turn: a swing of 70 pixels to each side with up to 1.5 pixels of a hand's unrest in every frame
float turn_yaw(const AaScene& s, std::uint32_t frame) {
    const double unrest = static_cast<double>(hash_cell(frame, 17) & 0xFFFFu) / 65535.0 * 3.0 - 1.5;
    return static_cast<float>((70.0 * core::detmath::sin(0.11 * static_cast<double>(frame)) + unrest) / focal_pixels(s.height) * 180.0 / kPi);
}

// A box's pixels at a frame, `inset` pixels inside its silhouette (outside when negative).
AaRect box_rect(const AaScene& s, std::uint32_t frame, const schema::Vec3& centre, const schema::Vec3& half, double inset = 1) {
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int k = 0; k < 4; ++k) {
        double px = 0, py = 0;
        const schema::Vec3 c{centre.x + ((k & 1) != 0 ? half.x : -half.x), centre.y + ((k & 2) != 0 ? half.y : -half.y), centre.z + half.z};
        if (!project(s, yaw_at(s, frame), c, px, py)) return AaRect{};
        x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
    }
    const double w = static_cast<double>(s.width), h = static_cast<double>(s.height);
    x0 = std::clamp(std::ceil(x0) + inset, 0.0, w); x1 = std::clamp(std::floor(x1) - inset, 0.0, w);
    y0 = std::clamp(std::ceil(y0) + inset, 0.0, h); y1 = std::clamp(std::floor(y1) - inset, 0.0, h);
    if (x1 <= x0 || y1 <= y0) return AaRect{};
    return AaRect{static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0), static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y1)};
}

constexpr schema::Vec3 kPaneCentre{-0.9f, 1.45f, -3.2f}, kPaneHalf{0.6f, 0.45f, 0.01f};
constexpr schema::Vec3 kPanelCentre{1.6f, 3.4f, -6.0f}, kPanelHalf{0.9f, 0.6f, 0.03f};
constexpr double kPanelInset = 1;
constexpr std::uint64_t kFigureMesh = 2010920;
constexpr schema::Vec3 kHip[2] = {{-0.11f, 0.85f, 0}, {0.11f, 0.85f, 0}};
assets::MeshPrimitive figure_mesh();

bool add_split_figure(Renderer& renderer, ecs::World& world, AaScene& scene, std::string& error) {
    const assets::MeshPrimitive figure = figure_mesh();
    const std::uint32_t mesh = renderer.meshes().add_primitive("aa/split-figure", figure);
    assets::MeshBlob blob;
    assets::LodLevel lod;
    lod.mesh = figure;
    blob.lods.push_back(std::move(lod));
    const assets::Mat4 inverse_bind[4] = {};
    renderer.bind_mesh(kFigureMesh, mesh);
    if (mesh == 0 || !renderer.bind_skin(kFigureMesh, blob, inverse_bind)) { error = "the split figure's skin did not bind"; return false; }
    GpuMaterial skin;
    skin.sampler = renderer.textures().sampler();
    skin.base_color[0] = 0.9f; skin.base_color[1] = 0.15f; skin.base_color[2] = 0.1f;
    const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>(), ecs::type_id<SkinnedMesh>()};
    const ecs::Entity e = place(world, {7, 0.7f, 0}, quat_from_euler_degrees(0, -90, 0), {1, 1, 1}, extra);
    MeshRenderer* mr = world.get<MeshRenderer>(e);
    mr->mesh.id = kFigureMesh; mr->material.id = 2010921;
    renderer.bind_material(mr->material.id, renderer.materials().add("aa/split-figure", skin, "Lit", false, false));
    scene.pose_frame = std::make_shared<std::uint32_t>(1u);
    renderer.set_pose_source([frame = scene.pose_frame](const ecs::World&, ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
        if (bones.size() < 4) return false;
        const float swing = 26.0f * static_cast<float>(core::detmath::sin(static_cast<double>(*frame) * 0.1));
        bones[0] = Mat4::identity(); bones[1] = Mat4::identity();
        for (std::size_t leg = 0; leg < 2; ++leg) {
            const schema::Vec3 h = kHip[leg];
            bones[2 + leg] = Mat4::translation(h.x, h.y, h.z) * Mat4::rotation(quat_from_euler_degrees(0, 0, leg == 0 ? swing : -swing)) * Mat4::translation(-h.x, -h.y, -h.z);
        }
        return true;
    });
    return true;
}

// A figure of four boxes, each on its own bone: torso, head, left leg, right leg; its feet at y 0, 8 cm deep.
assets::MeshPrimitive figure_mesh() {
    struct Box { schema::Vec3 centre, size; };
    const Box boxes[4] = {{{0, 1.15f, 0}, {0.40f, 0.60f, 0.08f}}, {{0, 1.60f, 0}, {0.22f, 0.22f, 0.08f}}, {{-0.11f, 0.42f, 0}, {0.14f, 0.84f, 0.08f}}, {{0.11f, 0.42f, 0}, {0.14f, 0.84f, 0.08f}}};
    assets::MeshPrimitive out;
    out.name = "figure";
    for (std::uint16_t b = 0; b < 4; ++b) {
        const assets::MeshPrimitive cube = make_cube(1);
        const std::uint32_t base = static_cast<std::uint32_t>(out.positions.size());
        for (std::size_t v = 0; v < cube.positions.size(); ++v) {
            const assets::Vec3 p = cube.positions[v];
            out.positions.push_back({boxes[b].centre.x + p.x * boxes[b].size.x, boxes[b].centre.y + p.y * boxes[b].size.y, boxes[b].centre.z + p.z * boxes[b].size.z});
            out.normals.push_back(cube.normals[v]);
            out.tangents.push_back(cube.tangents[v]);
            out.uv0.push_back(cube.uv0[v]);
            const std::uint16_t joints[4] = {b, 0, 0, 0};
            const float weights[4] = {1, 0, 0, 0};
            out.joints.insert(out.joints.end(), joints, joints + 4);
            out.weights.insert(out.weights.end(), weights, weights + 4);
        }
        for (const std::uint32_t i : cube.indices) out.indices.push_back(base + i);
    }
    // the bounds hold the legs' swing
    out.bounds_min = {-0.6f, -0.05f, -0.1f};
    out.bounds_max = {0.6f, 1.75f, 0.1f};
    return out;
}

// a game's texture: trilinear, under the settings' rule for anisotropic filtering
std::uint32_t flight_sampler(Renderer& renderer) {
    assets::SamplerSettings s;
    s.filter = assets::TextureFilter::Trilinear;
    return renderer.textures().material_sampler(s);
}

// The flight's street: houses with windows, a balcony rail and wires on the left, trees, grass and masts on the right.
template <class Material, class Shape>
void build_flight(Renderer& renderer, const AaSceneOptions& options, AaScene& out, std::uint32_t ground, std::uint32_t cube, std::uint32_t card, Material&& material, Shape&& shape) {
    const std::uint32_t stone_tex = mipped(renderer, "aa/stone", 1024, stone_texture(1024));
    const auto stone = [&](const char* key, float r_, float g_, float b_, float tiles_u, float tiles_v) {
        GpuMaterial m;
        m.sampler = flight_sampler(renderer);
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = 0.15f; m.base_map = stone_tex;
        m.tiling_offset[0] = tiles_u; m.tiling_offset[1] = tiles_v;
        return renderer.materials().add(key, m, "Lit", false, false);
    };
    const std::uint32_t frame_paint = material("aa/window-frame", 0.86f, 0.84f, 0.78f, 0.2f, 0, 0), glass = material("aa/window-glass", 0.05f, 0.07f, 0.09f, 0.2f, 0, 0);
    const std::uint32_t iron = material("aa/iron", 0.10f, 0.10f, 0.11f, 0.3f, 0, 0), roof = material("aa/roof", 0.32f, 0.12f, 0.08f, 0.2f, 0, 0);
    (void)shape(ground, {0, 0, 0}, {1, 1, 1}, stone("aa/street", 1, 1, 1, 60, 60));
    const float walls[4][3] = {{1.0f, 0.86f, 0.66f}, {0.92f, 0.78f, 0.72f}, {0.80f, 0.86f, 0.90f}, {1.0f, 0.95f, 0.80f}};
    for (int house = 0; house < 4; ++house) {
        const float z = -7.0f - 9.0f * static_cast<float>(house), tall = 6.4f + 0.7f * static_cast<float>(house % 2);
        const std::string key = "aa/house-" + std::to_string(house);
        (void)shape(cube, {-7.0f, 0.5f * tall, z}, {6, tall, 8.4f}, stone(key.c_str(), walls[house][0], walls[house][1], walls[house][2], 4, 4));
        (void)shape(cube, {-7.0f, tall + 0.1f, z}, {6.5f, 0.2f, 8.8f}, roof);
        for (int floor = 0; floor < 3; ++floor) for (int k = 0; k < 4; ++k) {
            const schema::Vec3 at{-3.99f, 1.35f + 2.0f * static_cast<float>(floor), z - 3.0f + 2.0f * static_cast<float>(k)};
            (void)shape(cube, at, {0.04f, 1.3f, 0.95f}, frame_paint);
            for (int pane = 0; pane < 4; ++pane)
                (void)shape(cube, {at.x + 0.015f, at.y + (pane < 2 ? 0.31f : -0.31f), at.z + ((pane & 1) != 0 ? 0.23f : -0.23f)}, {0.04f, 0.56f, 0.41f}, glass);
        }
    }
    // a rail of 2 cm bars before the houses
    for (int k = 0; k < 150; ++k) (void)shape(cube, {-2.6f, 0.5f, -4.0f - 0.2f * static_cast<float>(k)}, {0.02f, 1.0f, 0.02f}, iron);
    (void)shape(cube, {-2.6f, 1.0f, -18.9f}, {0.04f, 0.03f, 30.0f}, iron);
    // wires of 12 to 3.5 mm over the street, the far ones a seventh of a pixel at 1080 lines, and masts of 2.4 cm that stand against the sky
    constexpr float kWire[4] = {0.012f, 0.008f, 0.005f, 0.0035f};
    const auto line = [&](const schema::Vec3& a, const schema::Vec3& b, float thick) {
        const schema::Vec3 d{b.x - a.x, b.y - a.y, b.z - a.z}, middle{0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.5f * (a.z + b.z)};
        const float length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        (void)shape(cube, middle, {length, thick, thick}, iron, quat_from_euler_degrees(0, 0, static_cast<float>(core::detmath::atan2(static_cast<double>(d.y), static_cast<double>(d.x)) * 180.0 / kPi)));
        out.lines.push_back({a, b});
    };
    if (options.wires) for (int k = 0; k < 4; ++k) {
        const float z = -13.0f - 5.0f * static_cast<float>(k);
        line({-4, 6.0f + 0.2f * static_cast<float>(k), z}, {7, 5.1f + 0.5f * static_cast<float>(k), z}, kWire[k]);
        line({2.2f + 0.4f * static_cast<float>(k), 0, z - 1}, {2.3f + 0.5f * static_cast<float>(k), 9.5f, z - 1}, 0.024f);
    }
    if (options.foliage) {
        const std::uint32_t leaf = material("aa/leaf", 1, 1, 1, 0.2f, kAlphaClip | kDoubleSided, mipped(renderer, "aa/flight-leaves", 64, leaf_card_texture(64), true));
        const std::uint32_t grass = material("aa/grass", 1, 1, 1, 0.15f, kAlphaClip | kDoubleSided, mipped(renderer, "aa/flight-grass", 128, grass_card_texture(128), true));
        const std::uint32_t bark = material("aa/bark", 0.16f, 0.11f, 0.07f, 0.1f, 0, 0);
        const auto unit = [](std::uint32_t a, std::uint32_t b) { return static_cast<float>(hash_cell(a, b) & 0xFFFFu) / 65535.0f; };
        for (std::uint32_t k = 0; k < 420; ++k) {
            const float side = 0.45f + 0.3f * unit(k, 1);
            (void)shape(card, {2.6f + 4.0f * unit(k, 2), 0.5f * side, -3.5f - 26.0f * unit(k, 3)}, {side, 1, side}, grass, quat_from_euler_degrees(90, 180.0f * unit(k, 4), 0));
        }
        for (std::uint32_t tree = 0; tree < 5; ++tree) {
            const float x = 5.2f + 0.8f * unit(tree, 11), z = -7.0f - 6.0f * static_cast<float>(tree);
            (void)shape(cube, {x, 1.4f, z}, {0.22f, 2.8f, 0.22f}, bark);
            for (std::uint32_t k = 0; k < 44; ++k) {
                const std::uint32_t n = tree * 100 + k;
                (void)shape(card, {x + 2.6f * (unit(n, 5) - 0.5f), 3.5f + 2.2f * (unit(n, 6) - 0.5f), z + 2.6f * (unit(n, 7) - 0.5f)}, {1.1f, 1, 1.1f}, leaf, quat_from_euler_degrees(90.0f + 50.0f * (unit(n, 8) - 0.5f), 360.0f * unit(n, 9), 0));
            }
        }
    }
}

constexpr std::uint64_t kPairMeshA = 2010910, kPairMeshB = 2010911, kPairMaterialA = 2010912, kPairMaterialB = 2010913;
constexpr float kPairRadiusA = 0.3f, kPairRadiusB = 0.27f;

// 1 where a whole-frame row counts a pixel: everywhere but the mesh pairs and two pixels around them.
std::vector<std::uint8_t> whole_mask(const AaScene& s, std::uint32_t frame) {
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(s.width) * s.height, 1);
    if (s.kind == AaSceneKind::GraphCard) {
        std::fill(mask.begin(), mask.end(), std::uint8_t{0});
        for (int k = 0; k < kGraphCardCount; ++k) {
            const double x = 0.5 * static_cast<double>(s.width) + focal_pixels(s.height) *
                static_cast<double>(kGraphCardStartX + kGraphCardSpacing * static_cast<float>(k) + kGraphCardStep * static_cast<float>(frame)) / static_cast<double>(-kBarZ);
            const long centre = core::saturate_cast<long>(std::round(x));
            for (std::uint32_t y = s.height / 4; y < s.height * 3 / 4; ++y)
                for (long px = std::max(0L, centre - 3); px < std::min(static_cast<long>(s.width), centre + 4); ++px)
                    mask[static_cast<std::size_t>(y) * s.width + static_cast<std::size_t>(px)] = 1;
        }
        return mask;
    }
    for (std::uint32_t k = 0; k < s.pair_count; ++k) {
        const AaRect rc = box_rect(s, frame, s.pairs[k].centre, {kPairRadiusA, kPairRadiusA, 0}, -3);
        for (std::uint32_t y = rc.y0; y < rc.y1; ++y) for (std::uint32_t x = rc.x0; x < rc.x1; ++x) mask[static_cast<std::size_t>(y) * s.width + x] = 0;
    }
    return mask;
}
}  // namespace

bool parse_aa_scene_kind(std::string_view name, AaSceneKind& out) noexcept {
    if (name == "still") { out = AaSceneKind::Still; return true; }
    if (name == "edge") { out = AaSceneKind::Edge; return true; }
    if (name == "pan") { out = AaSceneKind::Pan; return true; }
    if (name == "character") { out = AaSceneKind::Character; return true; }
    if (name == "particles") { out = AaSceneKind::Particles; return true; }
    if (name == "split") { out = AaSceneKind::Split; return true; }
    if (name == "graph-card") { out = AaSceneKind::GraphCard; return true; }
    if (name == "flight") { out = AaSceneKind::Flight; return true; }
    if (name == "run") { out = AaSceneKind::Run; return true; }
    if (name == "turn") { out = AaSceneKind::Turn; return true; }
    return false;
}

std::string_view aa_scene_kind_name(AaSceneKind kind) noexcept {
    switch (kind) {
        case AaSceneKind::Still: return "still";
        case AaSceneKind::Edge: return "edge";
        case AaSceneKind::Pan: return "pan";
        case AaSceneKind::Character: return "character";
        case AaSceneKind::Particles: return "particles";
        case AaSceneKind::Split: return "split";
        case AaSceneKind::GraphCard: return "graph-card";
        case AaSceneKind::Flight: return "flight";
        case AaSceneKind::Run: return "run";
        case AaSceneKind::Turn: return "turn";
    }
    return "still";
}

RenderSettings aa_scene_settings(std::uint32_t width, std::uint32_t height) {
    RenderSettings s = test_scene_settings();
    s.width = width; s.height = height; s.msaa = 1;
    s.shadows = false;
    s.post = true; s.post_effects = true;
    s.display_transform = TonemappingMode::Neutral;
    s.ambient_occlusion = AmbientOcclusionForm::Off;
    s.contact_shadows = ContactShadowsTier::Off;
    s.aa_method = AaMethod::None;
    s.aa_sharpness = 0;
    s.mip_bias = 0;
    return s;
}

bool build_aa_scene(Renderer& renderer, ecs::World& world, AaSceneKind kind, const AaSceneOptions& options, std::uint32_t width, std::uint32_t height, AaScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = AaScene{};
    out.kind = kind; out.options = options; out.width = width; out.height = height;
    out.eye = {0, 1.6f, 0};
    const bool street = kind == AaSceneKind::Flight || kind == AaSceneKind::Turn;
    const std::uint32_t cube = renderer.meshes().add_primitive("aa/cube", make_cube(1));
    const std::uint32_t ground = renderer.meshes().add_primitive("aa/ground", make_plane(120, 1));
    const std::uint32_t sphere = renderer.meshes().add_primitive("aa/sphere", make_sphere(0.4f, 32, 16));
    const std::uint32_t card = renderer.meshes().add_primitive("aa/card", make_plane(1, 1));
    if (cube == 0 || ground == 0 || sphere == 0 || card == 0) { error = "aa scene meshes did not upload"; return false; }
    std::uint64_t next_id = 2010000;
    auto material = [&](const char* key, float r_, float g_, float b_, float smoothness, std::uint32_t flags, std::uint32_t map, const char* shader = "Lit") {
        GpuMaterial m;
        m.sampler = street && map != 0 ? flight_sampler(renderer) : renderer.textures().sampler();
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = smoothness; m.flags = flags; m.base_map = map;
        return renderer.materials().add(key, m, shader, false, (flags & kDoubleSided) != 0);
    };
    auto shape = [&](std::uint32_t mesh, const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat, const schema::Quat& rot = {}) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    const ecs::TypeId light_types[] = {ecs::type_id<Light>()};
    ecs::Entity sun;
    {
        sun = place(world, {0, 20, 0}, quat_from_euler_degrees(-50, 30, 0), {1, 1, 1}, light_types);
        Light* l = world.get<Light>(sun);
        l->kind = LightKind::Directional; set_reference_intensity(*l, 1.5f); l->shadows = false;
    }
    if (kind == AaSceneKind::Character || kind == AaSceneKind::Particles || kind == AaSceneKind::GraphCard || kind == AaSceneKind::Run) {
        const std::uint32_t wall_tex = mipped(renderer, "aa/wall", 256, wall_texture(256));
        (void)shape(cube, {0, 1.6f, kWallZ}, {kind == AaSceneKind::Run ? 60.0f : 40.0f, 24, 0.2f}, material("aa/wall", 1, 1, 1, 0, kUnlit, wall_tex, "Unlit"));
    }
    if (kind == AaSceneKind::GraphCard) {
        namespace sg = shadergraph;
        sg::Graph g = sg::new_graph("aa/graph-card", sg::TargetMaterial::Unlit);
        std::string position, time, offset, add;
        const auto node = [&](const char* kind_, std::string& id) {
            return sg::add_node(g, kind_, 0, 0, core::json::Value(core::json::Object{}), id, error);
        };
        if (!sg::add_node(g, "Position", 0, 0, core::json::Value(core::json::Object{{"space", core::json::Value("object")}}), position, error) ||
            !node("Time", time) || !node("Vector3", offset) || !node("Add", add) ||
            !sg::connect(g, time, 0, offset, 1, error) || !sg::connect(g, position, 0, add, 0, error) ||
            !sg::connect(g, offset, 0, add, 1, error) || !sg::connect(g, add, 2, g.vertex_blocks.front(), 0, error)) return false;
        core::json::Value graph_material_value = sg::default_material(g, "aa/graph-card", "aa/graph-card");
        graph_material_value.set("temporal_response", core::json::Value("surface_reactive"));
        graph_material_value.set("reactive_scale", sg::float_value(0.25f));
        std::vector<std::string> issues;
        const std::uint32_t graph_material = add_graph_material(renderer.materials(), renderer.textures(), "aa/graph-card", g, "aa/graph-card", graph_material_value, {}, {}, issues);
        if (!issues.empty()) { error = issues.front(); return false; }
        for (int k = 0; k < kGraphCardCount; ++k) (void)shape(cube, {kGraphCardStartX + kGraphCardSpacing * static_cast<float>(k), 1.6f, kBarZ}, {kGraphCardWidth, 3.0f, 0.02f}, graph_material);
    }
    if (kind == AaSceneKind::Run && options.leaves) {
        const std::uint32_t leaf = material("aa/leaf", 1, 1, 1, 0.2f, kAlphaClip | kDoubleSided, mipped(renderer, "aa/flight-leaves", 64, leaf_card_texture(64), true));
        const auto unit = [](std::uint32_t a, std::uint32_t b) { return static_cast<float>(hash_cell(a, b) & 0xFFFFu) / 65535.0f; };
        for (std::uint32_t k = 0; k < 400; ++k)
            (void)shape(card, {46.0f * (unit(k, 21) - 0.5f), 0.2f + 2.6f * unit(k, 22), -4.6f - 2.4f * unit(k, 23)}, {1.1f, 1, 1.1f}, leaf, quat_from_euler_degrees(90.0f + 50.0f * (unit(k, 24) - 0.5f), 360.0f * unit(k, 25), 0));
    }
    if (street) build_flight(renderer, options, out, ground, cube, card, material, shape);
    if (kind == AaSceneKind::Flight) aa_flight_camera(1, out.eye, out.yaw);
    if (kind == AaSceneKind::Turn) out.eye = {0.4f, 2.2f, -2.0f};
    if (kind == AaSceneKind::Character || kind == AaSceneKind::Flight || kind == AaSceneKind::Run) {
        // character: a flat colour inside the range of the wall's cells, so the clip alone cannot tell the figure's history from the wall
        const std::uint32_t skin = kind == AaSceneKind::Flight ? material("aa/walker", 0.55f, 0.10f, 0.07f, 0.2f, 0, 0) : kind == AaSceneKind::Run ? material("aa/runner", 0.62f, 0.52f, 0.38f, 0, kUnlit, 0, "Unlit") : material("aa/figure", 0.102f, 0.061f, 0.045f, 0, kUnlit, 0, "Unlit");
        const assets::MeshPrimitive figure = figure_mesh();
        const std::uint32_t mesh = renderer.meshes().add_primitive("aa/figure", figure);
        assets::MeshBlob blob;
        assets::LodLevel lod;
        lod.mesh = figure;
        blob.lods.push_back(std::move(lod));
        const assets::Mat4 inverse_bind[4] = {};
        renderer.bind_mesh(kFigureMesh, mesh);
        if (mesh == 0 || !renderer.bind_skin(kFigureMesh, blob, inverse_bind)) { error = "aa scene: the figure's skin did not bind"; return false; }
        out.mover_step = static_cast<float>(3.0 * static_cast<double>(-kBarZ) / focal_pixels(height));
        // the figure's front at kBarZ, 10 cm before the wall, a quarter pixel off as the bar is
        out.mover_start = {static_cast<float>(0.25 * static_cast<double>(-kBarZ) / focal_pixels(height)), 0.7f, kBarZ - 0.04f};
        if (kind == AaSceneKind::Flight) {
            // across the street at 1.5 m a second, six metres before the camera at frame 56
            out.mover_step = 0.025f;
            out.mover_start = {-0.4f, 0, -10.6f};
        }
        if (kind == AaSceneKind::Run) {
            // the camera keeps beside it: the figure stands in the frame and moves by its limbs alone, the wall passes
            out.mover_step = static_cast<float>(static_cast<double>(kRunPixels) * static_cast<double>(0.1f - kWallZ) / focal_pixels(height));
            out.mover_start = {0.02f, 0.72f, kRunZ};
        }
        out.pose_frame = std::make_shared<std::uint32_t>(1u);
        if (options.mover) {
            const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>(), ecs::type_id<SkinnedMesh>()};
            out.mover = place(world, out.mover_start, {}, {1, 1, 1}, extra);
            MeshRenderer* mr = world.get<MeshRenderer>(out.mover);
            mr->mesh.id = kFigureMesh; mr->material.id = next_id++;
            renderer.bind_material(mr->material.id, skin);
            // the walk's pose, a cycle of 63 frames: the legs swing about their hips, the head nods
            renderer.set_pose_source([frame = out.pose_frame](const ecs::World&, ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
                if (bones.size() < 4) return false;
                const float t = static_cast<float>(*frame);
                const float swing = 26.0f * static_cast<float>(core::detmath::sin(static_cast<double>(t) * 0.1));
                bones[0] = Mat4::identity();
                bones[1] = Mat4::translation(0, 0.012f * static_cast<float>(core::detmath::sin(static_cast<double>(t) * 0.2)), 0);
                for (std::size_t leg = 0; leg < 2; ++leg) {
                    const schema::Vec3 h = kHip[leg];
                    bones[2 + leg] = Mat4::translation(h.x, h.y, h.z) * Mat4::rotation(quat_from_euler_degrees(0, 0, leg == 0 ? swing : -swing)) * Mat4::translation(-h.x, -h.y, -h.z);
                }
                return true;
            });
        }
    } else if (kind == AaSceneKind::Particles) {
        // four sprites of 24 pixels' side, one per blend mode, each writing a reactive value of 0.5
        const float side = static_cast<float>(24.0 * static_cast<double>(-kBarZ) / focal_pixels(height));
        out.mover_step = static_cast<float>(2.0 * static_cast<double>(-kBarZ) / focal_pixels(height));
        out.mover_start = {0, 1.6f, kBarZ};
        const float rgba[4][4] = {{0.9f, 0.5f, 0.2f, 0.5f}, {0.45f, 0.25f, 0.1f, 0.5f}, {0.5f, 0.35f, 0.2f, 1.0f}, {0.5f, 0.7f, 0.9f, 1.0f}};
        const char* const names[4] = {"aa/sprite-alpha", "aa/sprite-premultiplied", "aa/sprite-additive", "aa/sprite-multiply"};
        for (int k = 0; k < 4; ++k) {
            out.sprite_x[k] = (static_cast<float>(k) - 1.5f) * 60.0f * static_cast<float>(static_cast<double>(-kBarZ) / focal_pixels(height));
            if (!options.mover) continue;
            GpuMaterial sprite;
            sprite.sampler = renderer.textures().sampler();
            sprite.flags |= kUnlit | kTransparent;
            for (int c = 0; c < 4; ++c) sprite.base_color[c] = rgba[k][c];
            sprite.render_state = make_render_state(urp_render_state(SurfaceType::Transparent, static_cast<BlendMode>(k), false, RenderFace::Front));
            out.sprites[k] = shape(cube, {out.sprite_x[k], 1.6f, kBarZ}, {side, side, 0.01f}, renderer.materials().add(names[k], sprite, "Unlit", true, false));
        }
    } else if (kind == AaSceneKind::Edge) {
        const std::uint32_t wall_tex = mipped(renderer, "aa/wall", 256, wall_texture(256));
        const std::uint32_t wall = material("aa/wall", 1, 1, 1, 0, kUnlit, wall_tex, "Unlit");
        const std::uint32_t bar = material("aa/bar", 3.0f, 2.6f, 1.8f, 0, kUnlit, 0, "Unlit");
        (void)shape(cube, {0, 1.6f, kWallZ}, {40, 24, 0.2f}, wall);
        out.mover_half_width = 0.125f;
        out.mover_step = static_cast<float>(4.0 * static_cast<double>(-kBarZ) / focal_pixels(height));
        // a quarter pixel off: the bar's edges pass neither pixel centres nor pixel borders, so no rounding decides a pixel
        out.mover_start = {static_cast<float>(0.25 * static_cast<double>(-kBarZ) / focal_pixels(height)), 1.6f, kBarZ};
        // the bar's front face at kBarZ, where its pixels are counted
        out.mover_start.z = kBarZ - 0.025f;
        if (options.mover) out.mover = shape(cube, out.mover_start, {2 * out.mover_half_width, 6, 0.05f}, bar);
    } else {
        const std::uint32_t checker_tex = mipped(renderer, "aa/checker", 1024, checker_texture(1024, 32));
        const std::uint32_t leaf_tex = mipped(renderer, "aa/leaves", 64, leaf_card_texture(64));
        const std::uint32_t bars_tex = mipped(renderer, "aa/bars", 16, bar_texture(16, 4));
        const std::uint32_t floor = material("aa/floor", 1, 1, 1, 0.1f, 0, checker_tex);
        const std::uint32_t iron = material("aa/iron", 0.22f, 0.22f, 0.24f, 0.3f, 0, 0);
        const std::uint32_t pale = material("aa/pale", 0.85f, 0.82f, 0.75f, 0.2f, 0, 0);
        const std::uint32_t gloss = material("aa/gloss", 0.7f, 0.08f, 0.06f, 0.92f, 0, 0);
        const std::uint32_t leaf = material("aa/leaf", 1, 1, 1, 0.2f, kAlphaClip | kDoubleSided, leaf_tex);
        (void)shape(ground, {0, 0, 0}, {1, 1, 1}, floor);
        // a fence of 2 cm bars from 3 to 30 m on the left with its rail
        for (int k = 0; k < 136; ++k) (void)shape(cube, {-2.2f, 0.6f, -3.0f - 0.2f * static_cast<float>(k)}, {0.02f, 1.2f, 0.02f}, iron);
        (void)shape(cube, {-2.2f, 1.2f, -16.5f}, {0.03f, 0.03f, 27.0f}, iron);
        // a wire against the sky and one before the floor
        (void)shape(cube, {0.5f, 3.0f, -9.0f}, {16.0f, 0.012f, 0.012f}, iron, quat_from_euler_degrees(0, 0, 7));
        (void)shape(cube, {0.8f, 0.9f, -6.0f}, {9.0f, 0.01f, 0.01f}, pale, quat_from_euler_degrees(0, 12, -4));
        for (int k = 0; k < 6; ++k) (void)shape(card, {2.2f + 0.35f * static_cast<float>(k % 3), 0.9f + 0.5f * static_cast<float>(k / 3), -4.5f - 0.6f * static_cast<float>(k)}, {0.9f, 1, 0.9f}, leaf, quat_from_euler_degrees(90, 20.0f * static_cast<float>(k), 0));
        (void)shape(sphere, {1.0f, 0.4f, -3.6f}, {1, 1, 1}, gloss);
        {
            // two mesh pairs: a round level dissolving at 0.5 and at 0.25 over a coarse level of nearly its colour inside it
            GpuMaterial a, b;
            a.sampler = b.sampler = renderer.textures().sampler();
            a.base_color[0] = 0.80f; a.base_color[1] = 0.74f; a.base_color[2] = 0.62f; a.smoothness = 0.2f;
            b.base_color[0] = 0.70f; b.base_color[1] = 0.66f; b.base_color[2] = 0.58f; b.smoothness = 0.2f;
            a.flags |= kUserValueFade;
            renderer.bind_mesh(kPairMeshA, renderer.meshes().add_primitive("aa/pair-a", make_sphere(kPairRadiusA, 32, 16)));
            renderer.bind_mesh(kPairMeshB, renderer.meshes().add_primitive("aa/pair-b", make_sphere(kPairRadiusB, 8, 4)));
            renderer.bind_material(kPairMaterialA, renderer.materials().add("aa/pair-a", a, "Lit", false, false));
            renderer.bind_material(kPairMaterialB, renderer.materials().add("aa/pair-b", b, "Lit", false, false));
            out.pairs[0] = {{-0.2f, 0.4f, -6.0f}, 0.5f, {}};
            out.pairs[1] = {{0.45f, 0.4f, -6.0f}, 0.25f, {}};
            out.pair_count = 2;
        }
        {
            const ecs::Entity e = place(world, {1.0f, 1.5f, -3.2f}, {}, {1, 1, 1}, light_types);
            Light* l = world.get<Light>(e);
            l->kind = LightKind::Point; set_reference_intensity(*l, 2.0f); l->range = 4; l->shadows = false;
        }
        // a still pane with a bar texture that owns its motion and reads a quarter of the current frame
        GpuMaterial pane;
        pane.sampler = renderer.textures().sampler();
        pane.flags |= kUnlit | kTransparent;
        pane.base_color[3] = 0.6f;
        pane.base_map = bars_tex;
        pane.render_state = make_render_state(urp_render_state(SurfaceType::Transparent, BlendMode::Alpha, false, RenderFace::Front));
        set_temporal_response(pane, TemporalResponse::SurfaceReactive, 0.25f);
        (void)shape(cube, kPaneCentre, {2 * kPaneHalf.x, 2 * kPaneHalf.y, 2 * kPaneHalf.z}, renderer.materials().add("aa/pane", pane, "Unlit", true, false));
        if (kind == AaSceneKind::Pan) {
            out.yaw_step = static_cast<float>(std::atan(4.0 / focal_pixels(height)) * 180.0 / kPi);
            if (options.late_opaque) {
                GpuMaterial late;
                late.sampler = renderer.textures().sampler();
                late.flags |= kUnlit;
                late.base_map = bars_tex;
                late.queue = 2990;
                (void)shape(cube, kPanelCentre, {2 * kPanelHalf.x, 2 * kPanelHalf.y, 2 * kPanelHalf.z}, renderer.materials().add("aa/late-panel", late, "Unlit", false, false));
            }
        }
    }
    if (options.dof || options.motion_blur) {
        const ecs::TypeId extra[] = {ecs::type_id<Volume>()};
        const ecs::Entity e = place(world, {}, {}, {1, 1, 1}, extra);
        world.get<Volume>(e)->profile.id = kVolumeProfile;
        VolumeProfile prof;
        if (options.dof) {
            prof.settings.depth_of_field.mode = {DepthOfFieldMode::Gaussian, true};
            prof.settings.depth_of_field.gaussian_start = {4, true};
            prof.settings.depth_of_field.gaussian_end = {7, true};
        }
        if (options.motion_blur) {
            prof.settings.motion_blur.mode = {MotionBlurMode::CameraAndObjects, true};
            prof.settings.motion_blur.intensity = {1, true};
        }
        renderer.volumes().bind_profile(kVolumeProfile, prof);
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = place(world, out.eye, kind == AaSceneKind::Still && options.apart ? quat_from_euler_degrees(0, 90, 0) : schema::Quat{}, {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = kFov; cam->near_plane = 0.1f; cam->far_plane = 400; cam->msaa = 4; cam->main = true;
        cam->post_processing = true;
        cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0.35f, 0.5f, 0.75f, 1};
        if (kind == AaSceneKind::Still || kind == AaSceneKind::Pan || kind == AaSceneKind::Split || street) {
            // a sky behind the horizon: it writes the camera's motion where no surface stands
            const ecs::TypeId env_types[] = {ecs::type_id<Environment>()};
            Environment* env = world.get<Environment>(place(world, {}, {}, {1, 1, 1}, env_types));
            const std::uint64_t sky_id = next_id++;
            renderer.bind_skybox(sky_id, default_sky());
            env->skybox.id = sky_id;
            env->sun.id = sun.id();
            cam->clear_flags = CameraClearFlags::Skybox;
        }
        if (kind == AaSceneKind::Split) {
            cam->viewport = {0.5f, 0, 0.5f, 1};
            cam->priority = 1;
            const Camera lower = *cam;
            out.lower_camera = place(world, out.eye, options.apart ? quat_from_euler_degrees(0, 90, 0) : schema::Quat{}, {1, 1, 1}, extra);
            Camera* lower_camera = world.get<Camera>(out.lower_camera);
            *lower_camera = lower;
            lower_camera->viewport = {0, 0, 0.5f, 1};
            lower_camera->priority = 0;
            lower_camera->main = false;
        }
        if (options.apart && (kind == AaSceneKind::Still || kind == AaSceneKind::Split) && !add_split_figure(renderer, world, out, error)) return false;
    }
    out.pane = box_rect(out, 64, kPaneCentre, kPaneHalf);
    out.panel = box_rect(out, 64, kPanelCentre, kPanelHalf, kPanelInset);
    // a square well inside the coarse level's silhouette
    for (std::uint32_t k = 0; k < out.pair_count; ++k) out.pairs[k].inner = box_rect(out, 64, out.pairs[k].centre, {0.55f * kPairRadiusB, 0.55f * kPairRadiusB, 0}, 0);
    step_aa_scene(world, out, 1);
    return true;
}

void aa_flight_camera(std::uint32_t frame, schema::Vec3& eye, float& yaw) noexcept {
    // 5 metres and 6 degrees a second at 60 frames, then a stand
    const float t = static_cast<float>(std::min(frame, kAaFlightRest));
    eye = {0.4f, 2.2f, -t / 12.0f};
    yaw = 4.0f - 0.1f * t;
}

void step_aa_scene(ecs::World& world, const AaScene& scene, std::uint32_t frame) {
    if (scene.kind == AaSceneKind::Flight) {
        schema::Vec3 eye;
        float yaw = 0;
        aa_flight_camera(frame, eye, yaw);
        if (scene::Transform* tr = world.get<scene::Transform>(scene.camera)) { tr->position = eye; tr->rotation = quat_from_euler_degrees(0, yaw, 0); }
        if (scene.options.mover)
            if (scene::Transform* tr = world.get<scene::Transform>(scene.mover)) tr->position = {scene.mover_start.x + scene.mover_step * (static_cast<float>(frame) - 56.0f), scene.mover_start.y, scene.mover_start.z};
    }
    if (scene.kind == AaSceneKind::Pan) {
        if (scene::Transform* tr = world.get<scene::Transform>(scene.camera)) tr->rotation = quat_from_euler_degrees(0, yaw_at(scene, frame), 0);
    }
    if (scene.kind == AaSceneKind::Turn) {
        if (scene::Transform* tr = world.get<scene::Transform>(scene.camera)) tr->rotation = quat_from_euler_degrees(0, turn_yaw(scene, frame), 0);
    }
    if (scene.kind == AaSceneKind::Run) {
        if (scene::Transform* tr = world.get<scene::Transform>(scene.camera)) tr->position = {scene.eye.x + scene.mover_step * (static_cast<float>(frame) - 32.5f), scene.eye.y, scene.eye.z};
    }
    if ((scene.kind == AaSceneKind::Edge || scene.kind == AaSceneKind::Character || scene.kind == AaSceneKind::Run) && scene.options.mover) {
        if (scene::Transform* tr = world.get<scene::Transform>(scene.mover)) tr->position = {scene.mover_start.x + scene.mover_step * (static_cast<float>(frame) - 32.5f), scene.mover_start.y, scene.mover_start.z};
    }
    if (scene.pose_frame) *scene.pose_frame = scene.kind == AaSceneKind::Run ? 2 * frame : frame;  // a run's steps are twice as fast
    if (scene.kind == AaSceneKind::Particles && scene.options.mover) {
        for (int k = 0; k < 4; ++k)
            if (scene::Transform* tr = world.get<scene::Transform>(scene.sprites[k])) tr->position = {scene.sprite_x[k] + scene.mover_step * (static_cast<float>(frame) - 56.5f), scene.mover_start.y, scene.mover_start.z};
    }
    world.advance_tick();
}

void draw_aa_scene(Renderer& renderer, const AaScene& scene) {
    for (std::uint32_t k = 0; k < scene.pair_count; ++k) {
        const AaScene::Pair& pair = scene.pairs[k];
        const Mat4 at = Mat4::translation(pair.centre.x, pair.centre.y, pair.centre.z);
        DrawParams a, b;
        a.mesh = kPairMeshA; a.material = kPairMaterialA;
        b.mesh = kPairMeshB; b.material = kPairMaterialB;
        a.shadow_casting_mode = b.shadow_casting_mode = ShadowCastingMode::Off;
        const std::uint32_t shown = core::saturate_cast<std::uint32_t>(static_cast<double>(pair.fade) * 255.0 + 0.5);
        if (scene.options.pair != 2) renderer.draw_mesh(a, at, scene.options.pair == 0 ? 0x80000000u | shown : 0u);
        if (scene.options.pair != 1) renderer.draw_mesh(b, at);
    }
}

void aa_scene_bar_pixels(const AaScene& scene, std::uint32_t frame, double& centre, double& half_width) noexcept {
    const double f = focal_pixels(scene.height), depth = static_cast<double>(-kBarZ);
    centre = 0.5 * static_cast<double>(scene.width) + f * (static_cast<double>(scene.mover_start.x) + static_cast<double>(scene.mover_step) * (static_cast<double>(frame) - 32.5)) / depth;
    half_width = f * static_cast<double>(scene.mover_half_width) / depth;
}

std::uint32_t aa_scene_least_width(AaSceneKind kind, std::uint32_t height) noexcept {
    // Keep the mover and the pixels its metric reads inside the frame.
    const double per_metre = focal_pixels(height) / static_cast<double>(-kBarZ);
    double reach = 0;
    switch (kind) {
        case AaSceneKind::Still: case AaSceneKind::Pan: case AaSceneKind::Split: case AaSceneKind::Flight: case AaSceneKind::Turn: return 16;
        case AaSceneKind::Run: reach = 0.7 * focal_pixels(height) / static_cast<double>(-kRunZ); break;
        case AaSceneKind::GraphCard: {
            const float edge = kGraphCardStartX + kGraphCardSpacing * static_cast<float>(kGraphCardCount - 1) + kGraphCardStep * 64.0f + kGraphCardWidth / 2.0f;
            return 2u * core::saturate_cast<std::uint32_t>(std::ceil(static_cast<double>(edge) * per_metre + 2.0));
        }
        case AaSceneKind::Edge: reach = 0.25 + 4.0 * 31.5 + 0.125 * per_metre; break;
        case AaSceneKind::Character: reach = 0.25 + 3.0 * 31.5 + 0.6 * per_metre; break;
        case AaSceneKind::Particles: reach = 1.5 * 60.0 + 2.0 * 7.5 + 12.0; break;
    }
    return 2u * core::saturate_cast<std::uint32_t>(std::ceil(reach + 16.0));
}

double aa_level(double linear) noexcept {
    const double v = std::clamp(linear, 0.0, 1.0);
    return 255.0 * (v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055);
}

double aa_error(std::span<const float> frame, std::span<const double> truth, std::uint32_t width, const AaRect& region, std::span<const std::uint8_t> mask) {
    double sum = 0;
    std::size_t n = 0;
    for (std::uint32_t y = region.y0; y < region.y1; ++y) for (std::uint32_t x = region.x0; x < region.x1; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * width + x;
        if (!mask.empty() && mask[i] == 0) continue;
        for (std::size_t c = 0; c < 3; ++c) sum += std::fabs(aa_level(static_cast<double>(frame[i * 4 + c])) - truth[i * 3 + c]);
        ++n;
    }
    return n == 0 ? 0.0 : sum / (3.0 * static_cast<double>(n));
}

double aa_acutance(std::span<const float> frame, std::span<const double> truth, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> mask) {
    const auto of_frame = [&](std::size_t k) { return 0.2126729 * aa_level(static_cast<double>(frame[k * 4])) + 0.7151522 * aa_level(static_cast<double>(frame[k * 4 + 1])) + 0.0721750 * aa_level(static_cast<double>(frame[k * 4 + 2])); };
    const auto of_truth = [&](std::size_t k) { return 0.2126729 * truth[k * 3] + 0.7151522 * truth[k * 3 + 1] + 0.0721750 * truth[k * 3 + 2]; };
    double sum_frame = 0, sum_truth = 0;
    for (std::uint32_t y = 1; y + 1 < height; ++y) for (std::uint32_t x = 1; x + 1 < width; ++x) {
        const std::size_t k = static_cast<std::size_t>(y) * width + x;
        if (!mask.empty() && mask[k] == 0) continue;
        const double fx = 0.5 * (of_frame(k + 1) - of_frame(k - 1)), fy = 0.5 * (of_frame(k + width) - of_frame(k - width));
        const double tx = 0.5 * (of_truth(k + 1) - of_truth(k - 1)), ty = 0.5 * (of_truth(k + width) - of_truth(k - width));
        sum_frame += fx * fx + fy * fy;
        sum_truth += tx * tx + ty * ty;
    }
    return sum_truth > 0 ? sum_frame / sum_truth : 0.0;
}

void aa_ripple(std::span<const std::vector<float>> frames, double& mean, double& percentile, std::span<const std::uint8_t> mask) {
    mean = percentile = 0;
    if (frames.size() < 2) return;
    const std::size_t all = frames[0].size() / 4;
    std::vector<std::size_t> counted;
    for (std::size_t i = 0; i < all; ++i) if (mask.empty() || mask[i] != 0) counted.push_back(i);
    const std::size_t pixels = counted.size();
    if (pixels == 0) return;
    std::vector<double> largest(pixels, 0.0);
    for (std::size_t f = 1; f < frames.size(); ++f) for (std::size_t k = 0; k < pixels; ++k) {
        const std::size_t i = counted[k];
        double d = 0;
        for (std::size_t c = 0; c < 3; ++c) d += std::fabs(aa_level(static_cast<double>(frames[f][i * 4 + c])) - aa_level(static_cast<double>(frames[f - 1][i * 4 + c])));
        largest[k] = std::max(largest[k], d / 3.0);
    }
    double sum = 0;
    for (const double v : largest) sum += v;
    mean = sum / static_cast<double>(pixels);
    std::sort(largest.begin(), largest.end());
    percentile = largest[std::min(pixels - 1, (pixels * 999 + 999) / 1000 - 1)];
}

namespace {
// One run of a scene from a fresh renderer and world.
struct Sequence {
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ecs::World> world;
    AaScene scene;
    RenderSettings settings;
    bool start(r::Device& device, const AaRun& run, bool mover, std::string& error) {
        renderer = std::make_unique<Renderer>(device);
        if (!renderer->init(error)) return false;
        world = std::make_unique<ecs::World>();
        AaSceneOptions o = run.options;
        o.mover = mover;
        settings = aa_scene_settings(run.width, run.height);
        settings.aa_temporal_quality = run.quality;
        settings.render_scale = run.scale;
        if (run.scale != 1.0f) settings.render_scale_filter = RenderScaleFilter::Bilinear;
        return build_aa_scene(*renderer, *world, run.kind, o, run.width, run.height, scene, error);
    }
    bool frame(std::uint32_t f, std::vector<float>& out, std::string& error) {
        if (scene.kind == AaSceneKind::GraphCard) settings.time_seconds = static_cast<double>(f);
        step_aa_scene(*world, scene, f);
        draw_aa_scene(*renderer, scene);
        return renderer->render_to_float(*world, settings, out, error);
    }
    // the mean of the last frame drawn again under the 16 offsets of a 4 x 4 grid, in levels
    bool truth(std::vector<double>& out, std::string& error) {
        const std::size_t pixels = static_cast<std::size_t>(settings.width) * settings.height;
        std::vector<double> sum(pixels * 3, 0.0);
        std::vector<float> px;
        RenderSettings s = settings;
        s.reference_offset = true;
        for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i) {
            s.reference_offset_pixels[0] = (static_cast<float>(i) + 0.5f) / 4.0f - 0.5f;
            s.reference_offset_pixels[1] = (static_cast<float>(j) + 0.5f) / 4.0f - 0.5f;
            draw_aa_scene(*renderer, scene);
            if (!renderer->render_to_float(*world, s, px, error)) return false;
            for (std::size_t k = 0; k < pixels; ++k) for (std::size_t c = 0; c < 3; ++c) sum[k * 3 + c] += std::clamp(static_cast<double>(px[k * 4 + c]), 0.0, 1.0);
        }
        out.resize(pixels * 3);
        for (std::size_t k = 0; k < sum.size(); ++k) out[k] = aa_level(sum[k] / 16.0);
        return true;
    }
};

// The mean luminance in levels of the columns x0 to x1 over the middle half of the rows: the frame's, less the ground truth's where one is given.
double rect_mean_luminance(const std::vector<float>& frame, std::span<const double> truth, std::uint32_t width, std::uint32_t height, double x0, double x1) {
    const long a = core::saturate_cast<long>(std::clamp(std::floor(x0), 0.0, static_cast<double>(width))), b = core::saturate_cast<long>(std::clamp(std::floor(x1), 0.0, static_cast<double>(width)));
    double sum = 0;
    std::size_t n = 0;
    for (std::uint32_t y = height / 4; y < height * 3 / 4; ++y) for (long x = a; x < b; ++x) {
        const std::size_t k = static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x), i = k * 4;
        sum += 0.2126729 * aa_level(static_cast<double>(frame[i])) + 0.7151522 * aa_level(static_cast<double>(frame[i + 1])) + 0.0721750 * aa_level(static_cast<double>(frame[i + 2]));
        if (!truth.empty()) sum -= 0.2126729 * truth[k * 3] + 0.7151522 * truth[k * 3 + 1] + 0.0721750 * truth[k * 3 + 2];
        ++n;
    }
    return n == 0 ? 0.0 : sum / static_cast<double>(n);
}
}  // namespace

namespace {
// The sprites' contribution ratio: the method's frame 64 with them less the one without, over the same of a frame without the method on that raster.
bool measure_particles(r::Device& device, const AaRun& run, AaMeasure& out, std::string& error) {
    const std::uint32_t w = run.width, h = run.height;
    std::vector<float> frames[4];  // the method with and without the sprites, then no method with and without
    AaScene scene;
    for (int k = 0; k < 4; ++k) {
        Sequence q;
        if (!q.start(device, run, (k & 1) == 0, error)) return false;
        if (k < 2) q.settings.aa_method = AaMethod::Temporal;
        for (std::uint32_t f = 1; f <= 64; ++f) if (!q.frame(f, frames[k], error)) return false;
        if (k == 0) {
            scene = q.scene;
            out.history_resets = q.renderer->stats().history_resets;
            out.aa_bytes = q.renderer->stats().aa_bytes;
            // the reactive value each sprite wrote, in its middle
            std::vector<float> view;
            q.settings.debug_view = kReactiveDebugView;
            if (!q.frame(64, view, error)) return false;
            for (int sprite = 0; sprite < 4; ++sprite) {
                double px = 0, py = 0;
                if (!project(scene, 0, {scene.sprite_x[sprite] + scene.mover_step * 7.5f, scene.mover_start.y, scene.mover_start.z}, px, py)) continue;
                out.reactive[sprite] = static_cast<double>(view[(static_cast<std::size_t>(py) * w + static_cast<std::size_t>(px)) * 4]);
            }
        }
        if (k >= 2) {
            // frame 64 again on the raster the method's frame 64 has
            const std::array<std::uint32_t, 2> size = render_scale_size(q.settings, w, h);
            const Jitter j = temporal_jitter(63, FrameSizes{size[0], size[1], size[0], size[1]});
            RenderSettings s = q.settings;
            s.reference_offset = true;
            s.reference_offset_pixels[0] = j.pixels[0]; s.reference_offset_pixels[1] = j.pixels[1];
            draw_aa_scene(*q.renderer, q.scene);
            if (!q.renderer->render_to_float(*q.world, s, frames[k], error)) return false;
        }
    }
    for (int sprite = 0; sprite < 4; ++sprite) {
        double px = 0, py = 0;
        if (!project(scene, 0, {scene.sprite_x[sprite] + scene.mover_step * 7.5f, scene.mover_start.y, scene.mover_start.z}, px, py)) continue;
        // the sprite's columns with the 30 pixels it crossed before
        const std::uint32_t x0 = core::saturate_cast<std::uint32_t>(std::max(0.0, px - 28.0)), x1 = std::min(w, core::saturate_cast<std::uint32_t>(px + 28.0));
        double with = 0, without = 0;
        for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
            double plain = 0, method = 0;
            for (std::size_t c = 0; c < 3; ++c) {
                plain += std::fabs(aa_level(static_cast<double>(frames[2][i + c])) - aa_level(static_cast<double>(frames[3][i + c])));
                method += std::fabs(aa_level(static_cast<double>(frames[0][i + c])) - aa_level(static_cast<double>(frames[1][i + c])));
            }
            if (plain / 3.0 <= 2.0) continue;
            with += method; without += plain;
        }
        out.contribution[sprite] = without > 0 ? with / without : 0.0;
    }
    out.frame_64 = frames[0];
    return true;
}

// Hard edges where the history is dropped or young: a figure the camera runs beside, an uneven turn over grass and leaves, and both after a cut.
bool measure_edges(r::Device& device, const AaRun& run, AaMeasure& out, std::string& error) {
    constexpr std::uint32_t kFrom = 49, kTo = 64, kCut = 57, kAfter = 4;
    const std::uint32_t w = run.width, h = run.height;
    const std::size_t pixels = static_cast<std::size_t>(w) * h;
    const AaRect whole{0, 0, w, h};
    const bool figure = run.kind == AaSceneKind::Run;
    std::vector<std::vector<double>> truths(kTo + 1);
    std::vector<std::vector<std::uint8_t>> masks(kTo + 1);
    std::vector<float> px, bare;
    double none_at[kTo + 1] = {}, msaa_at[kTo + 1] = {};
    {
        Sequence none, four, empty;
        if (!none.start(device, run, true, error) || !four.start(device, run, true, error) || (figure && !empty.start(device, run, false, error))) return false;
        four.settings.msaa = empty.settings.msaa = 4;
        double e = 0, e_none = 0, e_msaa4 = 0;
        for (std::uint32_t f = kFrom; f <= kTo; ++f) {
            if (!none.frame(f, px, error) || !none.truth(truths[f], error)) return false;
            std::vector<std::uint8_t>& mask = masks[f];
            mask.assign(pixels, 0);
            std::vector<float> smooth;
            if (!four.frame(f, smooth, error) || (figure && !empty.frame(f, bare, error))) return false;
            if (f == kTo && !run.out.empty()) {
                std::vector<std::uint8_t> rgba(pixels * 4, 255);
                for (std::size_t i = 0; i < pixels; ++i) for (std::size_t c = 0; c < 3; ++c) rgba[i * 4 + c] = core::saturate_cast<std::uint8_t>(truths[f][i * 3 + c] + 0.5);
                if (!write_aa_frame(run.out, "truth-64", w, h, rgba, error) || !write_aa_frame(run.out, "none-64", w, h, aa_reference_bytes(px), error)) return false;
            }
            std::vector<std::uint8_t> stands;
            if (figure) {
                stands.resize(pixels);
                for (std::size_t i = 0; i < pixels; ++i) for (std::size_t c = 0; c < 3; ++c) {
                    const std::size_t k = i * 4 + c;
                    if (std::fabs(aa_level(static_cast<double>(smooth[k])) - aa_level(static_cast<double>(bare[k]))) > 2.0) { stands[i] = 1; break; }
                }
            }
            const auto apart = [&](std::size_t a, std::size_t b) {
                if (figure) return stands[a] != stands[b];
                for (std::size_t c = 0; c < 3; ++c) if (std::fabs(truths[f][a * 3 + c] - truths[f][b * 3 + c]) > 32.0) return true;
                return false;
            };
            for (std::uint32_t y = 1; y + 1 < h; ++y) for (std::uint32_t x = 1; x + 1 < w; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * w + x;
                mask[i] = apart(i, i - 1) || apart(i, i + 1) || apart(i, i - w) || apart(i, i + w) ? 1 : 0;
            }
            e += aa_error(px, truths[f], w, whole);
            none_at[f] = aa_error(px, truths[f], w, whole, mask);
            msaa_at[f] = aa_error(smooth, truths[f], w, whole, mask);
            e_none += none_at[f]; e_msaa4 += msaa_at[f];
        }
        const double frames = static_cast<double>(kTo - kFrom + 1);
        out.e_none = e / frames; out.e_edges_none = e_none / frames; out.e_edges_msaa4 = e_msaa4 / frames;
        out.truth_64 = truths[kTo];
    }
    if (!run.out.empty()) {
        // the pictures: the method with its sharpening, as a game shows it, and four samples
        Sequence temporal, four;
        if (!temporal.start(device, run, true, error) || !four.start(device, run, true, error)) return false;
        temporal.settings.aa_method = AaMethod::Temporal;
        temporal.settings.aa_sharpness = run.sharpness;
        four.settings.msaa = 4;
        for (std::uint32_t f = 1; f <= kTo; ++f) {
            const std::string number = (f < 10 ? "0" : "") + std::to_string(f);
            if (!temporal.frame(f, px, error) || !write_aa_frame(run.out, "temporal-" + number, w, h, aa_reference_bytes(px), error)) return false;
            if (!four.frame(f, px, error) || !write_aa_frame(run.out, "msaa4-" + number, w, h, aa_reference_bytes(px), error)) return false;
        }
    }
    for (int cut = 0; cut < 2; ++cut) {
        Sequence q;
        if (!q.start(device, run, true, error)) return false;
        q.settings.aa_method = AaMethod::Temporal;
        double e = 0, e_edges = 0;
        for (std::uint32_t f = 1; f <= (cut == 1 ? kCut + kAfter - 1 : kTo); ++f) {
            if (cut == 1 && f == kCut) q.renderer->cut_camera();
            if (!q.frame(f, px, error)) return false;
            if (q.renderer->stats().aa_method != static_cast<std::uint32_t>(AaMethod::Temporal)) { error = "the device does not draw the temporal method"; return false; }
            if (cut == 1 && f >= kCut) {
                out.e_cut[f - kCut] = aa_error(px, truths[f], w, whole, masks[f]);
                out.e_cut_none[f - kCut] = none_at[f]; out.e_cut_msaa4[f - kCut] = msaa_at[f];
            }
            if (cut == 1 || f < kFrom) continue;
            e += aa_error(px, truths[f], w, whole);
            e_edges += aa_error(px, truths[f], w, whole, masks[f]);
        }
        if (cut == 1) continue;
        out.frame_64 = px;
        out.e_temporal = e / static_cast<double>(kTo - kFrom + 1); out.e_edges = e_edges / static_cast<double>(kTo - kFrom + 1);
        out.history_resets = q.renderer->stats().history_resets;
        out.aa_bytes = q.renderer->stats().aa_bytes;
    }
    // what the debug views 25 and 26 show on those edges
    for (const std::uint32_t view : {kHistoryWeightDebugView, kHistoryRejectionDebugView}) {
        Sequence q;
        if (!q.start(device, run, true, error)) return false;
        q.settings.aa_method = AaMethod::Temporal;
        q.settings.debug_view = view;
        double sum[3] = {0, 0, 0};
        std::size_t n = 0;
        for (std::uint32_t f = 1; f <= kTo; ++f) {
            if (!q.frame(f, px, error)) return false;
            if (f < kFrom) continue;
            for (std::size_t i = 0; i < pixels; ++i) {
                if (masks[f][i] == 0) continue;
                ++n;
                const float red = px[i * 4], green = px[i * 4 + 1];
                sum[0] += static_cast<double>(red);
                if (red > 0.5f && green > 0.5f) sum[1] += 1;
                if (red > 0.5f && green < 0.5f) sum[2] += 1;
            }
        }
        if (n == 0) continue;
        if (view == kHistoryWeightDebugView) out.kept = sum[0] / static_cast<double>(n);
        else { out.dropped_velocity = sum[1] / static_cast<double>(n); out.dropped_depth = sum[2] / static_cast<double>(n); }
    }
    return true;
}

bool measure_split(r::Device& device, const AaRun& run, AaMeasure& out, std::string& error) {
    if ((run.width & 1u) != 0 || run.width < 32) { error = "the split scene needs an even width of at least 32 pixels"; return false; }
    AaRun single = run;
    single.kind = AaSceneKind::Still;
    single.width /= 2;
    Sequence one, two, front;
    if (!one.start(device, single, true, error) || !two.start(device, run, true, error)) return false;
    if (run.options.apart) {
        single.options.apart = false;
        if (!front.start(device, single, true, error)) return false;
    }
    one.settings.aa_method = two.settings.aa_method = AaMethod::Temporal;
    front.settings.aa_method = AaMethod::Temporal;
    std::vector<float> one_frame, two_frame, front_frame;
    for (std::uint32_t frame = 1; frame <= 64; ++frame)
        if (!one.frame(frame, one_frame, error) || !two.frame(frame, two_frame, error) ||
            (run.options.apart && !front.frame(frame, front_frame, error))) return false;
    const std::uint32_t half = run.width / 2;
    double difference[2] = {0, 0};
    for (std::uint32_t y = 0; y < run.height; ++y) for (std::uint32_t x = 0; x < half; ++x)
        for (std::uint32_t c = 0; c < 3; ++c) {
            const std::size_t base = (static_cast<std::size_t>(y) * half + x) * 4 + c;
            for (std::uint32_t side = 0; side < 2; ++side) {
                const std::size_t index = (static_cast<std::size_t>(y) * run.width + x + side * half) * 4 + c;
                const std::vector<float>& reference = side == 0 || !run.options.apart ? one_frame : front_frame;
                difference[side] += std::fabs(aa_level(static_cast<double>(reference[base])) - aa_level(static_cast<double>(two_frame[index])));
            }
        }
    const double count = static_cast<double>(half) * static_cast<double>(run.height) * 3.0;
    out.split_left_difference = difference[0] / count;
    out.split_right_difference = difference[1] / count;
    out.frame_64 = std::move(two_frame);
    out.aa_bytes = two.renderer->stats().aa_bytes;
    out.history_resets = two.renderer->stats().history_resets;
    return true;
}
}  // namespace

bool measure_aa_scene(r::Device& device, const AaRun& run, AaMeasure& out, std::string& error) {
    out = AaMeasure{};
    if (const std::uint32_t least = aa_scene_least_width(run.kind, run.height); run.width < least) {
        error = "the " + std::string(aa_scene_kind_name(run.kind)) + " scene needs a frame at least " + std::to_string(least) + " pixels wide at a height of " + std::to_string(run.height) + ": its mover leaves a narrower one by frame 64";
        return false;
    }
    if (run.kind == AaSceneKind::Flight) { error = "the flight is measured by jage aa flight"; return false; }
    if (run.kind == AaSceneKind::Particles) return measure_particles(device, run, out, error);
    if (run.kind == AaSceneKind::Split) return measure_split(device, run, out, error);
    if (run.kind == AaSceneKind::Run || run.kind == AaSceneKind::Turn) return measure_edges(device, run, out, error);
    const std::uint32_t w = run.width, h = run.height;
    const AaRect whole = run.kind == AaSceneKind::GraphCard ? AaRect{w / 4, h / 4, w * 3 / 4, h * 3 / 4} : AaRect{0, 0, w, h};
    const bool moving = run.kind == AaSceneKind::Pan || run.kind == AaSceneKind::GraphCard, character = run.kind == AaSceneKind::Character, edge = run.kind == AaSceneKind::Edge || character;
    std::vector<std::vector<float>> none_last;  // edge, character: the frames 49 to 64 without the method
    std::vector<float> px;
    // 1. the frames without the method and their ground truths: frame 64, the frames 49 to 64 of a moving scene, 60 to 64 of the edge
    const std::uint32_t first_truth = moving || edge ? 49u : 64u;
    std::vector<std::vector<double>> truths(65);
    AaScene scene;
    std::vector<std::vector<std::uint8_t>> masks(65);
    {
        Sequence none;
        if (!none.start(device, run, true, error)) return false;
        scene = none.scene;
        for (std::uint32_t f = first_truth; f <= 64; ++f) masks[f] = whole_mask(scene, f);
        double e = 0, e_panel = 0;
        for (std::uint32_t f = 1; f <= 64; ++f) {
            if (!none.frame(f, px, error)) return false;
            if (f < first_truth) continue;
            if (edge) none_last.push_back(px);
            if (!none.truth(truths[f], error)) return false;
            if (moving || f == 64) e += aa_error(px, truths[f], w, whole, masks[f]);
            if (moving && run.options.late_opaque) e_panel += aa_error(px, truths[f], w, box_rect(scene, f, kPanelCentre, kPanelHalf, kPanelInset));
            if (f == 64 && run.kind == AaSceneKind::Still) out.e_pane_none = aa_error(px, truths[f], w, scene.pane);
        }
        out.e_none = moving ? e / 16.0 : e;
        if (moving && run.options.late_opaque) out.e_panel_none = e_panel / 16.0;
        out.truth_64 = truths[64];
    }
    // 2. the method
    std::vector<std::vector<float>> last;  // frames 49 to 64
    {
        Sequence temporal;
        if (!temporal.start(device, run, true, error)) return false;
        temporal.settings.aa_method = AaMethod::Temporal;
        double e = 0, e_panel = 0;
        for (std::uint32_t f = 1; f <= 64; ++f) {
            if (!temporal.frame(f, px, error)) return false;
            if (temporal.renderer->stats().aa_method != static_cast<std::uint32_t>(AaMethod::Temporal)) { error = "the device does not draw the temporal method"; return false; }
            if (f == 24) out.frame_24 = px;
            if (f >= 49) last.push_back(px);
            if (f >= first_truth && (moving || f == 64)) e += aa_error(px, truths[f], w, whole, masks[f]);
            if (moving && run.options.late_opaque && f >= 49) e_panel += aa_error(px, truths[f], w, box_rect(scene, f, kPanelCentre, kPanelHalf, kPanelInset));
        }
        out.frame_64 = px;
        out.e_temporal = moving ? e / 16.0 : e;
        if (moving && run.options.late_opaque) out.e_panel = e_panel / 16.0;
        if (run.kind == AaSceneKind::Still) out.e_pane = aa_error(px, truths[64], w, scene.pane);
        out.history_resets = temporal.renderer->stats().history_resets;
        out.aa_bytes = temporal.renderer->stats().aa_bytes;
    }
    if (!edge) out.acutance_resolve = aa_acutance(out.frame_64, truths[64], w, h, masks[64]);
    if (!edge && run.sharpness > 0.0f) {
        // the same frames with the sharpening pass
        Sequence sharp;
        if (!sharp.start(device, run, true, error)) return false;
        sharp.settings.aa_method = AaMethod::Temporal;
        sharp.settings.aa_sharpness = run.sharpness;
        double e = 0, e_panel = 0;
        for (std::uint32_t f = 1; f <= 64; ++f) {
            if (!sharp.frame(f, px, error)) return false;
            if (f >= first_truth && (moving || f == 64)) e += aa_error(px, truths[f], w, whole, masks[f]);
            if (moving && run.options.late_opaque && f >= 49) e_panel += aa_error(px, truths[f], w, box_rect(scene, f, kPanelCentre, kPanelHalf, kPanelInset));
        }
        out.e_sharp = moving ? e / 16.0 : e;
        if (moving && run.options.late_opaque) out.e_panel_sharp = e_panel / 16.0;
        out.acutance = aa_acutance(px, truths[64], w, h, masks[64]);
    }
    std::vector<std::vector<float>> floor_last;  // character: the frames 49 to 64 of the floor run
    if (moving || character) {
        // moving content's floor: the same frames resolved without clip and rejection
        Sequence bare;
        if (!bare.start(device, run, true, error)) return false;
        bare.settings.aa_method = AaMethod::Temporal;
        bare.settings.aa_temporal_floor = true;
        double e = 0, e_panel = 0;
        for (std::uint32_t f = 1; f <= 64; ++f) {
            if (!bare.frame(f, px, error)) return false;
            if (f < 49) continue;
            if (character) floor_last.push_back(px);
            if (moving) e += aa_error(px, truths[f], w, whole, masks[f]);
            if (moving && run.options.late_opaque) e_panel += aa_error(px, truths[f], w, box_rect(scene, f, kPanelCentre, kPanelHalf, kPanelInset));
        }
        if (moving) out.floor_e = e / 16.0;
        if (moving && run.options.late_opaque) out.floor_e_panel = e_panel / 16.0;
    }
    if (!moving && !edge) aa_ripple(last, out.ripple_mean, out.ripple_percentile, masks[64]);
    if (!moving && !edge && scene.pair_count != 0) {
        // the mesh pairs: their regions against the blend of the two levels' ground truths, and the ripple there
        std::vector<double> level[2];
        for (std::uint8_t k = 0; k < 2; ++k) {
            AaRun alone = run;
            alone.options.pair = static_cast<std::uint8_t>(k + 1);
            Sequence one;
            if (!one.start(device, alone, true, error) || !one.frame(64, px, error) || !one.truth(level[k], error)) return false;
        }
        std::vector<std::uint8_t> inside(static_cast<std::size_t>(w) * h, 0);
        for (std::uint32_t k = 0; k < scene.pair_count; ++k) {
            const AaRect rc = scene.pairs[k].inner;
            const double fade = static_cast<double>(scene.pairs[k].fade);
            std::vector<double> blend(level[0].size());
            for (std::size_t i = 0; i < blend.size(); ++i) blend[i] = fade * level[0][i] + (1.0 - fade) * level[1][i];
            out.fade_distance[k] = aa_error(last.back(), blend, w, rc);
            for (std::uint32_t y = rc.y0; y < rc.y1; ++y) for (std::uint32_t x = rc.x0; x < rc.x1; ++x) inside[static_cast<std::size_t>(y) * w + x] = 1;
        }
        double mean = 0;
        aa_ripple(last, mean, out.pair_ripple_percentile, inside);
    }
    if (!moving && !edge) {
        // the floor: the same frames resolved without clip and rejection
        Sequence bare;
        if (!bare.start(device, run, true, error)) return false;
        bare.settings.aa_method = AaMethod::Temporal;
        bare.settings.aa_temporal_floor = true;
        std::vector<std::vector<float>> frames;
        for (std::uint32_t f = 1; f <= 64; ++f) {
            if (!bare.frame(f, px, error)) return false;
            if (f >= 49) frames.push_back(px);
        }
        aa_ripple(frames, out.floor_ripple_mean, out.floor_ripple_percentile, masks[64]);
    }
    // 3. four samples and FXAA on the still scene
    if (run.kind == AaSceneKind::Still && run.compare_methods) {
        for (int m = 0; m < 2; ++m) {
            Sequence other;
            if (!other.start(device, run, true, error)) return false;
            if (m == 0) other.settings.msaa = 4; else other.settings.aa_method = AaMethod::Fxaa;
            for (std::uint32_t f = 1; f <= 64; ++f) if (!other.frame(f, px, error)) return false;
            (m == 0 ? out.e_msaa4 : out.e_fxaa) = aa_error(px, truths[64], w, whole, masks[64]);
        }
    }
    if (edge) {
        // 4. the trail: the method's error where the bar was k frames ago and has not been since, less the same run's without the bar
        Sequence bare_none, bare_temporal;
        if (!bare_none.start(device, run, false, error) || !bare_temporal.start(device, run, false, error)) return false;
        bare_temporal.settings.aa_method = AaMethod::Temporal;
        std::vector<double> bare_truth;
        std::vector<float> bare;
        for (std::uint32_t f = 1; f <= 64; ++f) if (!bare_none.frame(f, px, error) || !bare_temporal.frame(f, bare, error)) return false;
        if (!bare_none.truth(bare_truth, error)) return false;
        const std::size_t pixels = static_cast<std::size_t>(w) * h;
        auto differs = [&](std::uint32_t f, std::size_t i) {
            for (std::size_t c = 0; c < 3; ++c) if (std::fabs(truths[f][i * 3 + c] - bare_truth[i * 3 + c]) > 2.0) return true;
            return false;
        };
        for (const std::uint32_t k : {1u, 4u}) {
            std::vector<std::uint8_t> mask(pixels, 0);
            for (std::size_t i = 0; i < pixels; ++i) {
                bool in = differs(64 - k, i);
                for (std::uint32_t f = 64 - k + 1; in && f <= 64; ++f) in = !differs(f, i);
                mask[i] = in ? 1 : 0;
            }
            const double g = aa_error(out.frame_64, truths[64], w, whole, mask) - aa_error(bare, bare_truth, w, whole, mask);
            (k == 1 ? out.trail_1 : out.trail_4) = g;
        }
        {
            // E over the mover's pixels of each frame
            double e = 0, e_none = 0, e_floor = 0;
            for (std::uint32_t f = 49; f <= 64; ++f) {
                std::vector<std::uint8_t> mask(pixels, 0);
                for (std::size_t i = 0; i < pixels; ++i) mask[i] = differs(f, i) ? 1 : 0;
                e += aa_error(last[f - 49], truths[f], w, whole, mask);
                e_none += aa_error(none_last[f - 49], truths[f], w, whole, mask);
                if (!floor_last.empty()) e_floor += aa_error(floor_last[f - 49], truths[f], w, whole, mask);
            }
            out.e_silhouette = e / 16.0; out.e_silhouette_none = e_none / 16.0;
            if (!floor_last.empty()) out.floor_e_silhouette = e_floor / 16.0;
        }
        // the two columns on each side of the columns the bar touches in the ground truth, moving with it
        const auto band = [&](const std::vector<std::vector<float>>& frames) {
            double sum = 0, squares = 0;
            for (std::uint32_t f = 49; f <= 64; ++f) {
                double centre = 0, half = 0;
                aa_scene_bar_pixels(scene, f, centre, half);
                const std::vector<double>& t = truths[f];
                const auto column = [&](long x) { double v = 0; for (std::uint32_t y = h / 4; y < h * 3 / 4; ++y) v += t[(static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 3 + 1]; return v / static_cast<double>(h * 3 / 4 - h / 4); };
                long left = core::saturate_cast<long>(centre), right = left;
                // a column counts as touched from a tenth of the way from the wall 12 columns off to the bar's middle
                const double wall = column(std::clamp(left - 12, 0L, static_cast<long>(w) - 1));
                const double touched = wall + 0.1 * (column(left) - wall);
                while (left > 2 && column(left - 1) > touched) --left;
                while (right + 3 < static_cast<long>(w) && column(right + 1) > touched) ++right;
                const std::vector<float>& frame = frames[f - 49];
                const double v = 0.5 * (rect_mean_luminance(frame, t, w, h, static_cast<double>(left - 2), static_cast<double>(left)) + rect_mean_luminance(frame, t, w, h, static_cast<double>(right + 1), static_cast<double>(right + 3)));
                sum += v; squares += v * v;
            }
            const double mean = sum / 16.0;
            return std::sqrt(std::max(0.0, squares / 16.0 - mean * mean));
        };
        if (run.options.motion_blur && !character) out.band_deviation = band(last);
    }
    return true;
}

namespace {
void print_row(const char* name, double value, const char* bound) {
    if (value >= 0) std::printf("  %-34s %8.3f   %s\n", name, value, bound);
}

int cmd_aa(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "flight") return cmd_aa_flight(args.subspan(1));
    if (args.empty()) {
        std::printf("usage: jage aa flight [options, see jage aa flight --help] | jage aa still|edge|pan|character|particles|split|graph-card|run|turn [--quality low|high] [--sharpness S] [--size WxH] [--dof] [--motion-blur] [--late-opaque] [--apart] [--leaves] [--scale S] [--out <directory>]\n");
        return 2;
    }
    AaRun run;
    if (!parse_aa_scene_kind(args[0], run.kind)) { std::printf("unknown scene %s\n", std::string(args[0]).c_str()); return 2; }
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--quality" && has) { if (next == "low") run.quality = AaTemporalQuality::Low; else if (next == "high") run.quality = AaTemporalQuality::High; else { std::printf("--quality takes low or high\n"); return 2; } ++i; }
        else if (args[i] == "--size" && has) { unsigned w = 0, h = 0; if (std::sscanf(next.c_str(), "%ux%u", &w, &h) == 2 && w >= 16 && h >= 16 && w <= 16384 && h <= 16384) { run.width = w; run.height = h; } else { std::printf("--size takes WxH from 16x16 to 16384x16384\n"); return 2; } ++i; }
        else if (args[i] == "--scale" && has) { float v = 0; if (std::sscanf(next.c_str(), "%f", &v) == 1 && v >= kRenderScaleMin && v <= 1.0f) run.scale = v; else { std::printf("--scale takes 0.5 to 1\n"); return 2; } ++i; }
        else if (args[i] == "--sharpness" && has) { float v = -1; if (std::sscanf(next.c_str(), "%f", &v) == 1 && v >= 0.0f && v <= 1.0f) run.sharpness = v; else { std::printf("--sharpness takes 0 to 1\n"); return 2; } ++i; }
        else if (args[i] == "--dof") run.options.dof = true;
        else if (args[i] == "--motion-blur") run.options.motion_blur = true;
        else if (args[i] == "--late-opaque") run.options.late_opaque = true;
        else if (args[i] == "--apart") run.options.apart = true;
        else if (args[i] == "--leaves") run.options.leaves = true;
        else if (args[i] == "--out" && has) { run.out = next; ++i; }
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("aa: a native graphics device is required\n"); return 1; }
    if (!temporal_capable(dev->capabilities())) { std::printf("aa: %s\n", std::string(feature_refusal(dev->capabilities(), "aa.method")).c_str()); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    AaMeasure m;
    std::string error;
    if (!measure_aa_scene(*dev, run, m, error)) { std::printf("aa: %s\n", error.c_str()); return 1; }
    const bool high = run.quality == AaTemporalQuality::High;
    std::printf("aa %s at %ux%u, %s, levels of 255 (manual 15, \"Temporal anti-aliasing scenes\")\n", std::string(aa_scene_kind_name(run.kind)).c_str(), run.width, run.height, high ? "high" : "low");
    const bool pan = run.kind == AaSceneKind::Pan || run.kind == AaSceneKind::GraphCard, still = run.kind == AaSceneKind::Still;
    print_row("E, the method", m.e_temporal, pan ? "at most 1.05 of the floor and 0.95 of E without" : still ? (run.options.dof ? "at most 0.6 of E without" : "at most 0.70 of E without") : "");
    print_row("split lower difference", m.split_left_difference, "at most one level from the one-camera run");
    print_row("split frame difference", m.split_right_difference, "at most one level from the one-camera run");
    print_row("E, no anti-aliasing", m.e_none, "");
    print_row("E, the floor", m.floor_e, "");
    print_row("E, four samples", m.e_msaa4, "");
    print_row("E, FXAA", m.e_fxaa, "");
    print_row("ripple, mean", m.ripple_mean, "at most 2.0 of the floor");
    print_row("ripple, 99.9th percentile", m.ripple_percentile, "at most 2.0 of the floor");
    print_row("floor of the ripple, mean", m.floor_ripple_mean, "");
    print_row("floor, 99.9th percentile", m.floor_ripple_percentile, "");
    print_row("E on the reactive pane", m.e_pane, high ? "at most 0.6 of E without" : "at most 0.7 of E without");
    print_row("E on the pane, no anti-aliasing", m.e_pane_none, "");
    print_row("acutance, the resolve alone", m.acutance_resolve, "");
    if (m.acutance >= 0) {
        const AaRun bound;  // the still scene's band is of the default sharpness at the scene's own size
        const bool band = run.sharpness == bound.sharpness && run.width == bound.width && run.height == bound.height;
        std::printf("  with the sharpening at %.2f:\n", static_cast<double>(run.sharpness));
        print_row("  acutance", m.acutance, still ? (band ? "0.96 to 1.04" : "") : (high ? "at least 0.80" : "at least 0.70"));
        print_row("  E", m.e_sharp, "");
        print_row("  E on the late panel", m.e_panel_sharp, "");
    }
    print_row("E on the late panel", m.e_panel, "at most 1.05 of the floor");
    print_row("E on the panel, no anti-aliasing", m.e_panel_none, "");
    print_row("E on the panel, the floor", m.floor_e_panel, "");
    if (run.kind == AaSceneKind::Edge || run.kind == AaSceneKind::Character) {
        std::printf("  %-34s %8.3f   %s\n", "trail one frame on, G(1)", m.trail_1, high ? "at most 4.0" : "at most 5.0");
        std::printf("  %-34s %8.3f   %s\n", "trail four frames on, G(4)", m.trail_4, run.options.dof ? (high ? "at most 1.5" : "at most 2.0") : (high ? "at most 1.0" : "at most 1.5"));
    }
    print_row("band deviation", m.band_deviation, high ? "at most 1.0" : "at most 1.5");
    print_row("E inside the silhouette", m.e_silhouette, run.kind == AaSceneKind::Character ? (high ? "at most 1.05 of the floor and 0.96 of E without" : "at most 1.05 of the floor and 0.95 of E without") : "");
    print_row("E inside it, no anti-aliasing", m.e_silhouette_none, "");
    print_row("E inside it, the floor", m.floor_e_silhouette, "");
    print_row("E on the hard edges", m.e_edges, run.kind == AaSceneKind::Turn ? "at most 0.8 of E without" : "at most 0.62 of E without");
    print_row("E there, no anti-aliasing", m.e_edges_none, "");
    print_row("E there, four samples", m.e_edges_msaa4, "");
    for (int k = 0; k < 4; ++k) if (m.e_cut[k] >= 0) std::printf("  frame %d after a cut, there         %8.3f   none %.3f, four samples %.3f\n", k + 1, m.e_cut[k], m.e_cut_none[k], m.e_cut_msaa4[k]);
    print_row("the history's share there", m.kept, run.kind == AaSceneKind::Turn ? "at least 0.55" : "at least 0.6");
    print_row("dropped there by its velocity", m.dropped_velocity, run.kind == AaSceneKind::Turn ? "of the pixels, at most 0.02" : "of the pixels, at most 0.2");
    print_row("dropped there by its depth", m.dropped_depth, "of the pixels");
    static const char* const kBlend[4] = {"alpha", "premultiplied", "additive", "multiply"};
    for (int k = 0; k < 4; ++k) {
        if (m.contribution[k] < 0) continue;
        std::printf("  C, the %-26s %8.3f   0.90 to 1.10 (reactive value %.3f)\n", (std::string(kBlend[k]) + " sprite").c_str(), m.contribution[k], m.reactive[k]);
    }
    print_row("mesh pair at fade 0.5, distance", m.fade_distance[0], "at most 8");
    print_row("mesh pair at fade 0.25, distance", m.fade_distance[1], "at most 8");
    print_row("mesh pairs, ripple 99.9th", m.pair_ripple_percentile, "at most 6.0");
    std::printf("  history resets %u, %llu bytes of histories\n", m.history_resets, static_cast<unsigned long long>(m.aa_bytes));
    return 0;
}
}  // namespace

std::vector<std::uint8_t> aa_reference_bytes(std::span<const float> frame) {
    std::vector<std::uint8_t> out(frame.size());
    for (std::size_t i = 0; i < frame.size(); ++i) {
        const double v = static_cast<double>(frame[i]);
        out[i] = core::saturate_cast<std::uint8_t>((i & 3u) != 3u ? aa_level(v) + 0.5 : std::clamp(v, 0.0, 1.0) * 255.0 + 0.5);
    }
    return out;
}

std::string aa_scene_reference_name(AaSceneKind kind, r::Backend backend) {
    return "aa-temporal-" + std::string(aa_scene_kind_name(kind)) + std::string(r::reference_suffix(backend)) + ".rgba";
}

// A still frame of the method: the history is read from the second frame on and the eighth frame lies nearer the supersampled picture than a frame without the method.
bool probe_aa_temporal() {
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    if (!temporal_capable(dev->capabilities())) return true;
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start();
    struct JobsStop { bool on; ~JobsStop() { if (on && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    std::string error;
    AaRun run;
    Sequence none, temporal;
    if (!none.start(*dev, run, true, error) || !temporal.start(*dev, run, true, error)) return probe_failed("renderer/aa-temporal", error);
    temporal.settings.aa_method = AaMethod::Temporal;
    std::vector<float> plain, resolved;
    std::vector<double> truth;
    for (std::uint32_t f = 1; f <= 8; ++f) {
        if (!none.frame(f, plain, error) || !temporal.frame(f, resolved, error)) return probe_failed("renderer/aa-temporal", error);
        const RenderStats& st = temporal.renderer->stats();
        if (st.aa_method != static_cast<std::uint32_t>(AaMethod::Temporal) || st.history_valid != (f > 1) || st.jitter_phase != f - 1 || st.history_resets != 1) return probe_failed("renderer/aa-temporal", "frame " + std::to_string(f) + " did not resolve with its history");
    }
    if (!none.truth(truth, error)) return probe_failed("renderer/aa-temporal", error);
    const AaRect whole{0, 0, run.width, run.height};
    const double e = aa_error(resolved, truth, run.width, whole), e_none = aa_error(plain, truth, run.width, whole);
    if (!(e < e_none)) return probe_failed("renderer/aa-temporal", "the method's eighth frame is " + std::to_string(e) + " levels from the supersampled picture, a frame without it " + std::to_string(e_none));
    return true;
}

namespace {
struct AaBenchFrame {
    Renderer* renderer = nullptr;
    ecs::World* world = nullptr;
    AaScene* scene = nullptr;
    core::BenchSession* session = nullptr;
    bool cuts = false;
};

void aa_bench_before(void* user, std::uint64_t step) {
    auto& frame = *static_cast<AaBenchFrame*>(user);
    step_aa_scene(*frame.world, *frame.scene, static_cast<std::uint32_t>(step + 1));
    draw_aa_scene(*frame.renderer, *frame.scene);
    if (frame.cuts && step % 3 == 0) frame.renderer->cut_camera();
}

void aa_bench_after(void* user, std::uint64_t) {
    auto& frame = *static_cast<AaBenchFrame*>(user);
    frame.session->counter("aa_bytes", static_cast<std::int64_t>(frame.renderer->stats().aa_bytes));
}

core::BenchOutcome run_aa_bench(core::BenchSession& session, const void*, std::string& error) {
    const std::string_view method = session.text("method"), quality = session.text("quality");
    const std::string_view scene_name = session.text("scene");
    if (method != "none" && method != "fxaa" && method != "temporal") { error = "method takes none, fxaa or temporal"; return core::BenchOutcome::BadInput; }
    if (quality != "low" && quality != "high") { error = "quality takes low or high"; return core::BenchOutcome::BadInput; }
    if (scene_name != "still" && scene_name != "graph-card" && scene_name != "flight" && scene_name != "turn" && scene_name != "cut") { error = "scene takes still, graph-card, flight, turn or cut"; return core::BenchOutcome::BadInput; }
    std::int64_t cameras = 0, samples = 0;
    if (!session.integer("cameras", 1, 2, cameras, error) || !session.integer("samples", 1, 4, samples, error)) return core::BenchOutcome::BadInput;
    if (samples != 1 && samples != 4) { error = "samples takes 1 or 4"; return core::BenchOutcome::BadInput; }
    if (scene_name == "graph-card" && cameras != 1) { error = "graph-card takes one camera"; return core::BenchOutcome::BadInput; }
    if (scene_name == "flight" && cameras != 1) { error = "the flight has one camera"; return core::BenchOutcome::BadInput; }
    if ((scene_name == "turn" || scene_name == "cut") && cameras != 1) { error = "the turn has one camera"; return core::BenchOutcome::BadInput; }
    AaFlightMethod choice;
    if (!session.text("choice").empty() && !parse_aa_flight_method(session.text("choice"), choice, error)) return core::BenchOutcome::BadInput;
    const std::string sharpness_text(session.text("sharpness"));
    char* end = nullptr;
    const float sharpness = std::strtof(sharpness_text.c_str(), &end);
    if (end != sharpness_text.c_str() + sharpness_text.size() || !std::isfinite(sharpness) || sharpness < 0 || sharpness > 1) {
        error = "sharpness takes a number from 0 to 1";
        return core::BenchOutcome::BadInput;
    }
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<r::Device> device = create_bench_device(session, outcome, error);
    if (!device) return outcome;
    if ((choice.name.empty() ? method == "temporal" : choice.settings.aa_method == AaMethod::Temporal) && !temporal_capable(device->capabilities())) { error = feature_refusal(device->capabilities(), "aa.method"); return core::BenchOutcome::Unsupported; }
    Renderer renderer(*device);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    AaScene scene;
    const AaSceneKind scene_kind = scene_name == "graph-card" ? AaSceneKind::GraphCard : scene_name == "flight" ? AaSceneKind::Flight : scene_name == "turn" || scene_name == "cut" ? AaSceneKind::Turn : cameras == 2 ? AaSceneKind::Split : AaSceneKind::Still;
    if (!build_aa_scene(renderer, world, scene_kind, {}, session.setup().width, session.setup().height, scene, error)) return core::BenchOutcome::Failed;
    RenderSettings settings = aa_scene_settings(session.setup().width, session.setup().height);
    settings.aa_method = method == "temporal" ? AaMethod::Temporal : method == "fxaa" ? AaMethod::Fxaa : AaMethod::None;
    settings.aa_temporal_quality = quality == "high" ? AaTemporalQuality::High : AaTemporalQuality::Low;
    settings.aa_sharpness = sharpness;
    settings.msaa = static_cast<std::uint32_t>(samples);
    session.fact("scene", core::json::Value(std::string(scene_name)));
    if (!choice.name.empty()) {
        const RenderSettings& c = choice.settings;
        settings.aa_method = c.aa_method; settings.aa_temporal_quality = c.aa_temporal_quality; settings.aa_sharpness = c.aa_sharpness; settings.msaa = c.msaa;
        settings.render_scale = c.render_scale; settings.render_scale_filter = c.render_scale_filter; settings.mip_bias = c.mip_bias;
        settings.upscaler = c.upscaler; settings.upscaler_mode = c.upscaler_mode; settings.anisotropic_filtering = c.anisotropic_filtering;
    }
    if (settings.upscaler != UpscalerBackend::None) {
        std::vector<float> px;   // a capture waits for the upscaler's pipelines
        if (!renderer.render_to_float(world, settings, px, error)) return core::BenchOutcome::Failed;
        if (renderer.upscaler_status().active != settings.upscaler) { error = renderer.upscaler_status().reason; return core::BenchOutcome::Unsupported; }
    }
    AaBenchFrame frame{&renderer, &world, &scene, &session, scene_name == "cut"};
    const BenchFrameHooks hooks{&aa_bench_before, &aa_bench_after, &frame};
    return run_bench_frames(session, *device, renderer, world, settings, hooks, error);
}

constexpr std::string_view kAaBenchTiers[] = {"medium", "high"};
constexpr core::BenchParameter kAaBenchParameters[] = {
    {"scene", "still", "still, graph-card (time-displaced graph cards), flight (the fly-through), turn (an uneven turn over grass and leaves) or cut (that turn with a camera cut every third frame, so every pixel is young)"},
    {"method", "temporal", "none, fxaa or temporal"},
    {"quality", "high", "the temporal resolve's low or high form"},
    {"sharpness", "0.15", "the temporal sharpen control, 0 to 1"},
    {"samples", "1", "one or four raster samples"},
    {"cameras", "1", "one camera or two screen cameras"},
    {"choice", "", "a choice of jage aa flight in place of method, quality, sharpness and samples"},
};
}  // namespace

}  // namespace jage::renderer

JAGE_COMMAND("aa", "renderer", "the temporal anti-aliasing's acceptance scenes (a still scene, a moving edge, a pan, a skinned figure, blended sprites, two screen cameras, cards a graph's clock moves, a figure the camera runs beside, or an uneven turn over grass and leaves): the method's frames against their reference in display levels; flight: the fly-through that measures edge crawl, broken lines, trails, flicker and sharpness of every anti-aliasing choice", "flight [--help] [--methods <choice,..>] [--size WxH] [--out <directory>] [--json] | still|edge|pan|character|particles|split|graph-card|run|turn [--quality low|high] [--sharpness S] [--size WxH] [--dof] [--motion-blur] [--late-opaque] [--apart] [--leaves] [--scale S] [--out <directory>]", &jage::renderer::cmd_aa, None,
             {.values = "methods size quality sharpness scale", .paths = "out", .flags = "help json dof motion-blur late-opaque apart leaves"});
JAGE_TEST_SCENE_PROBE("aa-temporal", "renderer", &jage::renderer::probe_aa_temporal);
JAGE_BENCH_SCENE({
    .name = "renderer/aa",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "the temporal resolve and sharpen beside one- and four-sample frames, over a still scene, cards a graph's clock moves or the fly-through",
    .steps = 240,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = jage::renderer::kAaBenchTiers,
    .default_tier = "high",
    .parameters = jage::renderer::kAaBenchParameters,
    .run = &jage::renderer::run_aa_bench,
});
