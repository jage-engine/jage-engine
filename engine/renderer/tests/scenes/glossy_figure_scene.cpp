// The glossy figure of the specular anti-aliasing: its body in code, its maps, its measure.
// source: own, manual 15 "Specular anti-aliasing"
#include "glossy_figure_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>

#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/aa_flight.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {
constexpr float kDistance = 6.0f, kPi = 3.14159265f, kEye = 0.95f, kSunPitch = -38, kSunYaw = 50;
constexpr double kPixelsPerMetre = 1080.0 / (2.0 * 6.0 * 0.36397023);  // 1080 lines at 40 degrees, six metres away
constexpr std::uint32_t kSheet = 1024;
constexpr std::uint64_t kBodyMesh = 3913100, kBodyMaterial = 3913101, kBoardMesh = 3913102, kBoardMaterial = 3913103;
constexpr float kBackground[3] = {0.35f, 0.45f, 0.50f};
constexpr double kDot = 30.0;
constexpr std::uint32_t kFine = 4;  // the truth's lines per line, each with 2 x 2 offsets
constexpr double kSamples = 4.0 * kFine * kFine;

struct V3 { float x = 0, y = 0, z = 0; };
V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 scaled(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 unit(V3 a) { const float l = std::sqrt(dot(a, a)); return l > 0 ? scaled(a, 1.0f / l) : V3{0, 1, 0}; }

// An island of the texture sheet, in texels.
struct Island { float x0, y0, x1, y1; };
constexpr Island kSuit{0, 0, 512, 1024}, kPlate{512, 0, 768, 512}, kMetal{768, 0, 1024, 512}, kLeather{512, 512, 1024, 1024};
constexpr float kPadding = 4;

struct Body {
    assets::MeshPrimitive mesh;
    std::uint32_t vertex(V3 p, V3 n, V3 along_u, V3 along_v, float u, float v, const Island& in) {
        const V3 t = unit(sub(along_u, scaled(n, dot(along_u, n))));
        // the sheet's v runs down the image, the bitangent up
        const float w = dot(cross(n, t), along_v) <= 0 ? 1.0f : -1.0f;
        mesh.positions.push_back({p.x, p.y, p.z});
        mesh.normals.push_back({n.x, n.y, n.z});
        mesh.tangents.push_back({t.x, t.y, t.z, w});
        const float side = static_cast<float>(kSheet);
        mesh.uv0.push_back({(in.x0 + kPadding + u * (in.x1 - in.x0 - 2 * kPadding)) / side, (in.y0 + kPadding + v * (in.y1 - in.y0 - 2 * kPadding)) / side});
        return static_cast<std::uint32_t>(mesh.positions.size() - 1);
    }
    void quad(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) { for (const std::uint32_t i : {a, b, c, a, c, d}) mesh.indices.push_back(i); }
    assets::MeshPrimitive finished() {
        mesh.name = "glossy-figure";
        mesh.bounds_min = {-0.5f, 0, -0.2f};
        mesh.bounds_max = {0.5f, 1.85f, 0.2f};
        mesh.colors.assign(mesh.positions.size(), {1, 1, 1, 1});
        const std::uint16_t joints[4] = {0, 0, 0, 0};
        const float weights[4] = {1, 0, 0, 0};
        for (std::size_t i = 0; i < mesh.positions.size(); ++i) { mesh.joints.insert(mesh.joints.end(), joints, joints + 4); mesh.weights.insert(mesh.weights.end(), weights, weights + 4); }
        return std::move(mesh);
    }

    struct Ring { V3 centre; float rx, rz; };
    // a tube round the y axis, smooth about it and along it, its texture seam in front; `v0` to `v1` of the island
    void tube(std::span<const Ring> rings, std::uint32_t segments, const Island& in, float v0, float v1, bool closed) {
        const std::uint32_t base = static_cast<std::uint32_t>(mesh.positions.size()), wide = segments + 1;
        for (std::size_t k = 0; k < rings.size(); ++k) {
            const Ring &ring = rings[k], &under = rings[k == 0 ? 0 : k - 1], &over = rings[std::min(k + 1, rings.size() - 1)];
            for (std::uint32_t s = 0; s <= segments; ++s) {
                const float a = 2 * kPi * static_cast<float>(s) / static_cast<float>(segments) - 0.5f * kPi, c = std::cos(a), z = -std::sin(a);
                const V3 p = add(ring.centre, {ring.rx * c, 0, ring.rz * z}), round = {-ring.rx * std::sin(a), 0, -ring.rz * std::cos(a)};
                const V3 up = sub(add(over.centre, {over.rx * c, 0, over.rz * z}), add(under.centre, {under.rx * c, 0, under.rz * z}));
                (void)vertex(p, unit(cross(round, up)), round, scaled(up, -1), static_cast<float>(s) / static_cast<float>(segments),
                             v1 + (v0 - v1) * static_cast<float>(k) / static_cast<float>(rings.size() - 1), in);
            }
        }
        for (std::uint32_t k = 0; k + 1 < rings.size(); ++k)
            for (std::uint32_t s = 0; s < segments; ++s) quad(base + k * wide + s, base + k * wide + s + 1, base + (k + 1) * wide + s + 1, base + (k + 1) * wide + s);
        if (!closed) return;
        for (const bool top : {false, true}) {
            const Ring& ring = top ? rings.back() : rings.front();
            const V3 n = {0, top ? 1.0f : -1.0f, 0};
            const std::uint32_t middle = vertex(ring.centre, n, {1, 0, 0}, {0, 0, 1}, 0.5f, v0, in);
            for (std::uint32_t s = 0; s <= segments; ++s) {
                const float a = 2 * kPi * static_cast<float>(s) / static_cast<float>(segments) - 0.5f * kPi;
                (void)vertex(add(ring.centre, {ring.rx * std::cos(a), 0, -ring.rz * std::sin(a)}), n, {1, 0, 0}, {0, 0, 1}, 0.5f + 0.02f * std::cos(a), v0, in);
            }
            for (std::uint32_t s = 0; s < segments; ++s)
                for (const std::uint32_t i : {middle, middle + 1 + (top ? s : s + 1), middle + 1 + (top ? s + 1 : s)}) mesh.indices.push_back(i);
        }
    }
    // a box turned about y, its corners' normals drawn `soft` towards the diagonal as a modelled bevel's are
    void box(V3 centre, V3 size, float turn_degrees, float soft, const Island& in) {
        const float a = turn_degrees * kPi / 180, ca = std::cos(a), sa = std::sin(a);
        const auto turned = [&](V3 p) { return V3{ca * p.x + sa * p.z, p.y, -sa * p.x + ca * p.z}; };
        for (const V3 n : {V3{1, 0, 0}, V3{-1, 0, 0}, V3{0, 1, 0}, V3{0, -1, 0}, V3{0, 0, 1}, V3{0, 0, -1}}) {
            const V3 u = std::fabs(n.y) > 0.5f ? V3{1, 0, 0} : V3{n.z, 0, -n.x}, v = cross(n, u);
            std::uint32_t at[4];
            for (int i = 0; i < 4; ++i) {
                const float su = (i == 1 || i == 2) ? 1.0f : -1.0f, sv = i >= 2 ? 1.0f : -1.0f;
                const V3 corner = add(n, add(scaled(u, su), scaled(v, sv)));
                const V3 p = {corner.x * size.x * 0.5f, corner.y * size.y * 0.5f, corner.z * size.z * 0.5f};
                const bool face = std::fabs(n.z) > 0.5f;  // the thin sides show the island's rim
                at[i] = vertex(add(centre, turned(p)), unit(turned(add(scaled(n, 1 - soft), scaled(unit(corner), soft)))), turned(u), turned(scaled(v, -1)),
                               face ? su * 0.5f + 0.5f : 0.03f + 0.02f * su, face ? 0.5f - sv * 0.5f : 0.5f - 0.4f * sv, in);
            }
            quad(at[0], at[1], at[2], at[3]);
        }
    }
};

assets::MeshPrimitive body_mesh() {
    Body b;
    const auto limb = [&](V3 low, V3 high, float r_low, float r_high, std::uint32_t segments, const Island& in, float v0, float v1) {
        std::vector<Body::Ring> rings;
        for (int k = 0; k <= 10; ++k) {
            const float t = static_cast<float>(k) / 10, bulge = 1.0f + 0.12f * std::sin(kPi * 2 * t);
            const float radius = (r_low + (r_high - r_low) * t) * bulge;
            rings.push_back({add(low, scaled(sub(high, low), t)), radius, radius});
        }
        b.tube(rings, segments, in, v0, v1, true);
    };
    const auto band = [&](V3 low, float radius, float height, const Island& in, std::uint32_t segments, float flat = 1.0f) {
        const float at[6][2] = {{0, 0}, {0.001f, 0.004f}, {0.003f, 0.007f}, {height - 0.003f, 0.007f}, {height - 0.001f, 0.004f}, {height, 0}};
        std::vector<Body::Ring> rings;
        for (const auto& [up, out] : at) rings.push_back({add(low, {0, up, 0}), radius + out, (radius + out) * flat});
        b.tube(rings, segments, in, 0.30f, 0.42f, false);
    };
    const Body::Ring torso[] = {{{0, 0.92f, 0}, 0.165f, 0.115f}, {{0, 1.00f, 0}, 0.150f, 0.105f}, {{0, 1.08f, 0}, 0.142f, 0.100f}, {{0, 1.18f, 0}, 0.155f, 0.110f}, {{0, 1.28f, 0}, 0.180f, 0.122f},
                                {{0, 1.37f, 0}, 0.195f, 0.120f}, {{0, 1.44f, 0}, 0.180f, 0.100f}, {{0, 1.49f, 0}, 0.110f, 0.075f}, {{0, 1.52f, 0}, 0.062f, 0.060f}};
    b.tube(torso, 28, kSuit, 0.0f, 0.55f, true);
    const Body::Ring head[] = {{{0, 1.50f, 0}, 0.050f, 0.050f}, {{0, 1.56f, 0}, 0.060f, 0.065f}, {{0, 1.63f, 0}, 0.078f, 0.092f}, {{0, 1.70f, 0}, 0.080f, 0.098f}, {{0, 1.77f, 0}, 0.055f, 0.070f}, {{0, 1.80f, 0}, 0.010f, 0.012f}};
    b.tube(head, 20, kLeather, 0.0f, 0.3f, true);
    for (const float side : {-1.0f, 1.0f}) {
        limb({side * 0.30f, 0.80f, 0.02f}, {side * 0.215f, 1.42f, 0}, 0.036f, 0.056f, 16, kSuit, 0.0f, 0.62f);
        limb({side * 0.115f, 0.06f, 0}, {side * 0.090f, 0.94f, 0}, 0.050f, 0.086f, 18, kSuit, 0.0f, 0.88f);
        // bands with rounded rims of 3 mm, less than a pixel at six metres, and boots
        band({side * 0.270f, 1.005f, 0.013f}, 0.050f, 0.030f, kLeather, 16);
        band({side * 0.233f, 1.235f, 0.005f}, 0.054f, 0.014f, kMetal, 16);
        const Body::Ring boot[] = {{{side * 0.116f, 0.02f, 0}, 0.062f, 0.075f}, {{side * 0.112f, 0.16f, 0}, 0.066f, 0.066f}, {{side * 0.108f, 0.30f, 0}, 0.074f, 0.074f}};
        b.tube(boot, 18, kLeather, 0.5f, 0.9f, true);
        b.box({side * 0.262f, 1.30f, 0.045f}, {0.050f, 0.16f, 0.012f}, side * 38, 0.30f, kPlate);
        b.box({side * 0.205f, 1.455f, 0.030f}, {0.095f, 0.055f, 0.070f}, side * 15, 0.45f, kPlate);
        b.box({side * 0.300f, 0.90f, 0.062f}, {0.036f, 0.13f, 0.009f}, side * 24, 0.30f, kPlate);
        b.box({side * 0.150f, 0.66f, 0.075f}, {0.050f, 0.20f, 0.010f}, side * 42, 0.30f, kPlate);
        b.box({side * 0.070f, 1.06f, 0.104f}, {0.075f, 0.105f, 0.014f}, side * 20, 0.35f, kPlate);
        b.box({side * 0.100f, 0.955f, 0.120f}, {0.050f, 0.048f, 0.030f}, side * 18, 0.10f, kLeather);
    }
    band({0, 0.930f, 0}, 0.160f, 0.045f, kLeather, 28, 0.72f);
    band({0, 1.500f, 0}, 0.066f, 0.012f, kMetal, 20);
    b.box({0, 1.31f, 0.128f}, {0.150f, 0.170f, 0.012f}, 0, 0.30f, kPlate);
    for (int k = 0; k < 4; ++k) b.box({0, 1.015f + 0.045f * static_cast<float>(k), 0.108f + 0.004f * static_cast<float>(k)}, {0.026f, 0.030f, 0.008f}, 0, 0, kMetal);
    for (const float x : {-0.052f, 0.052f}) for (const float y : {1.255f, 1.365f}) b.box({x, y, 0.137f}, {0.012f, 0.012f, 0.006f}, 0, 0, kMetal);
    return b.finished();
}

V3 turned_about(V3 p, V3 axis, float degrees) {
    const float a = degrees * kPi / 180;
    return add(add(scaled(p, std::cos(a)), scaled(cross(axis, p), std::sin(a))), scaled(axis, dot(axis, p) * (1 - std::cos(a))));
}

// The way to the sun, and the normal that mirrors it from a place into the camera.
V3 to_sun() {
    const float pitch = kSunPitch * kPi / 180, yaw = kSunYaw * kPi / 180;
    return {std::sin(yaw) * std::cos(pitch), -std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
}
V3 mirror_normal(V3 at) { return unit(add(to_sun(), unit({-at.x, kEye - at.y, kDistance - at.z}))); }

// Leaning folds two to three pixels wide on a plain stretch of the sheet: the normal turns by 90 degrees across each and ends 6 to 12 degrees short of the sun's mirror direction.
assets::MeshPrimitive fold_mesh() {
    Body b;
    for (int k = 0; k < 24; ++k) {
        const float wide = (2.0f + 0.5f * static_cast<float>(k % 3)) / static_cast<float>(kPixelsPerMetre), lean = (k % 2 == 0 ? 1.0f : -1.0f) * (2.0f + static_cast<float>(k % 5));
        const V3 low = {-0.40f + 0.07f * static_cast<float>(k % 12), k < 12 ? 0.25f : 1.05f, 0}, axis = turned_about({0, 1, 0}, {0, 0, 1}, lean), aside = cross(axis, {0, 0, 1});
        std::uint32_t at[4];
        for (int i = 0; i < 4; ++i) {
            const bool right = i == 1 || i == 2;
            const V3 p = add(add(low, scaled(axis, i >= 2 ? 0.6f : 0.0f)), scaled(aside, right ? wide : 0.0f));
            at[i] = b.vertex(p, turned_about(mirror_normal(p), axis, -(6.0f + 2.0f * static_cast<float>(k % 4)) - (right ? 0.0f : 90.0f)), aside, scaled(axis, -1), 0.5f, 0.5f, kPlate);
        }
        b.quad(at[0], at[1], at[2], at[3]);
    }
    return b.finished();
}

int island_of(std::uint32_t x, std::uint32_t y) {
    const auto in = [&](const Island& i) { return static_cast<float>(x) >= i.x0 && static_cast<float>(x) < i.x1 && static_cast<float>(y) >= i.y0 && static_cast<float>(y) < i.y1; };
    return in(kSuit) ? 0 : in(kPlate) ? 1 : in(kMetal) ? 2 : 3;
}

// The surface's height in texels: a knit with raised trims and seams, plates with a rim, a groove and four bolts, brushed metal with a rim, grained leather.
double height_at(double x, double y) {
    const double cx = std::clamp(x, 0.0, static_cast<double>(kSheet - 1)), cy = std::clamp(y, 0.0, static_cast<double>(kSheet - 1));
    const auto wave = [](double v, double period) { return std::sin(2 * 3.14159265358979 * v / period); };
    // `high` above the ground within `half` of its middle, down to it over two texels
    const auto ridge = [](double d, double half, double high) { return high * std::clamp((half + 2 - d) / 2, 0.0, 1.0); };
    const auto rim = [&](const Island& i) { return std::min({cx - static_cast<double>(i.x0), static_cast<double>(i.x1) - cx, cy - static_cast<double>(i.y0), static_cast<double>(i.y1) - cy}); };
    switch (island_of(static_cast<std::uint32_t>(cx), static_cast<std::uint32_t>(cy))) {
        case 0: return 0.55 * wave(cx + 2 * wave(cy, 32), 8) * wave(cy, 8) + ridge(std::fabs(std::fmod(cy, 128.0) - 64.0), 4, 2.5) - ridge(std::fabs(std::fmod(cx, 128.0) - 64.0), 1, 2.0);
        case 1: {
            double h = ridge(std::fabs(rim(kPlate) - 12.0), 3, 3.0) - ridge(std::fabs(cx - 700.0), 2, 3.0);
            for (const double bx : {560.0, 720.0}) for (const double by : {60.0, 452.0}) h += ridge(std::fabs(std::hypot(cx - bx, cy - by) - 11.0), 2, 3.0);
            return h;
        }
        case 2: return 0.12 * wave(cy, 5) + 0.10 * wave(cy + 0.3 * cx, 11) + ridge(std::fabs(rim(kMetal) - 14.0), 4, 3.0);
        default: return 0.30 * wave(cx + 3 * wave(cy, 23), 13) * wave(cy + 2 * wave(cx, 19), 11) + ridge(std::fabs(std::fmod(cy, 96.0) - 48.0), 3, 2.5);
    }
}

assets::Image sheet(assets::TextureRole role) {
    assets::Image img;
    img.width = img.height = kSheet;
    img.format = assets::PixelFormat::RGBA8;
    img.srgb = role == assets::TextureRole::Color;
    img.pixels.resize(static_cast<std::size_t>(kSheet) * kSheet * 4);
    constexpr std::uint8_t kColour[4][3] = {{42, 44, 52}, {158, 160, 156}, {186, 186, 190}, {36, 34, 34}};
    constexpr std::uint8_t kMask[4][2] = {{70, 176}, {0, 205}, {255, 222}, {0, 190}};  // metal, smoothness
    for (std::uint32_t y = 0; y < kSheet; ++y)
        for (std::uint32_t x = 0; x < kSheet; ++x) {
            std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * kSheet + x) * 4];
            const int i = island_of(x, y);
            if (role == assets::TextureRole::Color) { p[0] = kColour[i][0]; p[1] = kColour[i][1]; p[2] = kColour[i][2]; p[3] = 255; }
            else if (role == assets::TextureRole::Normal) {
                const double dx = height_at(x + 1.0, y) - height_at(x - 1.0, y), dy = height_at(x, y + 1.0) - height_at(x, y - 1.0);
                const V3 n = unit({static_cast<float>(-dx * 0.5), static_cast<float>(dy * 0.5), 1});
                p[0] = static_cast<std::uint8_t>(n.x * 127.5f + 128.0f); p[1] = static_cast<std::uint8_t>(n.y * 127.5f + 128.0f); p[2] = static_cast<std::uint8_t>(n.z * 127.5f + 127.5f); p[3] = 255;
            } else { p[0] = kMask[i][0]; p[1] = 255; p[2] = 0; p[3] = kMask[i][1]; }
        }
    return img;
}
constexpr assets::TextureRole kRole[3] = {assets::TextureRole::Color, assets::TextureRole::Normal, assets::TextureRole::Mask};
constexpr const char* kSheetName[3] = {"glossy-figure/colour", "glossy-figure/normal", "glossy-figure/mask"};

