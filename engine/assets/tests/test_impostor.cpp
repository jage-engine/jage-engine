#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/models/impostor_read.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
bool near(float x, float y, float eps) { return std::fabs(x - y) <= eps; }

// A unit cube with a vertex colour per face: +X red, -X cyan, +Y green, -Y magenta, +Z blue, -Z yellow.
a::MeshPrimitive coloured_cube() {
    a::MeshPrimitive p;
    p.name = "cube";
    const float faces[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    const float colours[6][3] = {{1, 0, 0}, {0, 1, 1}, {0, 1, 0}, {1, 0, 1}, {0, 0, 1}, {1, 1, 0}};
    for (int f = 0; f < 6; ++f) {
        const a::Vec3 n{faces[f][0], faces[f][1], faces[f][2]};
        const a::Vec3 u = std::fabs(n.y) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{n.z, 0, -n.x};
        const a::Vec3 v{n.y * u.z - n.z * u.y, n.z * u.x - n.x * u.z, n.x * u.y - n.y * u.x};
        const std::uint32_t base = static_cast<std::uint32_t>(p.positions.size());
        for (int i = 0; i < 4; ++i) {
            const float su = (i == 1 || i == 2) ? 1.0f : -1.0f, sv = (i >= 2) ? 1.0f : -1.0f;
            p.positions.push_back({n.x * 0.5f + u.x * 0.5f * su + v.x * 0.5f * sv, n.y * 0.5f + u.y * 0.5f * su + v.y * 0.5f * sv, n.z * 0.5f + u.z * 0.5f * su + v.z * 0.5f * sv});
            p.normals.push_back(n);
            p.uv0.push_back({su * 0.5f + 0.5f, sv * 0.5f + 0.5f});
            p.colors.push_back({colours[f][0], colours[f][1], colours[f][2], 1});
        }
        const std::uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    return p;
}

// The cube's face colours as its base map (Lit reads no vertex colour): a 6 x 1 palette, sampled with Point.
void paint_faces(a::ImpostorPart& part) {
    const std::uint8_t palette[6][3] = {{255, 0, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {0, 0, 255}, {255, 255, 0}};
    a::Image& img = part.surface.base_map;
    img = a::Image{};
    img.width = 6; img.height = 1; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    for (const auto& c : palette) { img.pixels.push_back(c[0]); img.pixels.push_back(c[1]); img.pixels.push_back(c[2]); img.pixels.push_back(255); }
    part.surface.base_sampler.filter = a::TextureFilter::Point;
    for (std::size_t i = 0; i < part.mesh.uv0.size(); ++i) part.mesh.uv0[i] = {(static_cast<float>(i / 4) + 0.5f) / 6.0f, 0.5f};
}

// A plant: two crossed double-sided alpha-clipped leaf cards over a small box stem; rational geometry only.
std::vector<a::ImpostorPart> plant() {
    std::vector<a::ImpostorPart> parts(2);
    a::MeshPrimitive& cards = parts[0].mesh;
    cards.name = "cards";
    for (int c = 0; c < 2; ++c) {
        const a::Vec3 axis = c == 0 ? a::Vec3{1, 0, 0} : a::Vec3{0, 0, 1};
        const a::Vec3 normal = c == 0 ? a::Vec3{0, 0, 1} : a::Vec3{-1, 0, 0};
        const std::uint32_t base = static_cast<std::uint32_t>(cards.positions.size());
        const float corners[4][2] = {{-1, 0.25f}, {1, 0.25f}, {1, 2.25f}, {-1, 2.25f}};
        for (int i = 0; i < 4; ++i) {
            cards.positions.push_back({axis.x * corners[i][0], corners[i][1], axis.z * corners[i][0]});
            cards.normals.push_back(normal);
            cards.uv0.push_back({corners[i][0] * 0.5f + 0.5f, (2.25f - corners[i][1]) * 0.5f});
        }
        const std::uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
        cards.indices.insert(cards.indices.end(), idx, idx + 6);
    }
    a::ImpostorSurface& leaf = parts[0].surface;
    leaf.alpha_clip = true;
    leaf.cutoff = 0.5f;
    leaf.double_sided = true;
    leaf.smoothness = 0.3f;
    leaf.base_map.width = leaf.base_map.height = 32;
    leaf.base_map.srgb = true;
    leaf.base_map.pixels.resize(32 * 32 * 4);
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
        const int dx = static_cast<int>(x) * 2 - 31, dy = static_cast<int>(y) * 2 - 31;
        const bool inside = std::abs(dx) + std::abs(dy) < 30;
        std::uint8_t* px = &leaf.base_map.pixels[(y * 32 + x) * 4];
        px[0] = static_cast<std::uint8_t>(40 + x * 2); px[1] = static_cast<std::uint8_t>(120 + y * 3); px[2] = 30; px[3] = inside ? 255 : 0;
    }
    a::MeshPrimitive& stem = parts[1].mesh;
    stem = coloured_cube();
    stem.name = "stem";
    for (a::Vec3& p : stem.positions) { p.x *= 0.2f; p.z *= 0.2f; p.y = p.y * 0.5f + 0.25f; }
    stem.colors.clear();
    parts[1].surface.base_color[0] = 0.3f; parts[1].surface.base_color[1] = 0.2f; parts[1].surface.base_color[2] = 0.1f;
    parts[1].surface.metallic = 0.25f;
    parts[1].surface.smoothness = 0.75f;
    return parts;
}
}  // namespace

JAGE_TEST(impostor, an_empty_impostor_read_needs_neither_buffer_and_keeps_the_cursor) {
    std::size_t pos = 0;
    JAGE_CHECK(a::impostor::get({}, pos, nullptr, 0) && pos == 0);
    pos = 1;
    JAGE_CHECK(!a::impostor::get({}, pos, nullptr, 0) && pos == 1);
}

JAGE_TEST(impostor, the_view_grid_round_trips_and_blends_three_frames) {
    for (const a::ImpostorLayout layout : {a::ImpostorLayout::Hemisphere, a::ImpostorLayout::Sphere}) {
        for (const std::uint32_t n : {2u, 7u, 8u, 12u}) {
            for (std::uint32_t y = 0; y < n; ++y) for (std::uint32_t x = 0; x < n; ++x) {
                const a::Vec3 d = a::impostor_frame_direction(x, y, n, layout);
                JAGE_CHECK(near(d.x * d.x + d.y * d.y + d.z * d.z, 1.0f, 1e-5f));
                if (layout == a::ImpostorLayout::Hemisphere) JAGE_CHECK(d.y >= -1e-6f);  // every frame at or above the horizon
                // a frame's own direction lands on its grid point and blends that frame alone
                const a::Vec2 g = a::impostor_grid_coordinate(d, n, layout);
                const bool fold_edge = layout == a::ImpostorLayout::Sphere && (x == 0 || y == 0 || x == n - 1 || y == n - 1);  // the sphere's border is folded: (1, v) and (1, -v) are one direction
                if (!fold_edge) JAGE_CHECK(near(g.x, static_cast<float>(x), 1e-3f) && near(g.y, static_cast<float>(y), 1e-3f));
                const a::ImpostorFrames nearest = a::impostor_frames(d, n, layout, false);
                if (!fold_edge) JAGE_CHECK(nearest.frame[0] == x + y * n && nearest.weight[0] == 1.0f);
                const a::ImpostorFrames f = a::impostor_frames(d, n, layout, true);
                float on_frame = 0;
                for (int k = 0; k < 3; ++k) if (f.frame[k] == x + y * n) on_frame += f.weight[k];
                if (!fold_edge) JAGE_CHECK(near(on_frame, 1.0f, 1e-3f));
                // the basis is orthonormal and right-handed with the direction
                a::Vec3 r, u;
                a::impostor_frame_basis(d, r, u);
                JAGE_CHECK(near(r.x * d.x + r.y * d.y + r.z * d.z, 0, 1e-5f) && near(u.x * d.x + u.y * d.y + u.z * d.z, 0, 1e-5f) && near(r.x * u.x + r.y * u.y + r.z * u.z, 0, 1e-5f));
                JAGE_CHECK(near(r.y * u.z - r.z * u.y, d.x, 1e-4f) && near(r.z * u.x - r.x * u.z, d.y, 1e-4f) && near(r.x * u.y - r.y * u.x, d.z, 1e-4f));
            }
        }
    }
    // the hemisphere grid: the centre is straight above, the corner (n-1, n-1) looks from +X, (n-1, 0) from +Z
    const a::Vec3 top = a::impostor_frame_direction(4, 4, 9, a::ImpostorLayout::Hemisphere);
    JAGE_CHECK(near(top.y, 1, 1e-6f));
    const a::Vec3 px = a::impostor_frame_direction(8, 8, 9, a::ImpostorLayout::Hemisphere), pz = a::impostor_frame_direction(8, 0, 9, a::ImpostorLayout::Hemisphere);
    JAGE_CHECK(near(px.x, 1, 1e-6f) && near(pz.z, 1, 1e-6f));
    // a view from below the horizon uses the horizon's frames on a hemisphere grid
    const a::Vec2 below = a::impostor_grid_coordinate({1, -0.5f, 0}, 9, a::ImpostorLayout::Hemisphere), level = a::impostor_grid_coordinate({1, 0, 0}, 9, a::ImpostorLayout::Hemisphere);
    JAGE_CHECK(near(below.x, level.x, 1e-6f) && near(below.y, level.y, 1e-6f));
    // weights between grid points: three frames, non-negative, summing to one
    for (int i = 0; i < 200; ++i) {
        const float t = static_cast<float>(i) * 0.031f;
        const a::Vec3 d{std::cos(t) * 0.8f, 0.2f + 0.003f * static_cast<float>(i), std::sin(t) * 0.8f};
        const a::ImpostorFrames f = a::impostor_frames(d, 12, a::ImpostorLayout::Hemisphere, true);
        JAGE_CHECK(f.weight[0] >= 0 && f.weight[1] >= 0 && f.weight[2] >= 0 && near(f.weight[0] + f.weight[1] + f.weight[2], 1, 1e-5f));
        for (int k = 0; k < 3; ++k) JAGE_CHECK(f.frame[k] < 144);
    }
}

JAGE_TEST(impostor, a_bake_shows_each_view_with_its_normal_and_depth) {
    std::vector<a::ImpostorPart> parts(1);
    parts[0].mesh = coloured_cube();
    paint_faces(parts[0]);
    a::ImpostorSettings s;
    s.frames = 9;
    s.frame_size = 32;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(parts, s, blob, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(blob.atlas_size == 288 && near(blob.radius, std::sqrt(3.0f) * 0.5f * 1.0001f, 1e-5f) && blob.center[0] == 0 && blob.center[1] == 0 && blob.center[2] == 0);
    // centre texel of a frame: the facing face, its object-space normal, depth 0.5 + 0.5 / (2 radius)
    auto texel = [&](const std::vector<std::uint8_t>& atlas, std::uint32_t fx, std::uint32_t fy, std::uint32_t x = 16, std::uint32_t y = 16) { return &atlas[((static_cast<std::size_t>(fy) * blob.frame_height + y) * blob.atlas_width + fx * blob.frame_width + x) * 4]; };
    auto dtexel = [&](std::uint32_t fx, std::uint32_t fy, std::uint32_t x = 16, std::uint32_t y = 16) { return blob.depth[(static_cast<std::size_t>(fy) * blob.frame_height + y) * blob.atlas_width + fx * blob.frame_width + x]; };
    auto stexel = [&](std::uint32_t fx, std::uint32_t fy, std::uint32_t hx = 8, std::uint32_t hy = 8) { return &blob.surface[((static_cast<std::size_t>(fy) * (blob.frame_height / 2) + hy) * (blob.atlas_width / 2) + fx * (blob.frame_width / 2) + hx) * 4]; };
    const std::uint8_t depth = static_cast<std::uint8_t>(1u + static_cast<std::uint32_t>(std::floor((0.5f + 0.5f / (2.0f * blob.radius)) * 254.0f + 0.5f)));
    struct View { std::uint32_t fx, fy; std::uint8_t r, g, b; std::uint8_t nx, ny, nz; };
    const View views[] = {{4, 4, 0, 255, 0, 128, 255, 128}, {8, 8, 255, 0, 0, 255, 128, 128}, {8, 0, 0, 0, 255, 128, 128, 255}, {0, 0, 0, 255, 255, 0, 128, 128}, {0, 8, 255, 255, 0, 128, 128, 0}};
    for (const View& v : views) {
        const std::uint8_t* c = texel(blob.albedo, v.fx, v.fy);
        const std::uint8_t* n = texel(blob.normal, v.fx, v.fy);
        JAGE_CHECK(c[0] == v.r && c[1] == v.g && c[2] == v.b && c[3] == 255);
        JAGE_CHECK(n[0] == v.nx && n[1] == v.ny && n[2] == v.nz && n[3] == 255);  // normal + occlusion 1
        JAGE_CHECK(dtexel(v.fx, v.fy) == depth);
        const std::uint8_t* m = stexel(v.fx, v.fy);
        JAGE_CHECK(m[0] == 0 && m[1] == 128 && m[2] == 0 && m[3] >= 240);  // metallic 0, smoothness 0.5, T 0, open-cube visibility near 1
    }
    // a view between the top (green) and +X (red): both faces in the frame, each with its own object-space normal
    {
        const a::Vec3 d = a::impostor_frame_direction(6, 6, 9, a::ImpostorLayout::Hemisphere);  // (1, 1, 0) normalised
        JAGE_CHECK(near(d.x, d.y, 1e-6f) && d.z == 0.0f);
        const std::uint8_t* top = texel(blob.normal, 6, 6, 16, 10);   // above the centre: the top face
        const std::uint8_t* side = texel(blob.normal, 6, 6, 16, 22);  // below the centre: the +X face
        const std::uint8_t* top_colour = texel(blob.albedo, 6, 6, 16, 10);
        JAGE_CHECK(top_colour[1] == 255 && top_colour[0] == 0);
        JAGE_CHECK(top[0] == 128 && top[1] == 255 && top[2] == 128);
        JAGE_CHECK(side[0] == 255 && side[1] == 128 && side[2] == 128);
    }
    // a frame's corner is outside the cube's silhouette: no coverage, the colour of the nearest covered texels (dilated)
    const std::uint8_t* corner = &blob.albedo[(static_cast<std::size_t>(4 * 32) * blob.atlas_size + 4 * 32) * 4];
    JAGE_CHECK(corner[3] == 0 && corner[1] > 200);  // frame (4, 4) sees the green top
    // every texel of every frame carries a normal after the dilation (none left at the cleared zero)
    std::size_t unset = 0;
    for (std::size_t i = 0; i < blob.normal.size(); i += 4) if (blob.normal[i] == 0 && blob.normal[i + 1] == 0 && blob.normal[i + 2] == 0) ++unset;
    JAGE_CHECK(unset == 0 && blob.emission.empty() && blob.emission_scale == 0);
}

// The material models: Lit emission, specular workflow and detail maps.
JAGE_TEST(impostor, the_material_models_bake_their_inputs) {
    a::ImpostorSettings s;
    s.frames = 5;
    s.frame_size = 32;
    std::string error;
    auto centre_of = [&](const a::ImpostorBlob& b, const std::vector<std::uint8_t>& atlas, std::uint32_t fx, std::uint32_t fy) { return &atlas[((static_cast<std::size_t>(fy) * 32 + 16) * b.atlas_size + fx * 32 + 16) * 4]; };
    const std::uint32_t top = 2;  // the hemisphere grid's centre: the view from above
    // emission: a white cube emitting (2, 1, 0.5) in linear: the atlas holds it over the peak, the scale the peak
    {
        std::vector<a::ImpostorPart> parts(1);
        parts[0].mesh = coloured_cube();
        parts[0].mesh.colors.clear();
        parts[0].surface.emission[0] = 2; parts[0].surface.emission[1] = 1; parts[0].surface.emission[2] = 0.5f;
        a::ImpostorBlob b;
        JAGE_CHECK(a::bake_impostor(parts, s, b, error));
        JAGE_CHECK(b.emission_scale == 2.0f && b.emission.size() == b.albedo.size());
        const std::uint8_t* e = centre_of(b, b.emission, top, top);
        JAGE_CHECK(e[0] == 255 && e[1] == 188 && e[2] == 137);  // sRGB of 1, 0.5, 0.25
    }
    // specular workflow: 0.5 grey gives metallic 1 - 0.5 / 0.96 = 0.479, 0.02 keeps the diffuse colour
    for (const float spec : {0.5f, 0.02f}) {
        std::vector<a::ImpostorPart> parts(1);
        parts[0].mesh = coloured_cube();
        parts[0].mesh.colors.clear();
        parts[0].surface.base_color[0] = parts[0].surface.base_color[1] = parts[0].surface.base_color[2] = 0.5f;
        parts[0].surface.specular_workflow = true;
        for (float& c : parts[0].surface.specular_color) c = spec;
        a::ImpostorBlob b;
        JAGE_CHECK(a::bake_impostor(parts, s, b, error));
        const std::uint8_t* m = &b.surface[((static_cast<std::size_t>(top) * (b.frame_height / 2) + b.frame_height / 4) * (b.atlas_width / 2) + top * (b.frame_width / 2) + b.frame_width / 4) * 4];
        const std::uint8_t* c = centre_of(b, b.albedo, top, top);
        if (spec > 0.04f) JAGE_CHECK(m[0] == 122 && c[0] == 188);
        else JAGE_CHECK(m[0] == 0 && c[0] == 188 && std::fabs(b.specular_f0[0] - 0.02f) < 1e-5f);
    }
    // detail: a white detail albedo map doubles the albedo (_DETAIL_MULX2), a half mask blends half way; a detail normal leans the normal
    {
        std::vector<a::ImpostorPart> parts(1);
        parts[0].mesh = coloured_cube();
        parts[0].mesh.colors.clear();
        a::generate_tangents(parts[0].mesh);
        a::ImpostorSurface& m = parts[0].surface;
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.25f;
        m.detail = true;
        auto flat = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t al) { a::Image i; i.width = i.height = 4; i.srgb = false; i.pixels.clear(); for (int k = 0; k < 16; ++k) { i.pixels.push_back(r); i.pixels.push_back(g); i.pixels.push_back(b); i.pixels.push_back(al); } return i; };
        m.detail_albedo_map = flat(255, 255, 255, 255);
        m.detail_mask = flat(0, 0, 0, 128);
        m.detail_normal_map = flat(255, 128, 255, 255);  // tangent-space x leaning
        a::ImpostorBlob b;
        JAGE_CHECK(a::bake_impostor(parts, s, b, error));
        const std::uint8_t* c = centre_of(b, b.albedo, top, top);
        JAGE_CHECK(c[0] >= 164 && c[0] <= 166);  // 0.25 * lerp(1, 2, 0.502) = 0.3755 linear: sRGB 165
        const std::uint8_t* n = centre_of(b, b.normal, top, top);
        JAGE_CHECK(n[0] != 128 || n[2] != 128);  // the top's normal leans off +Y
    }
}

// The bake tiles maps as lit.slang's base_uv does: v from the bottom.
JAGE_TEST(impostor, the_bake_tiles_maps_as_lit_does) {
    const float st[4] = {1.5f, 1.5f, 0.25f, 0.25f};
    const a::Vec2 t = a::impostor_material_uv(a::Vec2{0.2f, 0.3f}, st);
    JAGE_CHECK(near(t.x, 0.55f, 1e-6f) && near(t.y, -0.3f, 1e-6f));  // with v from the bottom (0.2, 0.7) * 1.5 + 0.25 = (0.55, 1.3), back: (0.55, -0.3)
    const float identity[4] = {1, 1, 0, 0};
    const a::Vec2 same = a::impostor_material_uv(a::Vec2{0.2f, 0.3f}, identity);
    JAGE_CHECK(near(same.x, 0.2f, 1e-6f) && near(same.y, 0.3f, 1e-6f));
    const a::MeshPrimitive cube = coloured_cube();
    a::MeshPrimitive quad;
    quad.name = "quad";
    for (std::uint32_t i = 8; i < 12; ++i) { quad.positions.push_back(cube.positions[i]); quad.normals.push_back(cube.normals[i]); quad.uv0.push_back(cube.uv0[i]); }
    quad.indices = {0, 1, 2, 0, 2, 3};
    a::Image coords;
    coords.width = coords.height = 256;
    coords.srgb = true;
    for (std::uint32_t y = 0; y < 256; ++y) for (std::uint32_t x = 0; x < 256; ++x) { const std::uint8_t px[4] = {static_cast<std::uint8_t>(x), static_cast<std::uint8_t>(y), 0, 255}; coords.pixels.insert(coords.pixels.end(), px, px + 4); }
    a::ImpostorSettings s;
    s.frames = 5;
    s.frame_size = 32;
    s.supersample = 1;
    const std::uint32_t top = 2;
    std::string error;
    auto bake = [&](const float tiling[4], a::TextureWrap wrap, a::ImpostorBlob& b) {
        std::vector<a::ImpostorPart> parts(1);
        parts[0].mesh = quad;
        a::ImpostorSurface& m = parts[0].surface;
        m.base_map = coords;
        m.double_sided = true;
        m.base_sampler.filter = a::TextureFilter::Point;
        m.base_sampler.mip_bias = -8;  // level 0
        m.base_sampler.wrap_u = m.base_sampler.wrap_v = wrap;
        for (int k = 0; k < 4; ++k) m.tiling_offset[k] = tiling[k];
        JAGE_CHECK(a::bake_impostor(parts, s, b, error));
    };
    a::ImpostorBlob plain;
    bake(identity, a::TextureWrap::Clamp, plain);
    const float repeat_st[4] = {1.5f, 1.5f, 0.25f, 0.1f};
    for (int c = 0; c < 2; ++c) {
        const float* tiling = c == 0 ? st : repeat_st;
        const a::TextureWrap wrap = c == 0 ? a::TextureWrap::Clamp : a::TextureWrap::Repeat;
        a::ImpostorBlob tiled;
        bake(tiling, wrap, tiled);
        std::size_t checked = 0, wrong = 0;
        for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
            const std::size_t at = ((static_cast<std::size_t>(top) * 32 + y) * plain.atlas_size + top * 32 + x) * 4;
            if (plain.albedo[at + 3] != 255 || tiled.albedo[at + 3] != 255) continue;
            const a::Vec2 uv{(static_cast<float>(plain.albedo[at]) + 0.5f) / 256.0f, (static_cast<float>(plain.albedo[at + 1]) + 0.5f) / 256.0f};
            // tiling and offset with v from the bottom, written out here rather than through the function under test
            float e[2] = {uv.x * tiling[0] + tiling[2], 1.0f - ((1.0f - uv.y) * tiling[1] + tiling[3])};
            bool near_seam = false;
            for (float& v : e) {
                if (wrap == a::TextureWrap::Clamp) v = std::clamp(v, 0.0f, 1.0f);
                else { v -= std::floor(v); near_seam = near_seam || v * 256.0f < 2.0f || v * 256.0f > 254.0f; }
                v = std::min(255.0f, std::floor(v * 256.0f));
            }
            if (near_seam) continue;
            ++checked;
            if (std::fabs(e[0] - static_cast<float>(tiled.albedo[at])) > 2.0f || std::fabs(e[1] - static_cast<float>(tiled.albedo[at + 1])) > 2.0f) ++wrong;
        }
        std::printf("    tiling %g %g, offset %g %g (%s): %zu texels, %zu off\n", static_cast<double>(tiling[0]), static_cast<double>(tiling[1]), static_cast<double>(tiling[2]), static_cast<double>(tiling[3]), c == 0 ? "Clamp" : "Repeat", checked, wrong);
        JAGE_CHECK(checked > 300 && wrong == 0);
    }
}

