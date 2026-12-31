// The weather captures' world stage (manual 38, "The world stage"): the coast tile in its ground, the canal city inland, a forest of
// primitive trees with alpha-tested leaf cards, an arcade roof on pillars and a dark room with a window, deterministic by seed.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/command_part.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/render.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/render.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/capture.hpp"
#include "jage/weather/render.hpp"

namespace jage::water {
namespace {
namespace rn = renderer;
namespace dm = core::detmath;
namespace wk = weather;

constexpr float kSea = -6;                  // sea level: the town's canal stands 6 m above it
constexpr float kCoastSea = 48.8284187f;      // the coast tile's own sea level in its metres
constexpr float kGround = 1;                // the flat ground of the town, the meadow and the forest
constexpr float kTileX = 672, kTileZ = 128; // the tile's centre: its land to the north-west, the sea east and south
constexpr float kGrid = 32;                 // the surrounding ground's spacing; the tile's edges lie on its lines
constexpr int kGridHalf = 94;               // the surrounding ground: 189 x 189 vertices, 6 km a side
constexpr Vec3 kArcade{-120, kGround, 205};
constexpr Vec3 kRoom{-50, kGround, 262};
constexpr float kLampCandela = 40;  // the room's lamps

struct Hash {
    std::uint64_t h = 1469598103934665603ull;
    std::vector<std::uint32_t> codes;
    std::vector<float> floats;
    void bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    }
    void f(float v) { std::uint32_t u = 0; std::memcpy(&u, &v, 4); bytes(&u, 4); floats.push_back(v); }
    void u(std::uint32_t v) { bytes(&v, 4); codes.push_back(v); }
    void v3(Vec3 v) { f(v.x); f(v.y); f(v.z); }
};

std::uint32_t mix(std::uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
float hash01(std::uint32_t x, std::uint32_t z, std::uint32_t seed) {
    const std::uint32_t k = mix(x * 73856093u ^ z * 19349663u ^ mix(seed * 83492791u + 0x9e3779b9u));
    return static_cast<float>(k >> 8) * (1.0f / 16777216.0f);
}
float smoothstep(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
float value_noise(float x, float z, std::uint32_t seed) {
    const float fx = std::floor(x), fz = std::floor(z);
    const auto ix = static_cast<std::uint32_t>(core::saturate_cast<std::int32_t>(fx)), iz = static_cast<std::uint32_t>(core::saturate_cast<std::int32_t>(fz));
    const float tx = smoothstep(0, 1, x - fx), tz = smoothstep(0, 1, z - fz);
    const float a = hash01(ix, iz, seed), b = hash01(ix + 1u, iz, seed), c = hash01(ix, iz + 1u, seed), d = hash01(ix + 1u, iz + 1u, seed);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * tz;
}
float fbm(float x, float z, std::uint32_t seed) {
    float sum = 0, amp = 0.5f, freq = 1, norm = 0;
    for (std::uint32_t o = 0; o < 4; ++o) {
        sum += amp * value_noise(x * freq, z * freq, seed + o);
        norm += amp;
        amp *= 0.5f;
        freq *= 2;
    }
    return sum / norm;
}

schema::Quat yaw_pitch(double yaw_degrees, double pitch_degrees) {
    const double y = yaw_degrees * 3.14159265358979323846 / 360.0, p = pitch_degrees * 3.14159265358979323846 / 360.0;
    const auto cy = static_cast<float>(dm::cos(y)), sy = static_cast<float>(dm::sin(y)), cp = static_cast<float>(dm::cos(p)), sp = static_cast<float>(dm::sin(p));
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

// what the stage holds outside its world's components, per world
struct Owned { std::vector<std::uint64_t> meshes, materials; };
std::mutex g_owned_mutex;
std::unordered_map<const ecs::World*, Owned> g_owned;

struct Builder {
    rn::Renderer& rnd;
    ecs::World& w;
    std::uint32_t seed;
    Hash hash;
    std::uint64_t next_id = 1000;
    std::uint32_t entities = 0;
    Owned owned;

    ecs::Entity put(Vec3 at, Vec3 scale, schema::Quat rotation, std::uint32_t mesh, std::uint32_t material, std::uint32_t kind) {
        const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = at;
        t.scale = scale;
        t.rotation = rotation;
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++;
        mr->material.id = next_id++;
        rnd.bind_mesh(mr->mesh.id, mesh);
        rnd.bind_material(mr->material.id, material);
        hash.u(kind);
        hash.v3(at);
        hash.v3(scale);
        hash.f(rotation.x); hash.f(rotation.y); hash.f(rotation.z); hash.f(rotation.w);
        ++entities;
        return e;
    }
    std::uint32_t material(const char* key, schema::Color c, float smooth, std::uint32_t base_map, bool cutout) {
        if (const std::uint32_t found = rnd.materials().find(key); found != 0xFFFFFFFFu) return found;
        rn::GpuMaterial m;
        m.sampler = rnd.textures().sampler();
        m.base_color[0] = c.r; m.base_color[1] = c.g; m.base_color[2] = c.b; m.base_color[3] = 1;
        m.smoothness = smooth;
        m.base_map = base_map;
        if (cutout) { m.flags |= rn::kAlphaClip | rn::kDoubleSided; m.alpha_cutoff = 0.5f; }
        return rnd.materials().add(key, m, "Lit", false, cutout);
    }
    std::uint32_t primitive(const char* key, const assets::MeshPrimitive& p) {
        const std::uint32_t found = rnd.meshes().find(key);
        return found != 0 ? found : rnd.meshes().add_primitive(key, p);
    }
    // a ground mesh: positions, normals and indices, one Lit colour
    void ground(const char* name, const std::vector<schema::Vec3>& p, const std::vector<schema::Vec3>& n, const std::vector<std::uint32_t>& idx, schema::Color c) {
        const std::uint64_t mesh = rnd.create_mesh(name);
        rn::DynamicMesh* dmesh = rnd.dynamic_mesh(mesh);
        if (dmesh == nullptr) return;
        std::vector<schema::Vec2> uv(p.size());
        for (std::size_t i = 0; i < p.size(); ++i) uv[i] = {p[i].x / 16.0f, p[i].z / 16.0f};
        const std::vector<schema::Vec4> tangents(p.size(), schema::Vec4{1, 0, 0, 1});
        dmesh->clear();
        (void)dmesh->set_index_format(rn::IndexFormat::UInt32);
        (void)dmesh->set_positions(p);
        (void)dmesh->set_normals(n);
        (void)dmesh->set_tangents(tangents);
        (void)dmesh->set_uvs(0, uv);
        dmesh->set_submesh_count(1);
        (void)dmesh->set_indices(idx, 0);
        rn::RuntimeMaterial m("Lit");
        (void)m.set_color("_BaseColor", c);
        (void)m.set_float("_Smoothness", 0.1f);
        const std::uint64_t mat = rnd.create_material(std::string(name) + "-material", m);
        owned.meshes.push_back(mesh);
        owned.materials.push_back(mat);
        const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
        rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(e);
        mr.mesh.id = rn::Renderer::submesh_id(mesh, 0);
        mr.material.id = mat;
        hash.u(0x6E0u);
        hash.u(static_cast<std::uint32_t>(p.size()));
        for (const schema::Vec3& v : p) hash.f(v.y);
        ++entities;
    }
};

// the coast tile's height above the stage's sea at its sample (x, z), clamped to the tile
float tile_height(const CoastGround& g, std::int32_t x, std::int32_t z) {
    const auto n = static_cast<std::int32_t>(g.samples);
    return g.heights[static_cast<std::size_t>(std::clamp(z, 0, n - 1)) * g.samples + static_cast<std::size_t>(std::clamp(x, 0, n - 1))] - kCoastSea + kSea;
}

// the ground around the tile: rolling land with the town, meadow and forest flattened, the sea to the east and south, eased into the
// tile's edge over 192 m
float land_height(const CoastGround& g, float x, float z, std::uint32_t seed) {
    const float hills = kGround + 2 + 20 * fbm(x / 600.0f, z / 600.0f, seed);
    const float outside = std::max({-470.0f - x, x - 230.0f, -180.0f - z, z - 310.0f, 0.0f});
    float h = hills + (kGround - hills) * (1 - smoothstep(0, 180, outside));
    const float sea = 1 - smoothstep(-80, 80, std::max(x - 800.0f, z - 300.0f));
    h = (kSea - 20) + (h - (kSea - 20)) * sea;
    const float half = static_cast<float>(g.samples - 1) * g.spacing * 0.5f;
    const float dx = std::max(std::fabs(x - kTileX) - half, 0.0f), dz = std::max(std::fabs(z - kTileZ) - half, 0.0f), d = std::max(dx, dz);
    if (d >= 192) return h;
    const auto sx = jage::core::saturate_cast<std::int32_t>(std::round((std::clamp(x, kTileX - half, kTileX + half) - (kTileX - half)) / g.spacing));
    const auto sz = jage::core::saturate_cast<std::int32_t>(std::round((std::clamp(z, kTileZ - half, kTileZ + half) - (kTileZ - half)) / g.spacing));
    const float edge = tile_height(g, sx, sz);
    return edge + (h - edge) * smoothstep(0, 192, d);
}

void build_ground(Builder& b, const CoastGround& g) {
    const std::uint32_t n = g.samples;
    const float half = static_cast<float>(n - 1) * g.spacing * 0.5f;
    std::vector<schema::Vec3> p, nn;
    std::vector<std::uint32_t> idx;
    // the tile at its 2 m, with a skirt 8 m deep along its border against the cracks to the coarser ground
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t x = 0; x < n; ++x) {
            const auto xi = static_cast<std::int32_t>(x), zi = static_cast<std::int32_t>(z);
            p.push_back({kTileX - half + static_cast<float>(x) * g.spacing, tile_height(g, xi, zi), kTileZ - half + static_cast<float>(z) * g.spacing});
            const float dx = tile_height(g, xi + 1, zi) - tile_height(g, xi - 1, zi), dz = tile_height(g, xi, zi + 1) - tile_height(g, xi, zi - 1);
            const float len = std::sqrt(dx * dx + dz * dz + 16 * g.spacing * g.spacing);
            nn.push_back({-dx / len, 4 * g.spacing / len, -dz / len});
        }
    for (std::uint32_t z = 0; z + 1 < n; ++z)
        for (std::uint32_t x = 0; x + 1 < n; ++x) {
            const std::uint32_t a = z * n + x, c = a + n;
            idx.insert(idx.end(), {a, c, a + 1, a + 1, c, c + 1});
        }
    std::vector<std::uint32_t> ring;
    for (std::uint32_t x = 0; x + 1 < n; ++x) ring.push_back(x);
    for (std::uint32_t z = 0; z + 1 < n; ++z) ring.push_back(z * n + n - 1);
    for (std::uint32_t x = n - 1; x > 0; --x) ring.push_back((n - 1) * n + x);
    for (std::uint32_t z = n - 1; z > 0; --z) ring.push_back(z * n);
    const auto first = static_cast<std::uint32_t>(p.size());
    for (const std::uint32_t r : ring) {
        p.push_back({p[r].x, p[r].y - 8, p[r].z});
        nn.push_back(nn[r]);
    }
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const std::uint32_t a = ring[i], c = ring[(i + 1) % ring.size()], a2 = first + static_cast<std::uint32_t>(i), c2 = first + static_cast<std::uint32_t>((i + 1) % ring.size());
        idx.insert(idx.end(), {a, a2, c, c, a2, c2, a, c, a2, c, c2, a2});
    }
    b.ground("world-stage-coast", p, nn, idx, {0.40f, 0.40f, 0.29f, 1});
    // the land and the sea floor around it on a 32 m grid, the tile's quads left out
    p.clear();
    nn.clear();
    idx.clear();
    constexpr std::uint32_t kSide = 2 * kGridHalf + 1;
    std::vector<float> h(std::size_t{kSide} * kSide);
    for (std::uint32_t z = 0; z < kSide; ++z)
        for (std::uint32_t x = 0; x < kSide; ++x)
            h[std::size_t{z} * kSide + x] = land_height(g, kGrid * static_cast<float>(static_cast<std::int32_t>(x) - kGridHalf), kGrid * static_cast<float>(static_cast<std::int32_t>(z) - kGridHalf), b.seed);
    for (std::uint32_t z = 0; z < kSide; ++z)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const auto at = [&](std::uint32_t xx, std::uint32_t zz) { return h[std::size_t{std::min(zz, kSide - 1)} * kSide + std::min(xx, kSide - 1)]; };
            const float dx = at(x + 1, z) - at(x > 0 ? x - 1 : 0, z), dz = at(x, z + 1) - at(x, z > 0 ? z - 1 : 0);
            const float len = std::sqrt(dx * dx + dz * dz + 4 * kGrid * kGrid);
            p.push_back({kGrid * static_cast<float>(static_cast<std::int32_t>(x) - kGridHalf), at(x, z), kGrid * static_cast<float>(static_cast<std::int32_t>(z) - kGridHalf)});
            nn.push_back({-dx / len, 2 * kGrid / len, -dz / len});
        }
    for (std::uint32_t z = 0; z + 1 < kSide; ++z)
        for (std::uint32_t x = 0; x + 1 < kSide; ++x) {
            const float cx = kGrid * (static_cast<float>(static_cast<std::int32_t>(x) - kGridHalf) + 0.5f), cz = kGrid * (static_cast<float>(static_cast<std::int32_t>(z) - kGridHalf) + 0.5f);
            if (std::fabs(cx - kTileX) < half && std::fabs(cz - kTileZ) < half) continue;
            const std::uint32_t a = z * kSide + x, c = a + kSide;
            idx.insert(idx.end(), {a, c, a + 1, a + 1, c, c + 1});
        }
    b.ground("world-stage-land", p, nn, idx, {0.30f, 0.35f, 0.22f, 1});
}

// a leaf card's texture: clusters of leaves on a clear ground, mipmapped keeping the alpha test's coverage
std::uint32_t leaf_texture(rn::Renderer& rnd) {
    constexpr const char* kKey = "world-stage/leaves";
    if (const std::uint32_t found = rnd.textures().find(kKey); found != 0) return found;
    constexpr std::uint32_t S = 256;
    assets::Image img;
    img.width = img.height = S;
    img.pixels.assign(std::size_t{S} * S * 4, 0);
    for (std::uint32_t i = 0; i < 420; ++i) {
        const float cx = 16 + 224 * hash01(i, 1, 7), cy = 16 + 224 * hash01(i, 2, 7);
        // leaves thin out towards the card's rim, so the silhouette is ragged
        const float rim = std::max(std::fabs(cx - 128), std::fabs(cy - 128)) / 112;
        if (hash01(i, 3, 7) < rim * rim) continue;
        const float r = 5 + 6 * hash01(i, 4, 7), shade = 0.6f + 0.4f * hash01(i, 5, 7);
        for (std::int32_t y = core::saturate_cast<std::int32_t>(cy - r); y <= core::saturate_cast<std::int32_t>(cy + r); ++y)
            for (std::int32_t x = core::saturate_cast<std::int32_t>(cx - r * 0.6f); x <= core::saturate_cast<std::int32_t>(cx + r * 0.6f); ++x) {
                if (x < 0 || y < 0 || x >= static_cast<std::int32_t>(S) || y >= static_cast<std::int32_t>(S)) continue;
                const float ex = (static_cast<float>(x) - cx) / (r * 0.6f), ey = (static_cast<float>(y) - cy) / r;
                if (ex * ex + ey * ey > 1) continue;
                std::uint8_t* px = &img.pixels[(static_cast<std::size_t>(y) * S + static_cast<std::size_t>(x)) * 4];
                px[0] = core::saturate_cast<std::uint8_t>(70 * shade);
                px[1] = core::saturate_cast<std::uint8_t>(118 * shade);
                px[2] = core::saturate_cast<std::uint8_t>(40 * shade);
                px[3] = 255;
            }
    }
    assets::MipSettings ms;
    ms.preserve_coverage = true;
    ms.alpha_cutoff = 0.5f;
    const std::vector<assets::Image> mips = [&] { const assets::MipBuildScope scope(assets::MipBuildCause::Water); return assets::build_mips(img, assets::TextureRole::Color, S, ms); }();
    return rnd.textures().add_mips(kKey, mips);
}

assets::MeshPrimitive card() {
    assets::MeshPrimitive p;
    p.name = "card";
    const float c[4][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
    for (const auto& v : c) {
        p.positions.push_back({v[0], v[1], 0});
        p.normals.push_back({0, 0, 1});
        p.uv0.push_back({v[0] + 0.5f, 0.5f - v[1]});
    }
    p.indices = {0, 1, 2, 0, 2, 3};
    return p;
}

void build_forest(Builder& b, const wk::WorldSpot& clearing, std::uint32_t& trees) {
    const std::uint32_t cube = b.primitive("world-stage/cube", rn::make_cube(1));
    const std::uint32_t sphere = b.primitive("world-stage/sphere", rn::make_sphere(1, 12, 8));
    const std::uint32_t quad = b.primitive("world-stage/card", card());
    const std::uint32_t bark = b.material("world-stage/bark", {0.23f, 0.17f, 0.12f, 1}, 0.05f, 0, false);
    const std::uint32_t crown = b.material("world-stage/crown", {0.11f, 0.19f, 0.08f, 1}, 0.05f, 0, false);
    const std::uint32_t leaves = b.material("world-stage/leaf-cards", {1, 1, 1, 1}, 0.1f, leaf_texture(b.rnd), true);
    for (std::uint32_t iz = 0; iz < 21; ++iz)
        for (std::uint32_t ix = 0; ix < 19; ++ix) {
            const float x = -440.0f + 14.0f * static_cast<float>(ix) + 8 * (hash01(ix, iz, b.seed) - 0.5f);
            const float z = -150.0f + 14.0f * static_cast<float>(iz) + 8 * (hash01(ix, iz, b.seed + 1) - 0.5f);
            const float cx = x - clearing.position.x, cz = z - clearing.position.z;
            if (cx * cx + cz * cz < 25) continue;
            const float trunk = 5 + 4 * hash01(ix, iz, b.seed + 2), girth = 0.35f + 0.2f * hash01(ix, iz, b.seed + 3), r = 2.8f + 1.6f * hash01(ix, iz, b.seed + 4);
            const float turn = 30 * hash01(ix, iz, b.seed + 5);
            const Vec3 centre{x, kGround + trunk + r * 0.7f, z};
            (void)b.put({x, kGround + trunk / 2, z}, {girth, trunk + r * 0.5f, girth}, {0, 0, 0, 1}, cube, bark, 1);
            (void)b.put(centre, {r, r * 1.15f, r}, {0, 0, 0, 1}, sphere, crown, 2);
            for (std::uint32_t k = 0; k < 4; ++k) (void)b.put(centre, {2.5f * r, 2.6f * r, 1}, yaw_pitch(45.0 * k + static_cast<double>(turn), 0), quad, leaves, 3);
            for (const float up : {-0.35f, 0.35f}) (void)b.put({x, centre.y + up * r, z}, {2.4f * r, 2.4f * r, 1}, yaw_pitch(static_cast<double>(turn) + (up > 0 ? 45.0 : 0.0), -90), quad, leaves, 4);
            ++trees;
        }
}

void build_arcade(Builder& b) {
    const std::uint32_t cube = b.primitive("world-stage/cube", rn::make_cube(1));
    const std::uint32_t stone = b.material("world-stage/stone", {0.58f, 0.55f, 0.50f, 1}, 0.2f, 0, false);
    (void)b.put({kArcade.x, kArcade.y + 4.6f, kArcade.z}, {24, 0.4f, 7}, {0, 0, 0, 1}, cube, stone, 5);
    for (std::int32_t k = 0; k <= 6; ++k)
        for (const float side : {-3.0f, 3.0f}) (void)b.put({kArcade.x - 11 + 22.0f * static_cast<float>(k) / 6.0f, kArcade.y + 2.2f, kArcade.z + side}, {0.5f, 4.4f, 0.5f}, {0, 0, 0, 1}, cube, stone, 6);
}

// the room: 8 x 3 x 6 m inside, a 3.2 x 1.5 m window in its north wall, 16 small warm lights under the ceiling
void build_room(Builder& b, std::uint32_t& lights) {
    const std::uint32_t cube = b.primitive("world-stage/cube", rn::make_cube(1));
    const std::uint32_t wall = b.material("world-stage/plaster", {0.35f, 0.34f, 0.32f, 1}, 0.1f, 0, false);
    const std::uint32_t floor = b.material("world-stage/floor", {0.30f, 0.22f, 0.15f, 1}, 0.3f, 0, false);
    const float x = kRoom.x, y = kRoom.y, z = kRoom.z;
    (void)b.put({x, y + 0.1f, z}, {8.4f, 0.2f, 6.4f}, {0, 0, 0, 1}, cube, floor, 7);
    (void)b.put({x, y + 3.3f, z}, {8.4f, 0.2f, 6.4f}, {0, 0, 0, 1}, cube, wall, 7);
    (void)b.put({x, y + 1.7f, z + 3.1f}, {8.4f, 3.0f, 0.2f}, {0, 0, 0, 1}, cube, wall, 7);
    for (const float side : {-4.1f, 4.1f}) (void)b.put({x + side, y + 1.7f, z}, {0.2f, 3.0f, 6.4f}, {0, 0, 0, 1}, cube, wall, 7);
    for (const float side : {-2.9f, 2.9f}) (void)b.put({x + side, y + 1.7f, z - 3.1f}, {2.6f, 3.0f, 0.2f}, {0, 0, 0, 1}, cube, wall, 7);
    (void)b.put({x, y + 0.65f, z - 3.1f}, {3.2f, 0.9f, 0.2f}, {0, 0, 0, 1}, cube, wall, 7);
    (void)b.put({x, y + 2.9f, z - 3.1f}, {3.2f, 0.6f, 0.2f}, {0, 0, 0, 1}, cube, wall, 7);
    for (std::int32_t i = 0; i < 16; ++i) {
        const ecs::Entity e = b.w.create<scene::Transform, rn::Light>();
        const Vec3 at{x - 3.0f + 2.0f * static_cast<float>(i % 4), y + 2.9f, z - 2.2f + 1.466f * static_cast<float>(i / 4)};
        b.w.get<scene::Transform>(e)->position = at;
        rn::Light& l = *b.w.get<rn::Light>(e);
        l.kind = rn::LightKind::Point;
        l.color = {1, 0.78f, 0.52f, 1};
        l.unit = rn::LightUnit::Candela;
        l.intensity = kLampCandela;
        l.range = 4;
        l.shadows = false;
        b.hash.u(8);
        b.hash.v3(at);
        ++b.entities;
        ++lights;
    }
}

bool build(rn::Renderer& rnd, ecs::World& w, std::uint64_t seed, wk::WorldStage& out, std::string& error) {
    CoastGround coast;
    if (!load_coast(coast, error)) return false;
    physics::link_physics_components();
    csg::link_csg_components();
    link_water_components();
    spline::link_spline_components();
    rn::link_renderer_components();
    scene::link_builtin_components();
    attach_renderer(rnd);
    out = {};
    out.meadow = {{-120, kGround + 1.7f, 250}, 0, 5};
    out.forest = {{-310, kGround + 1.7f, -10}, 0, -6};
    out.interior = {{kRoom.x, kRoom.y + 1.8f, kRoom.z + 2.5f}, 0, -2};
    out.lamp_candela = kLampCandela;
    Builder b{rnd, w, static_cast<std::uint32_t>(seed ^ (seed >> 32)), {}, 1000, 0, {}};
    b.hash.u(static_cast<std::uint32_t>(seed));
    build_ground(b, coast);
    const ecs::Entity sea = w.create<scene::Transform, Ocean>();
    w.get<scene::Transform>(sea)->position = {0, kSea, 0};
    b.hash.u(9);
    ++b.entities;
    build_canal_city(w);
    b.hash.u(10);
    build_forest(b, out.forest, out.trees);
    build_arcade(b);
    build_room(b, out.lights);
    csg::sync_render(rnd, w);
    spline::sync_render(rnd, w);
    scene::TransformSystem transforms;
    (void)transforms.update(w);
    out.hash = b.hash.h;
    out.codes = std::move(b.hash.codes);
    out.placements = std::move(b.hash.floats);
    out.entities = b.entities;
    const std::lock_guard<std::mutex> lock(g_owned_mutex);
    g_owned[&w] = std::move(b.owned);
    return true;
}

void release(rn::Renderer& rnd, ecs::World& w) {
    Owned owned;
    {
        const std::lock_guard<std::mutex> lock(g_owned_mutex);
        const auto it = g_owned.find(&w);
        if (it != g_owned.end()) { owned = std::move(it->second); g_owned.erase(it); }
    }
    for (const std::uint64_t m : owned.meshes) (void)rnd.destroy_mesh(m);
    for (const std::uint64_t m : owned.materials) (void)rnd.destroy_material(m);
    physics::release(w);
    csg::release(w);
    spline::release(w);
}

void detach(rn::Renderer& rnd) { detach_renderer(rnd); }

std::mutex g_census_mutex;
std::unordered_map<const rn::Renderer*, std::unique_ptr<ecs::World>> g_census_worlds;

// the census world of a renderer, released with its stage's meshes and materials
void release_census(rn::Renderer& rnd) {
    std::unique_ptr<ecs::World> w;
    {
        const std::lock_guard<std::mutex> lock(g_census_mutex);
        const auto it = g_census_worlds.find(&rnd);
        if (it == g_census_worlds.end()) return;
        w = std::move(it->second);
        g_census_worlds.erase(it);
    }
    release(rnd, *w);
}

constexpr const char* kStageInput = "water/stage.txt";

// Ask the census for the same materials the view builds.
void census(rn::Renderer& rnd) {
    if (!platform::exists(platform::join(platform::loose_data_path(), kStageInput))) return;
    release_census(rnd);
    auto w = std::make_unique<ecs::World>();
    wk::WorldStage ws;
    std::string error;
    if (!build(rnd, *w, 1, ws, error)) { core::emit(core::Severity::Error, "water", "census: the world stage did not build: " + error); return; }
    const std::lock_guard<std::mutex> lock(g_census_mutex);
    g_census_worlds[&rnd] = std::move(w);
}

void census_extension(rn::Renderer& rnd, bool attach) {
    if (!attach) release_census(rnd);
}

[[maybe_unused]] const bool g_census = (rn::register_renderer_extension(&census_extension), rn::register_shader_census(&census), true);

}  // namespace

void link_world_stage() noexcept { weather::register_world_stage(weather::WorldStageHooks{&build, &release, &detach}); }

namespace {
bool place_world(renderer::Renderer& rnd, ecs::World& world, const std::string& view, std::string& error) {
    std::string parts[3] = {"horizon", "overcast", "noon"};
    std::size_t at = 0;
    for (std::size_t k = 0; k < 3 && at <= view.size(); ++k) {
        const std::size_t colon = view.find(':', at);
        parts[k] = view.substr(at, colon == std::string::npos ? std::string::npos : colon - at);
        at = colon == std::string::npos ? view.size() + 1 : colon + 1;
    }
    weather::CaptureCamera camera{};
    weather::CaptureTime time;
    std::size_t which = 5;
    for (std::size_t i = 0; i < 5; ++i) if (parts[1] == weather::capture_weather_name(static_cast<weather::CaptureWeather>(i))) which = i;
    if (!weather::capture_camera_from(parts[0], camera) || which == 5 || !weather::capture_time_from(parts[2], time)) {
        error = "--world-stage takes <camera>[:<weather>[:<time>]]: the cameras of `jage-dev weather capture`, clear, scattered, overcast, rain or storm, noon, low, night or an hour";
        return false;
    }
    const auto weather_kind = static_cast<weather::CaptureWeather>(which);
    const weather::WeatherPreset preset = weather_kind == weather::CaptureWeather::Overcast ? weather::WeatherPreset::Overcast : weather_kind == weather::CaptureWeather::Rain ? weather::WeatherPreset::Rain
                                          : weather_kind == weather::CaptureWeather::Storm ? weather::WeatherPreset::Storm : weather::WeatherPreset::Clear;
    water::link_world_stage();
    weather::StageEntities st;
    weather::WorldStage ws;
    if (!weather::build_world_stage(rnd, world, 1, time.hours, preset, weather::CloudTier::Auto, st, ws, error)) return false;
    weather::prepare_capture(rnd, world, st, weather_kind, time, true);
    weather::expose_stage(world, st, weather::CaptureExposure::Auto);
    if (!weather::place_camera(world, st, &ws, camera, weather::kKeepAngle, weather::kKeepAngle, 0)) { error = "--world-stage: the view did not stand"; return false; }
    core::emit(core::Severity::Info, "player", "world stage " + view + ": " + std::to_string(ws.entities) + " entities, hash " + shaders::key_hex(ws.hash));
    return true;
}
}  // namespace

JAGE_REGISTER(renderer::preview_views, renderer::PreviewView{"world", kStageInput, &place_world});
JAGE_REGISTER(core::command_parts, core::CommandPart{"play", "--world-stage", "<camera[:weather[:time]]>", nullptr, {.values = "world-stage"}});
}  // namespace jage::water