assets::SamplerSettings trilinear() {
    assets::SamplerSettings s;
    s.filter = assets::TextureFilter::Trilinear;
    return s;
}

// The Lit material's maps in a Lit shader graph.
std::uint32_t graph_material(Renderer& renderer, std::string& error) {
    namespace sg = shadergraph;
    using core::json::Value;
    const auto setting = [](std::initializer_list<std::pair<const char*, const char*>> list) {
        core::json::Object o;
        for (const auto& [k, v] : list) o.emplace_back(std::string(k), Value(std::string(v)));
        return Value(std::move(o));
    };
    sg::Graph g = sg::new_graph("glossy-figure", sg::TargetMaterial::Lit);
    std::string samples[3];
    constexpr const char* kReference[3] = {"_BaseTex", "_NormalTex", "_MaskTex"};
    for (int i = 0; i < 3; ++i) {
        std::string property, node;
        if (!sg::add_property(g, "texture2d", kReference[i], kReference[i], property, error) || !sg::add_node(g, "Property", 0, 0, setting({{"property", property.c_str()}}), node, error) ||
            !sg::add_node(g, "SampleTexture2D", 0, 0, i == 1 ? setting({{"type", "normal"}}) : setting({}), samples[i], error) || !sg::connect(g, node, 0, samples[i], 1, error))
            return 0;
    }
    const auto wire = [&](std::string_view descriptor, int sample, int port) {
        std::string id;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == descriptor) id = b;
        return (!id.empty() || sg::add_block(g, descriptor, id, error)) && sg::connect(g, samples[sample], port, id, 0, error);
    };
    if (!wire("SurfaceDescription.BaseColor", 0, 0) || !wire("SurfaceDescription.NormalTS", 1, 0) || !wire("SurfaceDescription.Metallic", 2, 4) || !wire("SurfaceDescription.Smoothness", 2, 7)) return 0;
    Value m = sg::default_material(g, "glossy-figure/graph", "glossy-figure/graph");
    m.set("textures", setting({{kReference[0], kSheetName[0]}, {kReference[1], kSheetName[1]}, {kReference[2], kSheetName[2]}}));
    std::vector<std::string> issues;
    const std::uint32_t index = add_graph_material(renderer.materials(), renderer.textures(), "glossy-figure/graph", g, "glossy-figure/graph", m, {}, sg::GenerateOptions{}, issues);  // the maps are in the store
    if (!issues.empty()) { error = issues.front(); return 0; }
    return index;
}