namespace {
// A patch of the ground plane, facing up.
void add_patch(a::MeshPrimitive& m, float x, float z, float w, float d, const a::Vec3& normal) {
    const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
    const float corners[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
    for (const auto& c : corners) { m.positions.push_back({x + c[0] * w, 0, z + c[1] * d}); m.normals.push_back(normal); m.uv0.push_back({c[0], c[1]}); }
    for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) m.indices.push_back(base + i);
}
// The bake of one part, seen from straight above in its middle frame (1, 1).
a::ImpostorBlob baked_from_above(const a::ImpostorPart& part, std::uint32_t frame_size) {
    a::ImpostorSettings s;
    s.frames = 3; s.frame_size = frame_size; s.supersample = 2;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), s, blob, error));
    return blob;
}
std::size_t above(const a::ImpostorBlob& b, std::uint32_t x, std::uint32_t y) { return static_cast<std::size_t>(b.frame_height + y) * b.atlas_width + b.frame_width + x; }
}  // namespace

// A leaf map's clear texels are black: with the mips its import asks for (colour weighted by alpha, coverage kept) no leaf darkens and none is lost.
JAGE_TEST(impostor, a_cutout_bakes_with_the_mips_its_map_was_imported_with) {
    a::ImpostorPart part;
    add_patch(part.mesh, -0.5f, -0.5f, 1, 1, {0, 1, 0});
    a::ImpostorSurface& leaf = part.surface;
    leaf.alpha_clip = leaf.double_sided = true;
    leaf.tiling_offset[0] = leaf.tiling_offset[1] = 8;
    leaf.base_map.width = leaf.base_map.height = 64;
    leaf.base_map.srgb = true;
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
        const std::uint8_t v = std::abs(2 * x - 63) + std::abs(2 * y - 63) < 62 ? 255 : 0;
        for (const std::uint8_t c : {std::uint8_t(v / 255 * 200), std::uint8_t(v / 255 * 220), std::uint8_t(v / 255 * 90), v}) leaf.base_map.pixels.push_back(c);
    }
    const auto measured = [&] {
        const a::ImpostorBlob b = baked_from_above(part, 32);
        int darkest = 255;
        std::uint64_t covered = 0;
        for (std::uint32_t y = 0; y < b.frame_height; ++y) for (std::uint32_t x = 0; x < b.frame_width; ++x) {
            const std::size_t i = above(b, x, y);
            if (b.depth[i] == 0) continue;
            darkest = std::min(darkest, int{b.albedo[i * 4 + 1]});
            covered += b.albedo[i * 4 + 3];
        }
        return std::pair{darkest, covered};
    };
    const auto plain = measured();
    leaf.mips[0].alpha_transparency = leaf.mips[0].preserve_coverage = true;
    const auto imported = measured();
    std::printf("    darkest leaf texel %d as imported, %d with plain mips; coverage %llu and %llu\n", imported.first, plain.first, static_cast<unsigned long long>(imported.second), static_cast<unsigned long long>(plain.second));
    JAGE_CHECK(imported.first >= 209 && plain.first < 180);  // the leaf is 220; a mip texel with no leaf in it stays black, as on the mesh
}

