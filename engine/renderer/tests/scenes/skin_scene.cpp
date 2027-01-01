#include "jage/renderer/skin_scene.hpp"
#include "jage/core/command_part.hpp"
// source: own, manual 15 "Skin shading"

// Scanned-head skin acceptance scenes, CLI command, probe, quality scene and bench (manual 15, "Skin shading").
#include "jage/renderer/skin.hpp"

#include <algorithm>
#include <bit>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "shape_palette.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

constexpr std::uint64_t kMeshHead = 0x736B696E01ull;
constexpr std::uint64_t kMeshCube = 0x736B696E02ull;
constexpr std::uint64_t kMatSkin = 0x736B696E11ull;
constexpr std::uint64_t kMatLit = 0x736B696E13ull;
constexpr std::uint64_t kMatDarkSkin = 0x736B696E15ull;
constexpr std::uint64_t kSkyPortrait = 0x736B696E21ull;
constexpr std::uint64_t kVolPortrait = 0x736B696E22ull;
constexpr float kHeadScale = 0.052f;
constexpr float kThicknessMaxM = 0.030f;

std::string skin_fixture_path() {
    const std::string ref = test_scene_reference_path();
    const std::string beside = platform::normalize(platform::join(std::string(platform::parent_path(ref)), "../fixtures/skin/LeePerrySmith"));
    if (platform::exists(platform::join(beside, "LeePerrySmith.glb"))) return beside;
    for (std::string dir : {platform::executable_directory(), platform::current_directory()}) {
        for (int up = 0; up < 8 && !dir.empty(); ++up) {
            const std::string cand = platform::normalize(platform::join(dir, "engine/renderer/tests/fixtures/skin/LeePerrySmith"));
            if (platform::exists(platform::join(cand, "LeePerrySmith.glb"))) return cand;
            const std::string next = platform::normalize(platform::join(dir, ".."));
            if (next == dir) break;
            dir = next;
        }
    }
    return beside;
}

void flip_image_vertical(assets::Image& img) {
    const std::size_t stride = static_cast<std::size_t>(img.width) * 4u;
    std::vector<std::uint8_t> row(stride);
    for (std::uint32_t y = 0; y < img.height / 2u; ++y) {
        std::uint8_t* top = img.pixels.data() + static_cast<std::size_t>(y) * stride;
        std::uint8_t* bot = img.pixels.data() + static_cast<std::size_t>(img.height - 1u - y) * stride;
        std::memcpy(row.data(), top, stride);
        std::memcpy(top, bot, stride);
        std::memcpy(bot, row.data(), stride);
    }
}

bool load_decoded_image(std::string_view path, bool srgb, bool flip_y, assets::Image& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    if (!assets::decode_image_rgba8(bytes, out, error)) { error = std::string(path) + ": " + error; return false; }
    if (flip_y) flip_image_vertical(out);
    out.srgb = srgb;
    return true;
}

// Converts the scan's grayscale specular map into dielectric metallic-gloss (R=0, A=smoothness) and gentle cavity occlusion.
void build_skin_surface_maps(const assets::Image& spec_src, assets::Image& gloss_out, assets::Image& occ_out) {
    gloss_out.width = spec_src.width;
    gloss_out.height = spec_src.height;
    gloss_out.format = assets::PixelFormat::RGBA8;
    gloss_out.srgb = false;
    gloss_out.pixels.resize(spec_src.pixels.size());
    occ_out = gloss_out;
    const std::size_t n = static_cast<std::size_t>(spec_src.width) * spec_src.height;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t o = i * 4u;
        const float v = static_cast<float>(spec_src.pixels[o]) / 255.0f;
        const float smooth = std::clamp(0.16f + 0.24f * v, 0.16f, 0.40f);
        const float cav = std::clamp(0.78f + 0.22f * v, 0.72f, 1.0f);
        const std::uint8_t sa = core::saturate_cast<std::uint8_t>(std::round(smooth * 255.0f));
        const std::uint8_t cg = core::saturate_cast<std::uint8_t>(std::round(cav * 255.0f));
        gloss_out.pixels[o + 0] = 0u;
        gloss_out.pixels[o + 1] = 0u;
        gloss_out.pixels[o + 2] = 0u;
        gloss_out.pixels[o + 3] = sa;
        occ_out.pixels[o + 0] = cg;
        occ_out.pixels[o + 1] = cg;
        occ_out.pixels[o + 2] = cg;
        occ_out.pixels[o + 3] = 255u;
    }
}