double level(double linear) { return std::clamp(aa_level(std::clamp(linear, 0.0, 1.0)), 0.0, 255.0); }
double luminance(const std::vector<double>& v, std::size_t i, bool shown) {
    const auto c = [&](std::size_t k) { return shown ? std::clamp(v[i * 3 + k], 0.0, 1.0) : v[i * 3 + k]; };
    return 0.2126 * c(0) + 0.7152 * c(1) + 0.0722 * c(2);
}
std::vector<double> colour_of(const std::vector<float>& px) {
    std::vector<double> out(px.size() / 4 * 3);
    for (std::size_t i = 0; i < px.size() / 4; ++i) for (std::size_t c = 0; c < 3; ++c) out[i * 3 + c] = static_cast<double>(px[i * 4 + c]);
    return out;
}

// The pixels that stand kDot levels over both neighbours along x or along y, and over `truth` where one is given.
std::uint64_t dots_of(const std::vector<double>& frame, const std::vector<double>* truth, const std::vector<std::uint8_t>& body, std::uint32_t w, std::uint32_t h) {
    const auto at = [&](std::size_t i) { return level(luminance(frame, i, true)); };
    std::uint64_t n = 0;
    for (std::uint32_t y = 1; y + 1 < h; ++y)
        for (std::uint32_t x = 1; x + 1 < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            if (body[i] == 0) continue;
            const double v = at(i);
            if (v - std::max(at(i - 1), at(i + 1)) <= kDot && v - std::max(at(i - w), at(i + w)) <= kDot) continue;
            if (truth == nullptr || v - level(luminance(*truth, i, true)) > kDot) ++n;
        }
    return n;
}