// Strips narrower than a texel lean to either side: every texel holds the mean of its samples' normals, and that mean is shorter than one.
JAGE_TEST(impostor, a_texels_normal_is_the_mean_of_its_samples) {
    a::ImpostorPart part;
    const float lean = std::sqrt(0.5f);
    for (int i = 0; i < 97; ++i) add_patch(part.mesh, -0.5f + static_cast<float>(i) / 97.0f, -0.5f, 1.0f / 97.0f, 1, {i % 2 == 0 ? lean : -lean, lean, 0});
    const a::ImpostorBlob b = baked_from_above(part, 32);
    std::size_t mixed = 0, wrong = 0, covered = 0;
    for (std::uint32_t y = 0; y < b.frame_height; ++y) for (std::uint32_t x = 0; x < b.frame_width; ++x) {
        const std::size_t i = above(b, x, y);
        if (b.depth[i] == 0) continue;
        ++covered;
        mixed += std::abs(int{b.normal[i * 4]} - 128) < 30;
        wrong += std::abs(int{b.normal[i * 4 + 1]} - 218) > 1;  // both leans rise alike
    }
    std::printf("    %zu texels, %zu hold both leans, %zu rise by another height\n", covered, mixed, wrong);
    JAGE_CHECK(mixed > 50 && wrong == 0);
}