struct Vec3f { float x, y, z; };
inline Vec3f operator+(Vec3f a, Vec3f b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3f operator-(Vec3f a, Vec3f b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3f operator*(Vec3f a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline float dot3(Vec3f a, Vec3f b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3f cross3(Vec3f a, Vec3f b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline Vec3f norm3(Vec3f a) noexcept {
    const float l = std::sqrt(dot3(a, a));
    return l > 1e-7f ? a * (1.0f / l) : Vec3f{0.0f, 1.0f, 0.0f};
}

bool ray_tri_hit(Vec3f orig, Vec3f dir, Vec3f v0, Vec3f v1, Vec3f v2, float t_max, float& t_out) noexcept {
    const Vec3f e1 = v1 - v0;
    const Vec3f e2 = v2 - v0;
    const Vec3f h = cross3(dir, e2);
    const float a = dot3(e1, h);
    if (std::fabs(a) < 1e-8f) return false;
    const float f = 1.0f / a;
    const Vec3f s = orig - v0;
    const float u = f * dot3(s, h);
    if (u < 0.0f || u > 1.0f) return false;
    const Vec3f q = cross3(s, e1);
    const float v = f * dot3(dir, q);
    if (v < 0.0f || u + v > 1.0f) return false;
    const float t = f * dot3(e2, q);
    if (t <= 0.0012f || t >= t_max) return false;
    t_out = t;
    return true;
}

// Ray-casts local anatomical thickness in metres from the scanned mesh and rasterizes it into a UV mask.
assets::Image build_mesh_thickness_map(const assets::MeshPrimitive& prim, float scale, float max_m) {
    constexpr std::uint32_t kDim = 256u;
    constexpr int kGrid = 20;
    assets::Image out;
    out.width = kDim;
    out.height = kDim;
    out.format = assets::PixelFormat::RGBA8;
    out.srgb = false;
    out.pixels.assign(static_cast<std::size_t>(kDim) * kDim * 4u, 255u);
    const std::size_t vcount = prim.positions.size();
    const std::size_t tcount = prim.indices.size() / 3u;
    if (vcount == 0 || tcount == 0 || prim.uv0.size() < vcount) return out;

    std::vector<Vec3f> pos(vcount), nrm(vcount);
    Vec3f bmin{1e30f, 1e30f, 1e30f}, bmax{-1e30f, -1e30f, -1e30f};
    for (std::size_t i = 0; i < vcount; ++i) {
        pos[i] = {prim.positions[i].x * scale, prim.positions[i].y * scale, prim.positions[i].z * scale};
        nrm[i] = i < prim.normals.size() ? norm3({prim.normals[i].x, prim.normals[i].y, prim.normals[i].z}) : Vec3f{0.0f, 1.0f, 0.0f};
        bmin.x = std::min(bmin.x, pos[i].x); bmin.y = std::min(bmin.y, pos[i].y); bmin.z = std::min(bmin.z, pos[i].z);
        bmax.x = std::max(bmax.x, pos[i].x); bmax.y = std::max(bmax.y, pos[i].y); bmax.z = std::max(bmax.z, pos[i].z);
    }
    const Vec3f pad{0.002f, 0.002f, 0.002f};
    bmin = bmin - pad;
    bmax = bmax + pad;
    const Vec3f span{std::max(bmax.x - bmin.x, 1e-4f), std::max(bmax.y - bmin.y, 1e-4f), std::max(bmax.z - bmin.z, 1e-4f)};
    const Vec3f inv_cell{static_cast<float>(kGrid) / span.x, static_cast<float>(kGrid) / span.y, static_cast<float>(kGrid) / span.z};

    std::vector<std::vector<std::uint32_t>> cells(static_cast<std::size_t>(kGrid * kGrid * kGrid));
    auto cell_coord = [&](Vec3f p, int& cx, int& cy, int& cz) {
        cx = std::clamp(static_cast<int>((p.x - bmin.x) * inv_cell.x), 0, kGrid - 1);
        cy = std::clamp(static_cast<int>((p.y - bmin.y) * inv_cell.y), 0, kGrid - 1);
        cz = std::clamp(static_cast<int>((p.z - bmin.z) * inv_cell.z), 0, kGrid - 1);
    };
    for (std::uint32_t ti = 0; ti < tcount; ++ti) {
        const Vec3f a = pos[prim.indices[ti * 3 + 0]];
        const Vec3f b = pos[prim.indices[ti * 3 + 1]];
        const Vec3f c = pos[prim.indices[ti * 3 + 2]];
        int x0, y0, z0, x1, y1, z1;
        cell_coord({std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::min({a.z, b.z, c.z})}, x0, y0, z0);
        cell_coord({std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), std::max({a.z, b.z, c.z})}, x1, y1, z1);
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    cells[static_cast<std::size_t>((z * kGrid + y) * kGrid + x)].push_back(ti);
    }

    auto trace_ray = [&](Vec3f orig, Vec3f dir, float limit) -> float {
        int x0, y0, z0, x1, y1, z1;
        const Vec3f end = orig + dir * limit;
        cell_coord({std::min(orig.x, end.x), std::min(orig.y, end.y), std::min(orig.z, end.z)}, x0, y0, z0);
        cell_coord({std::max(orig.x, end.x), std::max(orig.y, end.y), std::max(orig.z, end.z)}, x1, y1, z1);
        float best = limit;
        for (int z = z0; z <= z1; ++z) {
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    for (const std::uint32_t ti : cells[static_cast<std::size_t>((z * kGrid + y) * kGrid + x)]) {
                        const Vec3f v0 = pos[prim.indices[ti * 3 + 0]];
                        const Vec3f v1 = pos[prim.indices[ti * 3 + 1]];
                        const Vec3f v2 = pos[prim.indices[ti * 3 + 2]];
                        float t = 0.0f;
                        if (ray_tri_hit(orig, dir, v0, v1, v2, best, t)) best = t;
                    }
                }
            }
        }
        return best;
    };

    std::vector<float> vthick(vcount, 1.0f);
    for (std::size_t i = 0; i < vcount; ++i) {
        const Vec3f inward = nrm[i] * -1.0f;
        const Vec3f up = std::fabs(inward.y) < 0.9f ? Vec3f{0.0f, 1.0f, 0.0f} : Vec3f{1.0f, 0.0f, 0.0f};
        const Vec3f t0 = norm3(cross3(up, inward));
        const Vec3f t1 = cross3(inward, t0);
        const std::array<Vec3f, 5> dirs = {
            inward,
            norm3(inward + t0 * 0.42f),
            norm3(inward - t0 * 0.42f),
            norm3(inward + t1 * 0.42f),
            norm3(inward - t1 * 0.42f),
        };
        const Vec3f orig = pos[i] + inward * 0.0012f;
        float sum = 0.0f;
        for (const Vec3f d : dirs) {
            const float h = trace_ray(orig, d, max_m);
            sum += (h < max_m - 1e-5f) ? std::min(h + 0.0012f, max_m) : max_m;
        }
        // Average all five cone rays (misses count as max_m) so thick cartilage and cheeks stay dark.
        const float metres = sum / static_cast<float>(dirs.size());
        vthick[i] = std::clamp(metres / max_m, 0.08f, 1.0f);
    }

    std::vector<float> sum_buf(static_cast<std::size_t>(kDim) * kDim, 0.0f);
    std::vector<std::uint16_t> cnt_buf(static_cast<std::size_t>(kDim) * kDim, 0u);
    auto edge2 = [](float ax, float ay, float bx, float by, float cx, float cy) noexcept {
        return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
    };
    for (std::size_t ti = 0; ti < tcount; ++ti) {
        const std::uint32_t i0 = prim.indices[ti * 3 + 0];
        const std::uint32_t i1 = prim.indices[ti * 3 + 1];
        const std::uint32_t i2 = prim.indices[ti * 3 + 2];
        const float x0 = prim.uv0[i0].x * static_cast<float>(kDim - 1u);
        const float y0 = prim.uv0[i0].y * static_cast<float>(kDim - 1u);
        const float x1 = prim.uv0[i1].x * static_cast<float>(kDim - 1u);
        const float y1 = prim.uv0[i1].y * static_cast<float>(kDim - 1u);
        const float x2 = prim.uv0[i2].x * static_cast<float>(kDim - 1u);
        const float y2 = prim.uv0[i2].y * static_cast<float>(kDim - 1u);
        const float area = edge2(x0, y0, x1, y1, x2, y2);
        if (std::fabs(area) < 1e-6f) continue;
        const int minx = std::clamp(core::saturate_cast<int>(std::floor(std::min({x0, x1, x2}))), 0, static_cast<int>(kDim - 1u));
        const int maxx = std::clamp(core::saturate_cast<int>(std::ceil(std::max({x0, x1, x2}))), 0, static_cast<int>(kDim - 1u));
        const int miny = std::clamp(core::saturate_cast<int>(std::floor(std::min({y0, y1, y2}))), 0, static_cast<int>(kDim - 1u));
        const int maxy = std::clamp(core::saturate_cast<int>(std::ceil(std::max({y0, y1, y2}))), 0, static_cast<int>(kDim - 1u));
        const float inv_area = 1.0f / area;
        for (int py = miny; py <= maxy; ++py) {
            for (int px = minx; px <= maxx; ++px) {
                const float cx = static_cast<float>(px) + 0.5f;
                const float cy = static_cast<float>(py) + 0.5f;
                const float w0 = edge2(x1, y1, x2, y2, cx, cy) * inv_area;
                const float w1 = edge2(x2, y2, x0, y0, cx, cy) * inv_area;
                const float w2 = edge2(x0, y0, x1, y1, cx, cy) * inv_area;
                if (w0 < -0.02f || w1 < -0.02f || w2 < -0.02f) continue;
                const float val = std::clamp(w0 * vthick[i0] + w1 * vthick[i1] + w2 * vthick[i2], 0.08f, 1.0f);
                const std::size_t idx = static_cast<std::size_t>(py) * kDim + static_cast<std::size_t>(px);
                sum_buf[idx] += val;
                ++cnt_buf[idx];
            }
        }
    }
    std::vector<float> val_buf(static_cast<std::size_t>(kDim) * kDim, 1.0f);
    std::vector<std::uint8_t> valid(static_cast<std::size_t>(kDim) * kDim, 0u);
    for (std::size_t i = 0; i < val_buf.size(); ++i) {
        if (cnt_buf[i] > 0u) { val_buf[i] = sum_buf[i] / static_cast<float>(cnt_buf[i]); valid[i] = 1u; }
    }
    // Four dilation passes fill UV island gutters to avoid seam dark/bright fringes under bilinear filtering.
    for (int pass = 0; pass < 4; ++pass) {
        std::vector<float> next_val = val_buf;
        std::vector<std::uint8_t> next_valid = valid;
        for (int y = 0; y < static_cast<int>(kDim); ++y) {
            for (int x = 0; x < static_cast<int>(kDim); ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * kDim + static_cast<std::size_t>(x);
                if (valid[idx]) continue;
                float acc = 0.0f;
                int n = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= static_cast<int>(kDim) || ny >= static_cast<int>(kDim)) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * kDim + static_cast<std::size_t>(nx);
                        if (valid[nidx]) { acc += val_buf[nidx]; ++n; }
                    }
                }
                if (n > 0) { next_val[idx] = acc / static_cast<float>(n); next_valid[idx] = 1u; }
            }
        }
        val_buf = std::move(next_val);
        valid = std::move(next_valid);
    }
    for (std::size_t i = 0; i < val_buf.size(); ++i) {
        const std::uint8_t q = core::saturate_cast<std::uint8_t>(std::round(std::clamp(val_buf[i], 0.0f, 1.0f) * 255.0f));
        out.pixels[i * 4 + 0] = q;
        out.pixels[i * 4 + 1] = q;
        out.pixels[i * 4 + 2] = q;
        out.pixels[i * 4 + 3] = 255u;
    }
    return out;
}