bool write_png(const std::string& directory, const std::string& name, const std::vector<double>& colour, std::uint32_t w, std::uint32_t h, std::string& error) {
    if (directory.empty()) return true;
    assets::Image img;
    img.width = w; img.height = h; img.channels = 4;
    img.pixels.assign(static_cast<std::size_t>(w) * h * 4, 255);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) for (std::size_t c = 0; c < 3; ++c) img.pixels[i * 4 + c] = static_cast<std::uint8_t>(level(colour[i * 3 + c]) + 0.5);
    std::string file = name;
    for (char& c : file) if (c == ':' || c == '=' || c == '+') c = '_';
    const std::string path = platform::join(directory, file + ".png");
    if (platform::create_directories(directory) && platform::write_file(path, assets::encode_png(img))) return true;
    error = "cannot write " + path;
    return false;
}
}  // namespace

bool build_glossy_figure(Renderer& renderer, ecs::World& world, GlossyWear wear, bool folds, std::uint32_t width, std::uint32_t height, GlossyFigure& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    (void)width;
    const assets::MeshPrimitive figure = folds ? fold_mesh() : body_mesh();
    const std::uint32_t mesh = renderer.meshes().add_primitive("glossy-figure/body", figure), board = renderer.meshes().add_primitive("glossy-figure/board", make_cube(1));
    if (mesh == 0 || board == 0) { error = "the glossy figure's meshes did not upload"; return false; }
    renderer.bind_mesh(kBodyMesh, mesh);
    renderer.bind_mesh(kBoardMesh, board);
    if (wear == GlossyWear::Skinned) {
        assets::MeshBlob blob;
        assets::LodLevel lod;
        lod.mesh = figure;
        blob.lods.push_back(std::move(lod));
        const assets::Mat4 inverse_bind[1] = {};
        if (!renderer.bind_skin(kBodyMesh, blob, inverse_bind)) { error = "the glossy figure's skin did not bind"; return false; }
        renderer.set_pose_source([](const ecs::World&, ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
            for (Mat4& b : bones) b = Mat4::identity();
            return !bones.empty();
        });
    }
    std::uint32_t body = 0, maps[3];
    for (int i = 0; i < 3; ++i) {
        maps[i] = renderer.textures().add_mips(kSheetName[i], assets::build_mips(sheet(kRole[i]), kRole[i], 0));
        renderer.textures().set_sampler_settings(kSheetName[i], trilinear());
    }
    if (wear == GlossyWear::Graph) body = graph_material(renderer, error);
    else {
        GpuMaterial m;
        m.sampler = renderer.textures().material_sampler(trilinear());
        m.base_map = maps[0]; m.bump_map = maps[1]; m.metallic_gloss_map = maps[2];
        m.metallic = 1; m.smoothness = 1;
        body = renderer.materials().add("glossy-figure/lit", m, "Lit", false, false);
    }
    if (body == 0) { if (error.empty()) error = "the glossy figure's material did not build"; return false; }
    renderer.bind_material(kBodyMaterial, body);
    GpuMaterial flat;
    flat.sampler = renderer.textures().sampler();
    flat.base_color[0] = flat.base_color[1] = flat.base_color[2] = 0.03f;
    flat.smoothness = 0.8f;
    renderer.bind_material(kBoardMaterial, renderer.materials().add("glossy-figure/board", flat, "Lit", false, false));

    const auto place = [&](const schema::Vec3& at, std::initializer_list<ecs::TypeId> more) {
        std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
        types.insert(types.end(), more.begin(), more.end());
        const ecs::Entity e = world.create(types);
        world.get<scene::Transform>(e)->position = at;
        return e;
    };
    out = GlossyFigure{};
    out.folds = folds;
    out.sun = place({}, {ecs::type_id<Light>()});
    const schema::Quat towards = quat_from_euler_degrees(kSunPitch, kSunYaw, 0);
    world.get<scene::Transform>(out.sun)->rotation = towards;
    Light* sun = world.get<Light>(out.sun);
    sun->kind = LightKind::Directional; sun->shadows = false;
    set_reference_intensity(*sun, 3.0f);
    Environment* env = world.get<Environment>(place({}, {ecs::type_id<Environment>()}));
    constexpr std::uint64_t kSky = 3913104;
    renderer.bind_skybox(kSky, default_sky());
    env->skybox.id = kSky;
    env->sun.id = out.sun.id();
    env->fog = false;
    out.camera = place({0, kEye, kDistance}, {ecs::type_id<Camera>()});
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = static_cast<float>(2.0 * std::atan(0.5 * static_cast<double>(height) / (kPixelsPerMetre * static_cast<double>(kDistance))) * 180.0 / 3.14159265358979);
    cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = 4; cam->main = true;
    cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {kBackground[0], kBackground[1], kBackground[2], 1};
    cam->post_processing = false;
    cam->exposure_mode = ExposureMode::Fixed;
    const auto drawn = [&](const schema::Vec3& at, std::uint64_t mesh_id, std::uint64_t material_id, bool skinned) {
        const ecs::Entity e = skinned ? place(at, {ecs::type_id<MeshRenderer>(), ecs::type_id<SkinnedMesh>()}) : place(at, {ecs::type_id<MeshRenderer>()});
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = mesh_id; mr->material.id = material_id;
        return e;
    };
    out.body = drawn({0, 0, 0}, kBodyMesh, kBodyMaterial, wear == GlossyWear::Skinned);
    // the board's normal lies halfway between the sun and the eye
    const schema::Vec3 at = {0.66f, 1.0f, 0};
    out.board = drawn(at, kBoardMesh, kBoardMaterial, false);
    const V3 half = mirror_normal({at.x, at.y, at.z});
    scene::Transform* t = world.get<scene::Transform>(out.board);
    t->rotation = quat_from_euler_degrees(-std::asin(half.y) * 180 / kPi, std::atan2(half.x, half.z) * 180 / kPi, 0);
    t->scale = {0.36f, 0.36f, 0.02f};
    world.advance_tick();
    return true;
}