// Two cards a face apart from their normals: the bake says how many of its surfaces look away, none where a back face turns its normal.
JAGE_TEST(impostor, a_bake_counts_the_surfaces_that_look_away_from_the_viewer) {
    a::ImpostorPart part;
    for (const float x : {-0.5f, 0.0f}) add_patch(part.mesh, x, -0.5f, 0.5f, 1, {0, x < 0.0f ? 1.0f : -1.0f, 0});
    part.surface.double_sided = true;
    part.surface.flip_back_normals = false;
    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 32; s.layout = a::ImpostorLayout::Sphere;
    a::ImpostorBlob kept, turned;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), s, kept, error));
    for (a::Vec3& n : part.mesh.normals) n = {0, 1, 0};
    part.surface.flip_back_normals = true;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), s, turned, error));
    std::printf("    %.3f look away where the normals stay, %.3f where they turn\n", static_cast<double>(kept.away), static_cast<double>(turned.away));
    JAGE_CHECK(std::fabs(kept.away - 0.5f) < 0.05f && turned.away == 0.0f);
    a::ImpostorBlob read;
    JAGE_CHECK(a::deserialize_impostor(a::serialize_impostor(kept), read) && read.away == kept.away);
}

// Scattered leaves cover parts of texels: the cutoff draws the area the texels cover, where one half draws more; a whole face with half covered edges keeps one half.
JAGE_TEST(impostor, the_cutoff_draws_the_area_the_texels_cover) {
    a::ImpostorPart part;
    std::uint32_t seed = 12345;
    const auto next = [&seed] { seed = seed * 1103515245u + 12345u; return static_cast<float>((seed >> 8) & 255u) / 255.0f; };
    for (int z = 0; z < 20; ++z) for (int x = 0; x < 20; ++x) {
        const float jx = next(), jz = next();
        add_patch(part.mesh, (static_cast<float>(x) + jx) / 21.0f - 0.5f, (static_cast<float>(z) + jz) / 21.0f - 0.5f, 1.0f / 21.0f, 1.0f / 21.0f, {0, 1, 0});
    }
    const a::ImpostorBlob b = baked_from_above(part, 64);
    const auto alpha = [&](int x, int y) {
        x = std::clamp(x, 0, static_cast<int>(b.frame_width) - 1); y = std::clamp(y, 0, static_cast<int>(b.frame_height) - 1);
        return static_cast<double>(b.albedo[above(b, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) * 4 + 3]) / 255.0;
    };
    // the share of the covered area that a pixel's one filtered sample draws, at 8 x 8 points a texel
    const auto drawn = [&](double cutoff) {
        double covered = 0, points = 0;
        for (int y = 0; y < static_cast<int>(b.frame_height); ++y) for (int x = 0; x < static_cast<int>(b.frame_width); ++x) {
            if (alpha(x, y) <= 0) continue;
            covered += alpha(x, y);
            for (int j = 0; j < 8; ++j) for (int i = 0; i < 8; ++i) {
                const double fx = (i + 0.5) / 8 - 0.5, fy = (j + 0.5) / 8 - 0.5, ax = std::fabs(fx), ay = std::fabs(fy);
                const int sx = fx > 0 ? 1 : -1, sy = fy > 0 ? 1 : -1;
                points += (1 - ax) * (1 - ay) * alpha(x, y) + ax * (1 - ay) * alpha(x + sx, y) + (1 - ax) * ay * alpha(x, y + sy) + ax * ay * alpha(x + sx, y + sy) >= cutoff;
            }
        }
        return points / 64 / covered;
    };
    const double held = drawn(static_cast<double>(b.cutoff)), half = drawn(0.5);
    std::printf("    cutoff %.3f draws %.3f of the covered area, one half %.3f\n", static_cast<double>(b.cutoff), held, half);
    JAGE_CHECK(std::fabs(held - 1) < 0.03 && half > 1.05);
    a::ImpostorPart whole;
    add_patch(whole.mesh, -0.5f, -0.5f, 1, 1, {0, 1, 0});
    JAGE_CHECK(std::fabs(baked_from_above(whole, 64).cutoff - 0.5f) < 0.02f);
}