double percentile_of(std::vector<double> values, double frac) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double idx = std::clamp(frac, 0.0, 1.0) * static_cast<double>(values.size() - 1);
    const std::size_t lo = core::saturate_cast<std::size_t>(std::floor(idx));
    const std::size_t hi = std::min(lo + 1, values.size() - 1);
    const double t = idx - static_cast<double>(lo);
    return values[lo] * (1.0 - t) + values[hi] * t;
}

// The portrait meshes are opaque. A transparent clear gives coverage without enabling a split pass.
bool measure_skin_coverage(Renderer& renderer, ecs::World& world, const SkinScene& scene, RenderSettings s, double& pct_out, std::string& error) {
    s.post = false;
    s.skin_scatter = SkinScatterTier::Lookup;
    s.debug_view = 0;
    const auto camera = ecs::Entity::from_id(scene.camera);
    Camera* cam = world.get<Camera>(camera);
    const Camera saved = *cam;
    cam->clear_flags = CameraClearFlags::SolidColor;
    cam->clear_color = {0, 0, 0, 0};
    world.advance_tick();
    std::vector<float> rgba;
    const bool ok = renderer.render_to_float(world, s, rgba, error);
    *world.get<Camera>(camera) = saved;
    world.advance_tick();
    if (!ok) return false;
    double covered = 0;
    for (std::size_t i = 3; i < rgba.size(); i += 4) covered += static_cast<double>(rgba[i]);
    pct_out = 100.0 * covered / (static_cast<double>(s.width) * s.height);
    return true;
}

void set_head_materials(ecs::World& world, const SkinScene& scene, bool use_skin) {
    const std::uint64_t mat = use_skin ? kMatSkin : kMatLit;
    if (scene.head != 0) if (MeshRenderer* mr = world.get<MeshRenderer>(ecs::Entity::from_id(scene.head))) mr->material.id = mat;
    world.advance_tick();
}