void step_glossy_figure(ecs::World& world, const GlossyFigure& scene, std::uint32_t pose) {
    scene::Transform* t = world.get<scene::Transform>(scene.body);
    t->rotation = quat_from_euler_degrees(0, scene.folds ? 0.0f : -16.0f + 7.0f * static_cast<float>(pose), 0);
    t->position = {static_cast<float>(0.37 * static_cast<double>(pose) / kPixelsPerMetre), static_cast<float>(0.21 * static_cast<double>(pose) / kPixelsPerMetre), 0};
    world.advance_tick();
}

bool measure_glossy_figure(r::Device& device, const GlossyFigureRun& run, std::vector<GlossyFigureRow>& rows, double& truth_dots, std::string& error) {
    const std::uint32_t w = run.width, h = run.height;
    const std::size_t pixels = static_cast<std::size_t>(w) * h;
    RenderSettings plain = aa_scene_settings(w, h);
    plain.post = false; plain.post_effects = false;
    plain.anisotropic_filtering = assets::AnisotropicFiltering::ForceEnable;
    std::vector<RenderSettings> settings;
    rows.clear();
    for (const std::string& name : run.choices) {
        std::string base = name;
        RenderSettings s = plain;
        for (bool more = true; more;) {
            more = false;
            for (const std::string_view with : {"+specular", "+quads"})
                if (base.ends_with(with)) { base.resize(base.size() - with.size()); more = true; if (with == "+specular") s.specular_aa = true; else s.metal_quad_guard = false; }
        }
        AaFlightMethod m;
        if (!parse_aa_flight_method(base, m, error)) return false;
        const RenderSettings& c = m.settings;
        s.msaa = c.msaa; s.aa_method = c.aa_method; s.aa_temporal_quality = c.aa_temporal_quality; s.aa_sharpness = c.aa_sharpness; s.mip_bias = c.mip_bias;
        s.render_scale = c.render_scale; s.render_scale_filter = c.render_scale_filter; s.upscaler = c.upscaler; s.upscaler_mode = c.upscaler_mode;
        settings.push_back(s);
        rows.emplace_back().choice = name;
    }
    std::vector<std::vector<double>> light(run.poses), shown(run.poses);
    std::vector<std::vector<std::uint8_t>> body(run.poses);
    const std::uint32_t board_from = static_cast<std::uint32_t>(0.5 * static_cast<double>(w) + 0.44 * kPixelsPerMetre);
    std::vector<float> px;
    truth_dots = 0;
    {
        Renderer renderer(device);
        ecs::World world;
        GlossyFigure scene;
        if (!renderer.init(error) || !build_glossy_figure(renderer, world, run.wear, run.folds, w, h, scene, error)) return false;
        // drawn at kFine times the size, so the samples read the texture levels of their own footprint
        RenderSettings s = plain;
        s.width = w * kFine; s.height = h * kFine;
        s.reference_offset = true;
        for (std::uint32_t p = 0; p < run.poses; ++p) {
            step_glossy_figure(world, scene, p);
            light[p].assign(pixels * 3, 0); shown[p].assign(pixels * 3, 0); body[p].assign(pixels, 0);
            for (std::uint32_t i = 0; i < 4; ++i) {
                s.reference_offset_pixels[0] = i % 2 == 0 ? -0.25f : 0.25f;
                s.reference_offset_pixels[1] = i / 2 == 0 ? -0.25f : 0.25f;
                if (!renderer.render_to_float(world, s, px, error)) return false;
                for (std::size_t at = 0; at < pixels * kFine * kFine; ++at) {
                    const std::size_t k = at / (std::size_t{w} * kFine) / kFine * w + at % (std::size_t{w} * kFine) / kFine;
                    double off = 0;
                    for (std::size_t c = 0; c < 3; ++c) {
                        const double v = static_cast<double>(px[at * 4 + c]);
                        light[p][k * 3 + c] += v / kSamples; shown[p][k * 3 + c] += std::clamp(v, 0.0, 1.0) / kSamples;
                        off = std::max(off, std::fabs(v - static_cast<double>(kBackground[c])));
                    }
                    if (off > 0.004 && k % w < board_from) body[p][k] = 1;
                }
            }
            truth_dots += static_cast<double>(dots_of(light[p], nullptr, body[p], w, h)) / run.poses;
        }
        const std::uint32_t kept = std::min(1u, run.poses - 1);
        if (!write_png(run.out, "truth", light[kept], w, h, error) || !write_png(run.out, "truth-shown", shown[kept], w, h, error)) return false;
    }
    for (std::size_t n = 0; n < rows.size(); ++n) {
        GlossyFigureRow& row = rows[n];
        Renderer renderer(device);
        ecs::World world;
        GlossyFigure scene;
        if (!renderer.init(error) || !build_glossy_figure(renderer, world, run.wear, run.folds, w, h, scene, error)) return false;
        const std::uint32_t frames = settings[n].aa_method == AaMethod::Temporal || settings[n].upscaler != UpscalerBackend::None ? 48 : 1;
        for (std::uint32_t p = 0; p < run.poses && row.refused.empty(); ++p) {
            step_glossy_figure(world, scene, p);
            for (std::uint32_t f = 0; f < frames; ++f) {
                if (!renderer.render_to_float(world, settings[n], px, error)) return false;
                world.advance_tick();
            }
            if (settings[n].upscaler == UpscalerBackend::None && renderer.stats().aa_method != static_cast<std::uint32_t>(settings[n].aa_method)) { row.refused = "the device does not run the method"; break; }
            const std::vector<double> frame = colour_of(px);
            double error_light = 0, error_shown = 0, sum = 0, truth_sum = 0, board = 0, truth_board = 0;
            std::uint64_t covered = 0;
            for (std::size_t k = 0; k < pixels; ++k) {
                if (k % w >= board_from) { board = std::max(board, luminance(frame, k, false)); truth_board = std::max(truth_board, luminance(light[p], k, false)); continue; }
                if (body[p][k] == 0) continue;
                ++covered;
                for (std::size_t c = 0; c < 3; ++c) {
                    const double v = level(frame[k * 3 + c]);
                    error_light += std::fabs(v - level(light[p][k * 3 + c])) / 3; error_shown += std::fabs(v - level(shown[p][k * 3 + c])) / 3;
                }
                sum += luminance(frame, k, true); truth_sum += luminance(shown[p], k, true);
            }
            const double share = 1.0 / run.poses, each = share / static_cast<double>(std::max<std::uint64_t>(covered, 1));
            row.error += error_light * each; row.error_shown += error_shown * each;
            row.brightness += share * sum / std::max(truth_sum, 1e-9); row.board_peak += share * board / std::max(truth_board, 1e-9);
            row.dots += share * static_cast<double>(dots_of(frame, &light[p], body[p], w, h));
            if (p == std::min(1u, run.poses - 1) && !write_png(run.out, row.choice, frame, w, h, error)) return false;
        }
    }
    return true;
}