// BC7 atlases close to the RGBA8 ones, deterministic and cached; a profile's size limit refuses a larger atlas
JAGE_TEST(impostor, the_atlases_encode_on_the_texture_ladder) {
    const std::vector<a::ImpostorPart> parts = plant();
    a::ImpostorSettings s;
    s.frames = 4;
    s.frame_size = 64;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(parts, s, blob, error));
    a::ImpostorTextures t, derived, back;
    JAGE_CHECK(a::encode_impostor_textures(blob, "", t, error));
    JAGE_CHECK(t.albedo.format == jage::rhi::Format::BC7Srgb && t.normal.format == jage::rhi::Format::BC7Unorm && t.depth.format == jage::rhi::Format::BC4Unorm && t.surface.format == jage::rhi::Format::BC7Unorm && t.emission.mips.empty());
    JAGE_CHECK(t.surface.width == t.albedo.width / 2 && t.surface.height == t.albedo.height / 2);
    JAGE_CHECK(t.albedo.mips.size() >= 3 && t.depth.mips.size() == t.albedo.mips.size() && t.surface.mips.size() >= 2);
    JAGE_CHECK(a::impostor_texture_bytes(t) < static_cast<std::uint64_t>(blob.atlas_size) * blob.atlas_size * 4 * 3 / 3);
    a::Image decoded, albedo, normal, depth, surface, emission;
    a::impostor_images(blob, albedo, normal, depth, surface, emission);
    JAGE_CHECK(a::decode_texture(t.albedo.format, t.albedo.width, t.albedo.height, t.albedo.mips[0].bytes, decoded, error));
    const double albedo_psnr = a::psnr(decoded, albedo);
    JAGE_CHECK(a::decode_texture(t.surface.format, t.surface.width, t.surface.height, t.surface.mips[0].bytes, decoded, error));
    const double surface_psnr = a::psnr(decoded, surface);
    std::printf("    encoded %llu bytes (RGBA8 level 0: %llu), albedo %.1f dB, surface %.1f dB\n", static_cast<unsigned long long>(a::impostor_texture_bytes(t)), static_cast<unsigned long long>(blob.albedo.size() * 3), albedo_psnr, surface_psnr);
    JAGE_CHECK(albedo_psnr > 35.0 && surface_psnr > 35.0);
    JAGE_CHECK(a::deserialize_impostor_textures(a::serialize_impostor_textures(t), back) && a::serialize_impostor_textures(back) == a::serialize_impostor_textures(t));
    const std::string texture_hash = jage::core::sha256(a::serialize_impostor_textures(t)).hex();
    std::printf("    textures sha256 %s\n", texture_hash.c_str());
    JAGE_CHECK(texture_hash == "220ae069dc0479a53dc5d47d870fccb95be5ee46e81708f1f5f3abfb6ea77952");  // pinned: the BC encoders are contraction-free, so the bytes are one value on every platform
    // the derivation: keyed by the bake's key and the profile's ladder
    const jage::test::TempDir dir_tmp_1("impostor-texture-cache", false);
    const std::string& dir = dir_tmp_1.path();
    a::DerivationCache cache(dir);
    const jage::core::Sha256 bake_key = a::impostor_derivation_key(jage::core::sha256("plant"), s);
    bool produced = false;
    JAGE_CHECK(a::derive_impostor_textures(cache, blob, bake_key, "", derived, error, &produced) && produced && a::serialize_impostor_textures(derived) == a::serialize_impostor_textures(t));  // a second encode: deterministic
    JAGE_CHECK(a::derive_impostor_textures(cache, blob, bake_key, "", derived, error, &produced) && !produced && a::serialize_impostor_textures(derived) == a::serialize_impostor_textures(t));
    JAGE_CHECK(a::impostor_texture_key(bake_key, "") == a::impostor_texture_key(bake_key, "") && a::impostor_texture_key(bake_key, "") != a::impostor_texture_key(bake_key, "low"));
    (void)jage::platform::remove_directory(dir);
    // the low profile's texture size limit (2048) refuses a larger atlas
    a::ImpostorBlob big = blob;
    big.settings.frames = 32; big.settings.frame_size = 128; big.frame_width = big.frame_height = 128; big.atlas_width = big.atlas_height = big.atlas_size = 4096;
    JAGE_CHECK(!a::encode_impostor_textures(big, "low", derived, error) && error.find("2048") != std::string::npos);
}