RenderSettings portrait_render_settings() {
    RenderSettings s = test_scene_settings();
    s.shadows = true;
    s.shadow_atlas = 2048;
    s.shadow_level_resolution = 1024;
    s.shadow_levels = 2;
    s.shadow_distance = 4.0f;
    s.depth_normals_prepass = true;
    s.contact_shadows = ContactShadowsTier::Off;
    s.scene_clipmap = SceneClipmapTier::Off;
    s.post = true;
    s.skin_scatter = SkinScatterTier::High;
    return s;
}

bool probe_failed(std::string_view probe, std::string_view msg) {
    core::emit(core::Severity::Error, "renderer", std::string(probe) + ": " + std::string(msg));
    return false;
}

}  // namespace

bool parse_skin_scene_kind(std::string_view name, SkinSceneKind& out) noexcept {
    if (name == "head") { out = SkinSceneKind::Head; return true; }
    if (name == "ears") { out = SkinSceneKind::Ears; return true; }
    if (name == "closeup") { out = SkinSceneKind::Closeup; return true; }
    if (name == "silhouette") { out = SkinSceneKind::Silhouette; return true; }
    return false;
}

bool build_skin_scene(Renderer& renderer, ecs::World& world, SkinSceneKind kind, SkinScene& out, std::string& error) {
    out = SkinScene{};
    link_post_components();

    const std::string dir = skin_fixture_path();
    const std::string glb_path = platform::join(dir, "LeePerrySmith.glb");
    std::vector<std::uint8_t> glb_bytes;
    if (!platform::read_file(glb_path, glb_bytes)) { error = "skin scene: cannot read " + glb_path; return false; }
    assets::Model model;
    if (!assets::load_gltf(glb_bytes, dir, model, error) || model.meshes.empty() || model.meshes[0].primitives.empty()) {
        if (error.empty()) error = "skin scene: LeePerrySmith.glb contains no mesh primitive";
        return false;
    }
    const assets::MeshPrimitive& head_prim = model.meshes[0].primitives[0];
    renderer.bind_mesh(kMeshHead, renderer.meshes().add_primitive("skin-lps-head", head_prim));
    renderer.bind_mesh(kMeshCube, renderer.meshes().add_primitive("skin-scene-cube", make_cube(1.0f)));

    // External JPEG textures authored for bottom-left OBJ UVs require vertical flip to align with top-left GPU UVs.
    assets::Image col_img, nrm_img, spec_img;
    if (!load_decoded_image(platform::join(dir, "Map-COL.jpg"), true, true, col_img, error)) return false;
    if (!load_decoded_image(platform::join(dir, "Infinite-Level_02_Tangent_SmoothUV.jpg"), false, true, nrm_img, error)) return false;
    if (!load_decoded_image(platform::join(dir, "Map-SPEC.jpg"), false, true, spec_img, error)) return false;
    assets::Image gloss_img, occ_img;
    build_skin_surface_maps(spec_img, gloss_img, occ_img);

    if (renderer.textures().find("jage/skin-lps-col") == 0) (void)renderer.textures().add_image("jage/skin-lps-col", col_img, false);
    if (renderer.textures().find("jage/skin-lps-nrm") == 0) (void)renderer.textures().add_image("jage/skin-lps-nrm", nrm_img, false);
    if (renderer.textures().find("jage/skin-lps-gloss") == 0) (void)renderer.textures().add_image("jage/skin-lps-gloss", gloss_img, false);
    if (renderer.textures().find("jage/skin-lps-occ") == 0) (void)renderer.textures().add_image("jage/skin-lps-occ", occ_img, false);
    if (renderer.textures().find("jage/skin-lps-thick") == 0) {
        const assets::Image thick_img = build_mesh_thickness_map(head_prim, kHeadScale, kThicknessMaxM);
        (void)renderer.textures().add_image("jage/skin-lps-thick", thick_img, false);
    }

    DiffusionProfile human;
    human.scatter_color = {1.0f, 0.34f, 0.16f};
    human.scatter_distance = 0.00115f;
    human.transmission_tint = {0.65f, 0.52f, 0.36f};
    human.thickness_remap = {0.0f, kThicknessMaxM};
    renderer.materials().bind_diffusion_profile("profiles/skin-scene-human.diffusion.json", human, &renderer.textures());

    MaterialAsset lit_head;
    lit_head.name = "skin-lps-lit";
    lit_head.shader = "Lit";
    lit_head.surface.base_color = {1.0f, 1.0f, 1.0f, 1.0f};
    lit_head.surface.metallic = 0.0f;
    lit_head.surface.smoothness = 1.0f;
    lit_head.surface.bump_scale = 0.95f;
    lit_head.surface.occlusion_strength = 0.55f;
    lit_head.textures["_BaseMap"] = "jage/skin-lps-col";
    lit_head.textures["_BumpMap"] = "jage/skin-lps-nrm";
    lit_head.textures["_MetallicGlossMap"] = "jage/skin-lps-gloss";
    lit_head.textures["_OcclusionMap"] = "jage/skin-lps-occ";

    MaterialAsset skin_head = lit_head;
    skin_head.name = "skin-lps-skin";
    skin_head.surface.skin = true;
    skin_head.surface.diffusion_profile = schema::intern("profiles/skin-scene-human.diffusion.json");
    skin_head.textures["_ThicknessMap"] = "jage/skin-lps-thick";

    MaterialAsset dark_skin;
    dark_skin.name = "skin-scene-dark-skin";
    dark_skin.shader = "Lit";
    dark_skin.surface.base_color = {0.07f, 0.05f, 0.05f, 1.0f};
    dark_skin.surface.smoothness = 0.15f;
    dark_skin.surface.environment_reflections = false;
    dark_skin.surface.skin = true;
    dark_skin.surface.diffusion_profile = schema::intern("profiles/skin-scene-human.diffusion.json");

    std::vector<std::string> issues;
    out.m_skin = add_material_asset(renderer.materials(), renderer.textures(), "skin-lps-skin", skin_head, {}, issues);
    out.m_ear = out.m_skin;
    out.m_lit = add_material_asset(renderer.materials(), renderer.textures(), "skin-lps-lit", lit_head, {}, issues);
    out.m_dark_skin = add_material_asset(renderer.materials(), renderer.textures(), "skin-scene-dark-skin", dark_skin, {}, issues);
    if (!issues.empty()) { error = issues.front(); return false; }

    renderer.bind_material(kMatSkin, out.m_skin);
    renderer.bind_material(kMatLit, out.m_lit);
    renderer.bind_material(kMatDarkSkin, out.m_dark_skin);

    // Physical human scale: 0.052 m per glTF unit (~0.23 m chin-to-crown, ~0.44 m shoulders, ~8-12 mm ears).
    const ecs::Entity head = world.create<scene::Transform, MeshRenderer>();
    world.get<scene::Transform>(head)->position = {0.0f, 0.0f, 0.0f};
    const float head_yaw = kind == SkinSceneKind::Ears ? 36.0f : kind == SkinSceneKind::Closeup ? 20.0f : 24.0f;
    world.get<scene::Transform>(head)->rotation = quat_from_euler_degrees(0.0f, head_yaw, 0.0f);
    world.get<scene::Transform>(head)->scale = {kHeadScale, kHeadScale, kHeadScale};
    world.get<MeshRenderer>(head)->mesh.id = kMeshHead;
    world.get<MeshRenderer>(head)->material.id = kMatSkin;
    out.head = head.id();

    if (kind == SkinSceneKind::Silhouette) {
        // Dark skin backdrop 2 m behind on the left half so both sky silhouette and 3D depth rejection are visible.
        const ecs::Entity dwall = world.create<scene::Transform, MeshRenderer>();
        world.get<scene::Transform>(dwall)->position = {-1.1f, 0.0f, -2.0f};
        world.get<scene::Transform>(dwall)->scale = {2.2f, 4.0f, 0.05f};
        world.get<MeshRenderer>(dwall)->mesh.id = kMeshCube;
        world.get<MeshRenderer>(dwall)->material.id = kMatDarkSkin;
        world.get<MeshRenderer>(dwall)->shadow_casting_mode = ShadowCastingMode::Off;
        out.dark_wall = dwall.id();
    }

    const ecs::Entity sun = world.create<scene::Transform, Light>();
    Light* sl = world.get<Light>(sun);
    sl->kind = LightKind::Directional;
    sl->shadows = true;
    if (kind == SkinSceneKind::Ears) {
        // Warm low-angle backlight behind the visible ear and nose rim without clipping to white.
        world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-10.0f, -138.0f, 0.0f);
        sl->color = {1.0f, 0.88f, 0.72f, 1.0f};
        set_reference_intensity(*sl, 4.2f);
    } else if (kind == SkinSceneKind::Closeup) {
        // Warm afternoon sun 30 degrees from the side across the nose bridge, cheek and lips.
        world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-18.0f, 56.0f, 0.0f);
        sl->color = {1.0f, 0.93f, 0.84f, 1.0f};
        set_reference_intensity(*sl, 2.3f);
    } else {
        // Three-quarter portrait: warm afternoon sun 30 degrees from the side for cheek terminator inspection.
        world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-18.0f, 58.0f, 0.0f);
        sl->color = {1.0f, 0.93f, 0.84f, 1.0f};
        set_reference_intensity(*sl, 2.3f);
    }
    out.sun = sun.id();

    // Physical atmospheric sky and ambient SH irradiance driven by the directional sun.
    renderer.bind_skybox(kSkyPortrait, default_sky());
    const ecs::Entity env = world.create<Environment>();
    Environment* e = world.get<Environment>(env);
    e->skybox.id = kSkyPortrait;
    e->sun.id = sun.id();
    e->ambient_mode = AmbientMode::Skybox;
    e->ambient_intensity = kind == SkinSceneKind::Ears ? 0.44f : kind == SkinSceneKind::Closeup ? 0.52f : 0.48f;
    e->reflection_intensity = 0.45f;
    out.fill = env.id();

    // Normal engine post-processing volume: ACES filmic tonemapping and subtle bloom.
    VolumeProfile vp;
    vp.name = "skin-portrait-post";
    vp.settings.tonemapping.mode = {TonemappingMode::ACES, true};
    vp.settings.color_adjustments.post_exposure = {0.0f, true};
    vp.settings.bloom.intensity = {0.16f, true};
    vp.settings.bloom.threshold = {1.15f, true};
    renderer.volumes().bind_profile(kVolPortrait, vp);
    const ecs::Entity vol_e = world.create<scene::Transform, Volume>();
    Volume* vol = world.get<Volume>(vol_e);
    vol->global = true;
    vol->weight = 1.0f;
    vol->profile.id = kVolPortrait;

    const ecs::Entity cam = world.create<scene::Transform, Camera>();
    Camera* c = world.get<Camera>(cam);
    c->near_plane = 0.05f;
    c->far_plane = 40.0f;
    c->msaa = 4;
    c->post_processing = true;
    c->clear_flags = CameraClearFlags::Skybox;
    if (kind == SkinSceneKind::Closeup) {
        c->fov = 26.0f;
        world.get<scene::Transform>(cam)->position = {0.015f, 0.025f, 0.43f};
        world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(2.0f, 0.0f, 0.0f);
    } else if (kind == SkinSceneKind::Ears) {
        c->fov = 34.0f;
        world.get<scene::Transform>(cam)->position = {0.0f, 0.030f, 0.62f};
        world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(3.0f, 0.0f, 0.0f);
    } else if (kind == SkinSceneKind::Silhouette) {
        c->fov = 34.0f;
        world.get<scene::Transform>(cam)->position = {0.0f, 0.025f, 0.72f};
        world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(3.0f, 0.0f, 0.0f);
    } else {
        // Framed so the scanned bust occupies ~25% of a 1920x1080 frame with atmospheric sky behind the head.
        c->fov = 34.0f;
        world.get<scene::Transform>(cam)->position = {0.0f, 0.014f, 0.616f};
        world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(3.5f, 0.0f, 0.0f);
    }
    out.camera = cam.id();

    world.advance_tick();
    return true;
}