int glossy_figure_command(std::span<const std::string_view> args) {
    const auto usage = [] { std::printf("usage: jage specular-aa figure [--body figure|folds] [--wear material|graph|skinned] [--choices <choice[+specular][+quads],..>] [--poses N] [--out <directory>]\n"); return 2; };
    GlossyFigureRun run;
    std::string choices = "none,msaa4,temporal,msaa4+specular,temporal+specular";
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (i + 1 >= args.size()) return usage();
        const std::string_view value = args[i + 1];
        if (args[i] == "--wear" && (value == "material" || value == "graph" || value == "skinned")) run.wear = value == "graph" ? GlossyWear::Graph : value == "skinned" ? GlossyWear::Skinned : GlossyWear::Material;
        else if (args[i] == "--body" && (value == "figure" || value == "folds")) run.folds = value == "folds";
        else if (args[i] == "--choices") choices = std::string(value);
        else if (args[i] == "--poses") run.poses = static_cast<std::uint32_t>(std::clamp(std::atoi(std::string(value).c_str()), 1, 64));
        else if (args[i] == "--out") run.out = std::string(value);
        else return usage();
    }
    for (std::size_t at = 0; at <= choices.size();) {
        const std::size_t end = std::min(choices.find(',', at), choices.size());
        run.choices.push_back(choices.substr(at, end - at));
        at = end + 1;
    }
    const auto fail = [](const std::string& why) { std::printf("specular-aa: %s\n", why.c_str()); return 1; };
    r::DeviceDesc dd;
    const std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return fail("a native graphics device is required");
    const jobs::ScopedStart pool;
    std::vector<GlossyFigureRow> rows;
    double truth_dots = 0;
    std::string error;
    if (!measure_glossy_figure(*dev, run, rows, truth_dots, error)) return fail(error);
    std::printf("the glossy %s, %ux%u, %u poses, 64 samples a pixel as the truth, which has %.1f pixels 30 levels over their neighbours itself\n", run.folds ? "folds" : "figure", run.width, run.height, run.poses, truth_dots);
    std::printf("choice | dots | error to the samples' light | error to the samples as shown | brightness | the board's peak\n");
    for (const GlossyFigureRow& row : rows) {
        if (!row.refused.empty()) { std::printf("%s | %s\n", row.choice.c_str(), row.refused.c_str()); continue; }
        std::printf("%s | %.1f | %.3f | %.3f | %.4f | %.4f\n", row.choice.c_str(), row.dots, row.error, row.error_shown, row.brightness, row.board_peak);
    }
    return 0;
}
}  // namespace jage::renderer