JAGE_TEST(impostor, the_bake_is_deterministic_cached_and_round_trips) {
    const std::vector<a::ImpostorPart> parts = plant();
    a::ImpostorSettings s;
    s.frames = 8;
    s.frame_size = 64;
    a::ImpostorBlob first, second;
    std::string error;
    std::vector<std::string> issues;
    JAGE_CHECK(a::bake_impostor(parts, s, first, error, &issues));
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(a::bake_impostor(parts, s, second, error));
    const std::vector<std::uint8_t> bytes = a::serialize_impostor(first);
    JAGE_CHECK(bytes == a::serialize_impostor(second));
    // pinned: the same bytes on macOS arm64, Linux x86-64 and Windows (no fused multiply-adds, detmath sRGB tables)
    const std::string hash = jage::core::sha256(bytes).hex();
    std::printf("    plant impostor: %u texels covered, sha256 %s\n", first.covered_texels, hash.c_str());
    JAGE_CHECK(hash == "17ab290cb3e50fc16c39bc8e43efd8b19b52167c0b4f82bb5959b8f7bc3ddf75");
    // cross-platform pin for the encoded textures and packed JAGEIMT2 (contraction-free BC encoders);
    // desktop and low share the same BC7 targets and both allow the 512 x 512 plant atlas, so both profiles produce identical bytes
    for (const char* prof : {"desktop", "low"}) {
        a::ImpostorTextures enc;
        JAGE_CHECK(a::encode_impostor_textures(first, prof, enc, error));
        const std::vector<std::uint8_t> enc_bytes = a::serialize_impostor_textures(enc);
        a::PackedImpostor packed{a::impostor_header(first), enc};
        const std::vector<std::uint8_t> packed_bytes = a::serialize_packed_impostor(packed);
        a::PackedImpostor unpacked;
        std::string derr;
        JAGE_CHECK(a::deserialize_packed_impostor(packed_bytes, unpacked, &derr) && a::serialize_packed_impostor(unpacked) == packed_bytes);
        JAGE_CHECK(!a::deserialize_packed_impostor(std::span<const std::uint8_t>(packed_bytes.data(), packed_bytes.size() - 1), unpacked, &derr) && !derr.empty());
        // older/newer/unknown packed format errors name the form found rather than returning a bare false
        std::string err1, err2, err4, erru;
        JAGE_CHECK(!a::deserialize_packed_impostor(enc_bytes, unpacked, &err1) && err1.find("JAGEIMT1") != std::string::npos && err1.find("JAGEIMT4") != std::string::npos);
        std::vector<std::uint8_t> older = packed_bytes;
        older[7] = '2';
        JAGE_CHECK(!a::deserialize_packed_impostor(older, unpacked, &err2) && err2.find("JAGEIMT2") != std::string::npos && err2.find("JAGEIMT4") != std::string::npos);
        std::vector<std::uint8_t> newer = packed_bytes;
        newer[7] = '5';
        JAGE_CHECK(!a::deserialize_packed_impostor(newer, unpacked, &err4) && err4.find("JAGEIMT5") != std::string::npos && err4.find("JAGEIMT4") != std::string::npos);
        std::vector<std::uint8_t> unknown(64, 0xff);
        JAGE_CHECK(!a::deserialize_packed_impostor(unknown, unpacked, &erru) && erru.find("unknown magic") != std::string::npos && erru.find("JAGEIMT4") != std::string::npos);
        const std::string enc_hash = jage::core::sha256(enc_bytes).hex();
        const std::string packed_hash = jage::core::sha256(packed_bytes).hex();
        std::printf("    plant encoded (%s): imt1 sha256 %s, imt3 sha256 %s\n", prof, enc_hash.c_str(), packed_hash.c_str());
        JAGE_CHECK(enc_hash == "0b3c6455f3ac51c3771380d5d17f937149bdf4282088121d659aa28892d7d417");
        JAGE_CHECK(packed_hash == "8ef7798e1b642e072713d5bf95a526d8a48137edd8ebb3131656128e0698360d");
    }
    // packed key invalidation: bake version, texture encoder version, and profile targets each change the packed key
    const jage::core::Sha256 bk = a::impostor_derivation_key(jage::core::sha256(std::string_view("plant fixture")), s);
    const jage::core::Sha256 pk_desk = a::impostor_packed_key(bk, "desktop");
    const jage::core::Sha256 pk_low = a::impostor_packed_key(bk, "low");
    const jage::core::Sha256 pk_enc_bump = a::impostor_packed_key(bk, "desktop", a::kImpostorEncoderVersion + 1, a::kImpostorTextureVersion);
    const jage::core::Sha256 pk_tex_bump = a::impostor_packed_key(bk, "desktop", a::kImpostorEncoderVersion, a::kImpostorTextureVersion + 1);
    JAGE_CHECK(pk_desk != pk_low && pk_desk != pk_enc_bump && pk_desk != pk_tex_bump && pk_enc_bump != pk_tex_bump);
    // the alpha-clipped leaf cuts out: the cards' corners stay empty, the leaf's diamond is covered
    JAGE_CHECK(first.covered_texels > 0 && first.covered_texels < first.atlas_size * first.atlas_size / 2);
    a::ImpostorBlob back;
    JAGE_CHECK(a::deserialize_impostor(bytes, back) && a::serialize_impostor(back) == bytes);
    std::vector<std::uint8_t> cut(bytes.begin(), bytes.end() - 1);
    JAGE_CHECK(!a::deserialize_impostor(cut, back));
    // the derivation: a miss bakes, a hit reads the same bytes
    const jage::test::TempDir dir_tmp_2("impostor-cache", false);
    const std::string& dir = dir_tmp_2.path();
    a::DerivationCache cache(dir);
    const jage::core::Sha256 sources = jage::core::sha256(std::string_view("plant fixture"));
    a::ImpostorBlob derived;
    bool produced = false;
    JAGE_CHECK(a::derive_impostor(cache, parts, sources, s, derived, error, &produced) && produced);
    JAGE_CHECK(a::derive_impostor(cache, parts, sources, s, derived, error, &produced) && !produced && cache.hits() == 1);
    JAGE_CHECK(a::serialize_impostor(derived) == bytes);
    a::ImpostorSettings other = s;
    other.layout = a::ImpostorLayout::Sphere;
    JAGE_CHECK(a::impostor_derivation_key(sources, other) != a::impostor_derivation_key(sources, s));
    (void)jage::platform::remove_directory(dir);
    // settings outside the ranges are refused with a reason
    a::ImpostorSettings bad = s;
    bad.frame_size = 48;
    JAGE_CHECK(!a::bake_impostor(parts, bad, back, error) && error.find("power of two") != std::string::npos);
    bad = s;
    bad.frames = 1;
    JAGE_CHECK(!a::bake_impostor(parts, bad, back, error));
    JAGE_CHECK(!a::bake_impostor({}, s, back, error));
}