int cmd_skin_scene(std::span<const std::string_view> args) {
    SkinSceneKind kind;
    if (args.empty() || !parse_skin_scene_kind(args[0], kind)) {
        std::printf("usage: jage skin head|ears|closeup|silhouette [--form lit|low|lookup|deck|medium|high] [--msaa 1|4] [--size WxH] [--frames N] [--timing] [--debug] [--out <png>]\n");
        return 2;
    }
    RenderSettings s = portrait_render_settings();
    s.width = 1920;
    s.height = 1080;
    s.msaa = 4;

    std::uint32_t frames = 0;
    bool timing = false;
    bool debug = false;
    bool force_lit = false;
    bool force_low = false;
    bool force_deck = false;
    bool msaa_set = false;
    std::string out_png;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (a == "--form" && has) {
            if (next == "lit") { force_lit = true; s.skin_scatter = SkinScatterTier::Lookup; }
            else if (next == "low") { force_low = true; s.skin_scatter = SkinScatterTier::Lookup; }
            else if (next == "deck") { force_deck = true; s.skin_scatter = SkinScatterTier::Lookup; }
            else if (!parse_skin_scatter_tier(next, s.skin_scatter)) {
                std::printf("unknown --form %s (expected lit|low|lookup|deck|medium|high)\n", next.c_str());
                return 2;
            }
            ++i;
        } else if (a == "--msaa" && has) {
            const unsigned m = static_cast<unsigned>(std::strtoul(next.c_str(), nullptr, 10));
            if (m != 1 && m != 4) { std::printf("--msaa takes 1 or 4\n"); return 2; }
            s.msaa = m;
            msaa_set = true;
            ++i;
        } else if (a == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(next.c_str(), "%ux%u", &w, &h) != 2 || w == 0 || h == 0 || w > 16384 || h > 16384) {
                std::printf("--size takes WxH up to 16384x16384\n");
                return 2;
            }
            s.width = w;
            s.height = h;
            ++i;
        } else if (a == "--frames" && has) {
            const auto [end, ec] = std::from_chars(next.data(), next.data() + next.size(), frames);
            if (ec != std::errc{} || end != next.data() + next.size() || frames == 0 || frames > 99999u) {
                core::emit(core::Severity::Error, "renderer", "skin: --frames takes 1 to 99999");
                return 2;
            }
            ++i;
        } else if (a == "--timing") {
            timing = true;
        } else if (a == "--debug") {
            debug = true;
        } else if (a == "--out" && has) {
            out_png = next;
            ++i;
        } else {
            std::printf("unknown option %s\n", std::string(a).c_str());
            return 2;
        }
    }
    if (force_deck || force_low) {
        QualityRequest qr;
        if (force_deck) qr.profile = "deck";
        else qr.tier = "low";
        const std::uint32_t w = s.width, h = s.height, m = s.msaa;
        s = resolve_quality(qr).settings;
        s.width = w;
        s.height = h;
        if (msaa_set) s.msaa = m;
        s.shadow_distance = 4.0f;
        s.contact_shadows = ContactShadowsTier::Off;
        s.scene_clipmap = SceneClipmapTier::Off;
        s.post = true;
    }
    if (debug) { s.debug_view = kSkinDebugView; s.post = false; }
    if (frames == 0) frames = timing ? 80u : 2u;

    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("skin: a native graphics device is required\n"); return 1; }
    const jobs::ScopedStart pool;

    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("skin: %s\n", error.c_str()); return 1; }
    ecs::World world;
    SkinScene scene;
    if (!build_skin_scene(renderer, world, kind, scene, error)) { std::printf("skin: %s\n", error.c_str()); return 1; }

    double cov_pct = 0.0;
    if (!measure_skin_coverage(renderer, world, scene, s, cov_pct, error)) {
        core::emit(core::Severity::Error, "renderer", "skin coverage: " + error);
        return 1;
    }
    if (force_lit) set_head_materials(world, scene, false);

    const std::string form_label = force_lit ? "lit" : force_deck ? "deck" : force_low ? "low" : std::string(skin_scatter_tier_name(s.skin_scatter));
    if (timing) {
        auto time_mode = [&](bool use_skin, double& med_dn, double& med_op, double& med_fskin, double& med_scat, double& med_frame, double& p95_frame) -> bool {
            set_head_materials(world, scene, use_skin);
            r::TextureDesc td;
            td.width = s.width; td.height = s.height;
            td.format = renderer.scene_hdr_active(s) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
            td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
            td.name = "skin-timing-target";
            const r::TextureHandle target = dev->create_texture(td);
            if (!target.valid()) { error = "cannot create timing target"; return false; }
            rg::Graph graph(*dev);
            graph.set_gpu_timing(rg::GpuTiming::On);
            graph.set_frame_timer(true);
            constexpr std::uint32_t warmup = 20, spare = 64;
            const std::uint32_t latency = std::max(1u, dev->frames_in_flight());
            struct Times { std::uint64_t dn = 0, op = 0, fs = 0, sc = 0; };
            std::map<std::uint64_t, Times> pending;
            std::vector<double> dn_v, op_v, fs_v, sc_v, fr_v;
            dn_v.reserve(frames); op_v.reserve(frames); fs_v.reserve(frames); sc_v.reserve(frames); fr_v.reserve(frames);
            for (std::uint32_t k = 0; fr_v.size() < frames && k < warmup + latency + frames + spare; ++k) {
                dev->begin_frame();
                graph.begin();
                const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "skin-timing-target");
                renderer.render(world, graph, id, s);
                graph.export_resource(id, r::ResourceState::Common);
                if (!graph.compile()) { dev->end_frame(); error = "render graph did not compile"; break; }
                graph.execute();
                dev->end_frame();
                const rg::FrameData& data = graph.frame_data();
                if (data.timed_frame >= warmup && !data.timed.empty()) {
                    Times times;
                    for (const rg::PassTime& p : data.timed) {
                        if (p.name == "depth-normals") times.dn += p.gpu_ns;
                        else if (p.name == "forward-opaque" || p.name == "forward") times.op += p.gpu_ns;
                        else if (p.name == "forward-skin") times.fs += p.gpu_ns;
                        else if (p.name == "skin-scatter") times.sc += p.gpu_ns;
                    }
                    pending[data.timed_frame] = times;
                }
                const auto sample = pending.extract(data.gpu_frame);
                pending.erase(pending.begin(), pending.lower_bound(data.gpu_pending_from));
                if (!data.gpu_frame_ns || sample.empty()) continue;
                const auto& [dn, op, fs, sc] = sample.mapped();
                dn_v.push_back(static_cast<double>(dn) / 1e6);
                op_v.push_back(static_cast<double>(op) / 1e6);
                fs_v.push_back(static_cast<double>(fs) / 1e6);
                sc_v.push_back(static_cast<double>(sc) / 1e6);
                fr_v.push_back(static_cast<double>(data.gpu_frame_ns) / 1e6);
            }
            dev->wait_idle();
            graph.release();
            dev->destroy(target);
            if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { error = gpu; return false; }
            if (fr_v.size() != frames) {
                if (error.empty()) error = "the GPU timed " + std::to_string(fr_v.size()) + " of " + std::to_string(frames) + " frames";
                return false;
            }
            med_dn = percentile_of(dn_v, 0.5);
            med_op = percentile_of(op_v, 0.5);
            med_fskin = percentile_of(fs_v, 0.5);
            med_scat = percentile_of(sc_v, 0.5);
            med_frame = percentile_of(fr_v, 0.5);
            p95_frame = percentile_of(fr_v, 0.95);
            return true;
        };

        double s_dn = 0, s_op = 0, s_fs = 0, s_sc = 0, s_fr = 0, s_p95 = 0;
        double l_dn = 0, l_op = 0, l_fs = 0, l_sc = 0, l_fr = 0, l_p95 = 0;
        if (!time_mode(true, s_dn, s_op, s_fs, s_sc, s_fr, s_p95) || !time_mode(false, l_dn, l_op, l_fs, l_sc, l_fr, l_p95)) {
            core::emit(core::Severity::Error, "renderer", "skin timing: " + error);
            return 1;
        }
        set_head_materials(world, scene, !force_lit);
        std::printf("skin %s %ux%u msaa %u form %s (%s / %s, coverage %.2f%%, %u steady frames):\n"
                    "  skin: depth-normals %.4f ms, forward-opaque %.4f ms, forward-skin %.4f ms, skin-scatter %.4f ms, frame median %.4f ms (p95 %.4f ms)\n"
                    "  lit : depth-normals %.4f ms, forward-opaque %.4f ms, frame median %.4f ms (p95 %.4f ms); delta frame %+.4f ms\n",
                    std::string(args[0]).c_str(), s.width, s.height, s.msaa, form_label.c_str(),
                    std::string(r::backend_name(dev->capabilities().backend)).c_str(),
                    dev->capabilities().device_name.c_str(), cov_pct, frames,
                    s_dn, s_op, s_fs, s_sc, s_fr, s_p95,
                    l_dn, l_op, l_fr, l_p95, s_fr - l_fr);
        if (out_png.empty()) return 0;
    }

    std::vector<std::uint8_t> rgba;
    // Two frames let the physical sky bake see the camera before capture.
    const std::uint32_t render_frames = timing ? 2u : std::max(2u, frames);
    for (std::uint32_t k = 0; k < render_frames; ++k) {
        if (!renderer.render_to_image(world, s, rgba, error)) { std::printf("skin: %s\n", error.c_str()); return 1; }
    }
    const RenderStats& st = renderer.stats();
    std::printf("skin %s %ux%u msaa %u form %s: effective=%s forward_skin=%d skin_scatter=%d target_bytes=%llu coverage=%.2f%%\n",
                std::string(args[0]).c_str(), s.width, s.height, s.msaa, form_label.c_str(),
                std::string(skin_scatter_tier_name(st.skin_scatter)).c_str(),
                st.forward_skin_pass ? 1 : 0, st.skin_scatter_pass ? 1 : 0,
                static_cast<unsigned long long>(st.skin_target_bytes), cov_pct);

    if (!out_png.empty()) {
        const std::string_view dir = platform::parent_path(out_png);
        if (!dir.empty() && !platform::create_directories(dir)) { std::printf("cannot create directory for %s\n", out_png.c_str()); return 1; }
        assets::Image img;
        img.width = s.width;
        img.height = s.height;
        img.pixels = std::move(rgba);
        if (!platform::write_file(out_png, assets::encode_png(img))) { std::printf("cannot write %s\n", out_png.c_str()); return 1; }
        std::printf("wrote %s\n", out_png.c_str());
    }
    return 0;
}