// A normal map's z is rebuilt from its scaled x and y; the stored blue channel is not read
JAGE_TEST(impostor, a_normal_map_bakes_with_z_rebuilt_from_x_and_y) {
    a::ImpostorSettings s;
    s.frames = 5;
    s.frame_size = 32;
    std::string error;
    const std::uint32_t top = 2;  // the hemisphere grid's centre: the view from above
    auto flat = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) { a::Image i; i.width = i.height = 4; i.srgb = false; for (int k = 0; k < 16; ++k) { i.pixels.push_back(r); i.pixels.push_back(g); i.pixels.push_back(b); i.pixels.push_back(255); } return i; };
    auto bake = [&](const a::Image* normal_map, a::ImpostorBlob& b) {
        std::vector<a::ImpostorPart> parts(1);
        parts[0].mesh = coloured_cube();
        parts[0].mesh.colors.clear();
        a::generate_tangents(parts[0].mesh);
        if (normal_map != nullptr) parts[0].surface.normal_map = *normal_map;
        return a::bake_impostor(parts, s, b, error);
    };
    // x 0.506, y 0.004: z 0.862 from the unit length, where the stored blue says 0.004 or 0.96
    const a::Image low = flat(192, 128, 129), high = flat(192, 128, 250);
    a::ImpostorBlob plain, from_low, from_high;
    JAGE_CHECK(bake(nullptr, plain) && bake(&low, from_low) && bake(&high, from_high));
    JAGE_CHECK(from_low.normal == from_high.normal);
    const std::size_t at = ((static_cast<std::size_t>(top) * 32 + 16) * plain.atlas_size + top * 32 + 16) * 4;
    JAGE_CHECK(plain.normal[at] != from_low.normal[at] || plain.normal[at + 2] != from_low.normal[at + 2]);  // the map leans the top's normal
}

// Square frames bind no more bytes than the old three-atlas full-res layout on every profile.
JAGE_TEST(impostor, no_profile_binds_more_bytes_than_the_old_layout) {
    std::vector<a::ImpostorPart> parts(1);
    parts[0].mesh = coloured_cube();
    a::ImpostorSettings s;
    s.frames = 4;
    s.frame_size = 64;
    s.supersample = 1;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(parts, s, blob, error));
    JAGE_CHECK(blob.frame_width == 64 && blob.frame_height == 64);  // square frames
    auto old_layout_bytes = [&](std::string_view profile) {
        const a::TextureRole old_roles[3] = {a::TextureRole::Color, a::TextureRole::Mask, a::TextureRole::Mask};
        std::uint64_t total = 0;
        for (const a::TextureRole role : old_roles) {
            const a::TextureTarget t = a::default_target(role, a::PixelFormat::RGBA8, profile);
            const std::uint32_t bw = jage::rhi::format_block_width(t.format), bh = jage::rhi::format_block_height(t.format);
            const std::uint32_t bpb = jage::rhi::format_bytes_per_block(t.format);
            for (std::uint32_t w = blob.atlas_width, h = blob.atlas_height; ; w /= 2, h /= 2) {
                total += static_cast<std::uint64_t>((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bpb;
                if (w / 2 < 4 || h / 2 < 4 || (w / 2) % 4 != 0 || (h / 2) % 4 != 0) break;
            }
        }
        return total;
    };
    struct ProfilePin { const char* name; const char* imt3; };
    const ProfilePin pins[4] = {
        {"desktop", "e922c0e5524354068428ddf6f0662e01d3e5cea4682393604d6cbe8301a149a3"},
        {"low", "e922c0e5524354068428ddf6f0662e01d3e5cea4682393604d6cbe8301a149a3"},
        {"mobile-astc", "5655c623efac6777512c2c648383fb60dbc420568e58c254f39a6c59a1680fe9"},
        {"mobile-etc2", "bc90d1af16edb8e4799687dabacbb83e8e6b90e7ba0565ced8d2813f6397a482"},
    };
    for (const ProfilePin& pin : pins) {
        if (std::string_view(pin.name) == "mobile-astc" && !a::astc_encoder_available()) continue;
        a::ImpostorTextures enc;
        JAGE_CHECK(a::encode_impostor_textures(blob, pin.name, enc, error));
        const std::uint64_t now_b = a::impostor_texture_bytes(enc);
        const std::uint64_t old_b = old_layout_bytes(pin.name);
        const std::string h = jage::core::sha256(a::serialize_packed_impostor(a::PackedImpostor{a::impostor_header(blob), enc})).hex();
        std::printf("    profile %s (square 256x256): new %llu B vs old %llu B (%.1f%%), imt3 %s\n", pin.name,
                    static_cast<unsigned long long>(now_b), static_cast<unsigned long long>(old_b), 100.0 * static_cast<double>(now_b) / static_cast<double>(old_b), h.c_str());
        JAGE_CHECK(now_b <= old_b);
        JAGE_CHECK(h == pin.imt3);
    }
}

// Sentinel BC4 keeps empty texels exact 0 and covered texels (even code 1 at the back of the sphere) strictly >= 1.
JAGE_TEST(impostor, a_back_of_sphere_texel_is_no_hole) {
    // mixed 4x4 block with empty (0), back-of-sphere (1), mid (128), and front (255)
    const std::uint8_t src[16] = {0, 0, 1, 1, 0, 1, 128, 255, 0, 2, 64, 254, 0, 0, 0, 1};
    std::uint8_t blk[8], dec[16];
    a::encode_bc4_sentinel_block(src, blk);
    a::decode_bc4_block(blk, dec);
    for (int i = 0; i < 16; ++i) {
        if (src[i] == 0) JAGE_CHECK(dec[i] == 0);
        else JAGE_CHECK(dec[i] >= 1);
    }
    // full bake of a thin back-of-sphere quad: every covered texel encodes >= 1 and decodes >= 1 through BC4
    a::ImpostorPart part;
    part.mesh.name = "back-quad";
    part.mesh.positions = {{-0.08f, -0.08f, -1.0f}, {0.08f, -0.08f, -1.0f}, {0.08f, 0.08f, -1.0f}, {-0.08f, 0.08f, -1.0f}, {0.0f, 0.0f, 1.0f}};
    part.mesh.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    part.mesh.indices = {0, 1, 2, 0, 2, 3};
    part.surface.double_sided = true;
    a::ImpostorSettings s;
    s.frames = 5; s.frame_size = 32; s.supersample = 1;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), s, blob, error));
    a::ImpostorTextures enc;
    JAGE_CHECK(a::encode_impostor_textures(blob, "desktop", enc, error));
    a::Image dec_depth;
    JAGE_CHECK(a::decode_texture(enc.depth.format, enc.depth.width, enc.depth.height, enc.depth.mips[0].bytes, dec_depth, error));
    std::size_t holes = 0, leaks = 0, min_cov = 255;
    for (std::size_t i = 0; i < blob.depth.size(); ++i) {
        const std::uint8_t d = dec_depth.pixels[i * 4];
        if (blob.depth[i] == 0 && d != 0) ++leaks;
        if (blob.depth[i] > 0) {
            min_cov = std::min<std::size_t>(min_cov, blob.depth[i]);
            if (d == 0) ++holes;
        }
    }
    std::printf("    back-of-sphere: min raw depth code %zu, decoded holes %zu, empty leaks %zu\n", min_cov, holes, leaks);
    JAGE_CHECK(min_cov <= 2 && holes == 0 && leaks == 0);
}

// A tall slim plant crops its frame width to a quarter multiple while keeping texel density and whole 4x4 blocks in every mip.
JAGE_TEST(impostor, a_tall_plant_keeps_its_texels_and_whole_blocks_in_every_mip_of_a_cropped_frame) {
    a::ImpostorPart part;
    part.mesh.name = "tall-plant";
    // narrow vertical box: 0.4 m wide in XZ, 4.0 m tall in Y
    const float w = 0.2f, h = 2.0f;
    const a::Vec3 v[8] = {{-w, -h, -w}, {w, -h, -w}, {w, h, -w}, {-w, h, -w}, {-w, -h, w}, {w, -h, w}, {w, h, w}, {-w, h, w}};
    part.mesh.positions.assign(v, v + 8);
    part.mesh.indices = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 1, 5, 6, 1, 6, 2, 0, 3, 7, 0, 7, 4};
    part.surface.double_sided = true;
    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 128; s.supersample = 1;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), s, blob, error));
    JAGE_CHECK(blob.frame_width < s.frame_size && blob.frame_width % (s.frame_size / 4) == 0 && blob.frame_height == s.frame_size);
    a::ImpostorTextures enc;
    JAGE_CHECK(a::encode_impostor_textures(blob, "desktop", enc, error));
    std::printf("    tall plant 4x128: frame %u x %u, albedo mips %zu, depth mips %zu, surface mips %zu, bytes %llu\n",
                blob.frame_width, blob.frame_height, enc.albedo.mips.size(), enc.depth.mips.size(), enc.surface.mips.size(),
                static_cast<unsigned long long>(a::impostor_texture_bytes(enc)));
    JAGE_CHECK(enc.albedo.mips.size() == 4 && enc.normal.mips.size() == 4 && enc.depth.mips.size() == 4 && enc.surface.mips.size() == 3);
    for (const a::TextureBlob* tb : {&enc.albedo, &enc.normal, &enc.depth, &enc.surface}) {
        for (const a::TextureMip& m : tb->mips) {
            const std::uint32_t fw = m.width / s.frames, fh = m.height / s.frames;
            JAGE_CHECK(fw >= 4 && fh >= 4 && fw % 4 == 0 && fh % 4 == 0);
        }
    }
    // open vs occluded visibility: a hollow shell with a roof over a floor has lower interior visibility than an open top
    a::ImpostorPart roof_and_floor;
    roof_and_floor.mesh.name = "cavity";
    roof_and_floor.mesh.positions = {
        {-1.0f, -0.4f, -1.0f}, {1.0f, -0.4f, -1.0f}, {1.0f, -0.4f, 1.0f}, {-1.0f, -0.4f, 1.0f},
        {-0.8f,  0.4f, -0.8f}, {0.8f,  0.4f, -0.8f}, {0.8f,  0.4f, 0.8f}, {-0.8f,  0.4f, 0.8f},
    };
    roof_and_floor.mesh.normals = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    roof_and_floor.mesh.indices = {0, 2, 1, 0, 3, 2, 4, 6, 5, 4, 7, 6};
    roof_and_floor.surface.double_sided = true;
    a::ImpostorSettings sv;
    sv.frames = 6; sv.frame_size = 32; sv.supersample = 1;
    a::ImpostorBlob vb;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&roof_and_floor, 1), sv, vb, error));
    // from an elevated side view (fx=4, fy=4), roof sits above centre (hy < hh/2) and shaded floor under it sits below centre (hy > hh/2)
    const std::uint32_t hw = vb.frame_width / 2, hh = vb.frame_height / 2, sw = vb.atlas_width / 2;
    std::uint8_t top_v = 0, bot_v = 255;
    for (std::uint32_t hy = 0; hy < hh; ++hy) {
        const std::size_t idx = ((static_cast<std::size_t>(4) * hh + hy) * sw + 4 * hw + hw / 2) * 4;
        const std::size_t didx = (static_cast<std::size_t>(4) * vb.frame_height + hy * 2) * vb.atlas_width + 4 * vb.frame_width + vb.frame_width / 2;
        if (vb.depth[didx] == 0) continue;
        if (hy < hh / 2) top_v = std::max(top_v, vb.surface[idx + 3]);
        else bot_v = std::min(bot_v, vb.surface[idx + 3]);
    }
    std::printf("    visibility cavity: roof=%u floor=%u\n", top_v, bot_v);
    JAGE_CHECK(top_v > 200 && bot_v < top_v - 40);
}