namespace {

bool probe_morph() {
    constexpr std::string_view kProbe = "morph";
    r::DeviceDesc dd;
    dd.validation = true;
    auto dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    const jobs::ScopedStart pool;
    SkinProbe probe;
    auto& vertex = probe.source.emplace_back();
    vertex.ny = vertex.tx = 1;
    vertex.tw = -1;
    probe.influences = 0;
    probe.weights.resize(12);
    for (const float x : {0.25f, 0.75f}) {
        probe.weights.push_back(0);
        probe.weights.push_back(std::bit_cast<std::uint32_t>(x));
        probe.weights.resize(probe.weights.size() + 8);
    }
    const ShapeFrameRow frames[] = {{0.5f, 0.25f, 12, 1}, {1, 0.75f, 22, 1}};
    const std::size_t ends[] = {2};
    const float weights[] = {0.75f};
    float extent = 0;
    probe.morph = append_shape_palette(frames, ends, weights, probe.palette, extent);
    std::vector<GpuVertex> result;
    std::string error;
    bool captured = false;
    if (!run_skin_probe(*dev, probe, result, captured, error)) return probe_failed(kProbe, error);
    if (result.size() != 1 || !(std::abs(result[0].px - 0.5f) <= 1e-5f) || result[0].tw != -1)
        return probe_failed(kProbe, "the two in-between deltas did not produce the expected vertex");
    if (dev->gpu_errors()) return probe_failed(kProbe, "device reported GPU errors");
    return true;
}

bool probe_skin() {
    constexpr std::string_view kProbe = "skin";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    const jobs::ScopedStart pool;

    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    SkinScene scene;
    if (!build_skin_scene(renderer, world, SkinSceneKind::Head, scene, error)) return probe_failed(kProbe, "scene: " + error);

    RenderSettings s = portrait_render_settings();
    s.width = 160; s.height = 90; s.msaa = 1;
    s.shadow_atlas = 1024; s.shadow_level_resolution = 512;
    s.skin_scatter = SkinScatterTier::High;

    std::vector<std::uint8_t> rgba;
    for (int k = 0; k < 2; ++k) if (!renderer.render_to_image(world, s, rgba, error)) return probe_failed(kProbe, "high frame: " + error);
    const bool high_split = renderer.stats().forward_skin_pass && renderer.stats().skin_scatter_pass && renderer.stats().skin_target_bytes > 0u;
    const std::size_t mid = (45u * 160u + 80u) * 4u;
    const bool warm = rgba[mid + 0] > rgba[mid + 1] && rgba[mid + 1] > rgba[mid + 2];

    s.skin_scatter = SkinScatterTier::Lookup;
    if (!renderer.render_to_image(world, s, rgba, error)) return probe_failed(kProbe, "lookup frame: " + error);
    const bool lookup_clean = !renderer.stats().forward_skin_pass && !renderer.stats().skin_scatter_pass && renderer.stats().skin_target_bytes == 0u;

    if (!high_split) return probe_failed(kProbe, "high form did not record forward-skin and skin-scatter");
    if (!warm) return probe_failed(kProbe, "head centre is not warm skin RGB");
    if (!lookup_clean) return probe_failed(kProbe, "lookup form still recorded split pass or targets");
    if (dev->gpu_errors() != 0u) return probe_failed(kProbe, "device reported GPU errors");
    return true;
}

bool run_quality_skin_head(Renderer& renderer, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) {
    ecs::World world;
    SkinScene scene;
    if (!build_skin_scene(renderer, world, SkinSceneKind::Head, scene, error)) return false;
    // Balanced sky-to-sun fill keeps coarse low-tier 512 px shadow edges above the tile coherence floor.
    if (Light* sl = world.get<Light>(ecs::Entity::from_id(scene.sun))) set_reference_intensity(*sl, 1.4f);
    if (Environment* env = world.get<Environment>(ecs::Entity::from_id(scene.fill))) env->ambient_intensity = 1.25f;
    world.advance_tick();
    return visit(world, portrait_render_settings());
}

core::BenchOutcome run_skin_bench(core::BenchSession& session, const void*, std::string& error) {
    const std::string_view form = session.text("form");
    const std::string_view msaa_str = session.text("msaa");
    const bool use_lit = form == "lit";
    const bool use_low = form == "low";
    const bool use_deck = form == "deck";
    SkinScatterTier tier = SkinScatterTier::High;
    if (!use_lit && !use_low && !use_deck && !parse_skin_scatter_tier(form, tier)) {
        error = "skin bench: form must be lit, low, lookup, deck, medium or high";
        return core::BenchOutcome::BadInput;
    }
    const std::uint32_t msaa = msaa_str == "4" ? 4u : msaa_str == "1" ? 1u : 0u;
    if (msaa == 0u) {
        error = "skin bench: msaa must be 1 or 4";
        return core::BenchOutcome::BadInput;
    }

    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<r::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    SkinScene scene;
    if (!build_skin_scene(renderer, world, SkinSceneKind::Head, scene, error)) return core::BenchOutcome::Failed;

    RenderSettings settings = portrait_render_settings();
    if (use_deck || use_low) {
        QualityRequest qr;
        if (use_deck) qr.profile = "deck";
        else qr.tier = "low";
        settings = resolve_quality(qr).settings;
        settings.shadow_distance = 4.0f;
        settings.contact_shadows = ContactShadowsTier::Off;
        settings.scene_clipmap = SceneClipmapTier::Off;
        settings.post = true;
    } else {
        settings.skin_scatter = tier;
    }
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    settings.msaa = msaa;
    settings.metal_quad_guard = false;

    double cov_pct = 0.0;
    if (!measure_skin_coverage(renderer, world, scene, settings, cov_pct, error)) return core::BenchOutcome::Failed;
    set_head_materials(world, scene, !use_lit);

    session.fact("form", core::json::Value(std::string(form)));
    session.fact("msaa", core::json::Value(static_cast<std::int64_t>(msaa)));
    session.fact("skin_coverage_pct", core::json::Value(cov_pct));
    return run_bench_frames(session, *dev, renderer, world, settings, {}, error);
}

constexpr core::BenchParameter kSkinBenchParams[] = {
    {"form", "high", "lit, low, lookup, deck, medium (8 taps) or high (16 taps)"},
    {"msaa", "1", "sample count: 1 or 4"},
};

}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("morph", "renderer", &jage::renderer::probe_morph);
JAGE_TEST_SCENE_PROBE("skin", "renderer", &jage::renderer::probe_skin);
JAGE_QUALITY_SCENE("skin-head", "renderer", "Lee Perry-Smith scanned head in three-quarter portrait under physical sky and a 30-degree side sun", &jage::renderer::run_quality_skin_head, "shadow_distance");
JAGE_BENCH_SCENE({
    .name = "renderer/skin",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "skin shading cost: Lee Perry-Smith scanned head on 25 percent of 1920x1080 in lit, low, lookup, deck, medium or high form",
    .steps = 120,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = {},
    .parameters = jage::renderer::kSkinBenchParams,
    .run = &jage::renderer::run_skin_bench,
});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"skin", "head", "[--form lit|low|lookup|deck|medium|high] [--msaa 1|4] [--size WxH] [--frames N] [--timing] [--debug] [--out <png>]", &jage::renderer::cmd_skin_scene, {.values = "form msaa size frames", .paths = "out", .flags = "timing debug"}});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"skin", "ears", "[--form lit|low|lookup|deck|medium|high] [--msaa 1|4] [--size WxH] [--frames N] [--timing] [--debug] [--out <png>]", &jage::renderer::cmd_skin_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"skin", "closeup", "[--form lit|low|lookup|deck|medium|high] [--msaa 1|4] [--size WxH] [--frames N] [--timing] [--debug] [--out <png>]", &jage::renderer::cmd_skin_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"skin", "silhouette", "[--form lit|low|lookup|deck|medium|high] [--msaa 1|4] [--size WxH] [--frames N] [--timing] [--debug] [--out <png>]", &jage::renderer::cmd_skin_scene});
