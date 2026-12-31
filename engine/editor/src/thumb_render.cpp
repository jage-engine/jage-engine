// Off-frame 3D thumbnail renderer for materials, models and prefabs (manual 14, "Project window").
#include "thumb_render.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
using core::json::Type;
using core::json::Value;

constexpr std::string_view kThumbFormatVersion = "jage-thumb-v4";
constexpr float kPi = 3.14159265358979323846f;
constexpr std::uint32_t kMaxRasterTexSide = 128;
constexpr std::size_t kMaxRasterTexCacheBytes = std::size_t{16} << 20;
constexpr std::size_t kMaxRasterTriangles = 120'000;

struct V3 {
    float x = 0, y = 0, z = 0;
    V3 operator+(const V3& o) const noexcept { return {x + o.x, y + o.y, z + o.z}; }
    V3 operator-(const V3& o) const noexcept { return {x - o.x, y - o.y, z - o.z}; }
    V3 operator*(float s) const noexcept { return {x * s, y * s, z * s}; }
    V3 operator*(const V3& o) const noexcept { return {x * o.x, y * o.y, z * o.z}; }
};

float dot3(const V3& a, const V3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross3(const V3& a, const V3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len3(const V3& v) noexcept { return std::sqrt(std::max(0.0f, dot3(v, v))); }
V3 norm3(const V3& v) noexcept { const float l = len3(v); return l > 1e-6f ? v * (1.0f / l) : V3{0.0f, 1.0f, 0.0f}; }
V3 lerp3(const V3& a, const V3& b, float t) noexcept { return a * (1.0f - t) + b * t; }

float srgb_to_lin(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float lin_to_srgb(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

V3 aces(const V3& c) noexcept {
    const auto f = [](float x) noexcept {
        x = std::max(0.0f, x);
        return (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    };
    return {f(c.x), f(c.y), f(c.z)};
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string parent_rel(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash));
}

std::string normalize_rel(std::string_view base, std::string_view rel) {
    std::string s(rel);
    for (char& c : s) if (c == '\\') c = '/';
    std::vector<std::string_view> parts;
    const auto push_path = [&](std::string_view p) {
        while (!p.empty()) {
            const std::size_t slash = p.find('/');
            const std::string_view tok = slash == std::string_view::npos ? p : p.substr(0, slash);
            if (tok == "..") {
                if (!parts.empty()) parts.pop_back();
            } else if (!tok.empty() && tok != ".") {
                parts.push_back(tok);
            }
            if (slash == std::string_view::npos) break;
            p = p.substr(slash + 1);
        }
    };
    if (!base.empty() && !s.starts_with('/')) push_path(base);
    push_path(s);
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back('/');
        out.append(parts[i]);
    }
    return out;
}

std::string_view basename_of(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

void hash_tag(core::Sha256Stream& h, std::string_view s) noexcept {
    h.update(s);
    const std::uint8_t sep = 0;
    h.update(std::span<const std::uint8_t>(&sep, 1));
}

void hash_sha(core::Sha256Stream& h, const core::Sha256& v) noexcept {
    h.update(v.bytes);
}

void hash_u32(core::Sha256Stream& h, std::uint32_t v) noexcept {
    const std::uint8_t b[4] = {
        static_cast<std::uint8_t>(v & 0xffu),
        static_cast<std::uint8_t>((v >> 8) & 0xffu),
        static_cast<std::uint8_t>((v >> 16) & 0xffu),
        static_cast<std::uint8_t>((v >> 24) & 0xffu)};
    h.update(b);
}

std::string cache_png_path(const ThumbDbSnapshot& snap, const core::Sha256& hash, std::uint32_t size) {
    if (snap.thumbs_dir.empty()) return {};
    return platform::join(snap.thumbs_dir, hash.hex() + "-" + std::to_string(size) + ".png");
}

bool read_cached_png(const std::string& path, std::uint32_t size, ThumbRenderResult& out) {
    if (path.empty()) return false;
    std::vector<std::uint8_t> bytes;
    assets::Image img;
    std::string err;
    if (!platform::read_file(path, bytes) || !assets::decode_image_rgba8(bytes, img, err) ||
        img.width == 0 || img.height == 0 || img.width > size || img.height > size) return false;
    out.width = img.width;
    out.height = img.height;
    out.rgba = std::move(img.pixels);
    return true;
}

void write_cached_png(const std::string& path, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba) {
    if (path.empty() || width == 0 || height == 0 || rgba.empty()) return;
    if (!platform::create_directories(std::string(platform::parent_path(path)))) return;
    assets::Image img;
    img.width = width;
    img.height = height;
    img.pixels = rgba;
    (void)platform::write_file(path, assets::encode_png(img));
}

// Compact linear RGBA texture for software rasterisation, capped at kMaxRasterTexSide.
struct RasterTex {
    std::uint32_t width = 0, height = 0;
    std::vector<float> rgba;
};

struct CachedRasterTex {
    std::shared_ptr<const RasterTex> tex;
    std::size_t bytes = 0;
    std::uint64_t used = 0;
};

std::mutex g_raster_tex_mutex;
std::unordered_map<std::string, CachedRasterTex> g_raster_tex_cache;
std::size_t g_raster_tex_bytes = 0;
std::uint64_t g_raster_tex_tick = 0;

void store_raster_tex_locked(const std::string& key, const std::shared_ptr<const RasterTex>& decoded) {
    const std::size_t bytes = decoded != nullptr ? decoded->rgba.size() * sizeof(float) : 0u;
    if (const auto it = g_raster_tex_cache.find(key); it != g_raster_tex_cache.end()) {
        g_raster_tex_bytes -= it->second.bytes;
        g_raster_tex_cache.erase(it);
    }
    while (g_raster_tex_bytes + bytes > kMaxRasterTexCacheBytes && !g_raster_tex_cache.empty()) {
        auto oldest = g_raster_tex_cache.begin();
        for (auto it = g_raster_tex_cache.begin(); it != g_raster_tex_cache.end(); ++it) {
            if (it->second.used < oldest->second.used) oldest = it;
        }
        g_raster_tex_bytes -= oldest->second.bytes;
        g_raster_tex_cache.erase(oldest);
    }
    if (bytes <= kMaxRasterTexCacheBytes) {
        g_raster_tex_cache.emplace(key, CachedRasterTex{decoded, bytes, ++g_raster_tex_tick});
        g_raster_tex_bytes += bytes;
    }
}

bool resolve_entry_file(const ThumbDbSnapshot& snap, std::string_view rel, std::string& full) {
    if (snap.resolved_root == nullptr || rel.empty()) return false;
    std::string err;
    return assets::project_file(*snap.resolved_root, rel, full, err);
}

std::shared_ptr<const RasterTex> decode_raster_tex(std::span<const std::uint8_t> bytes, bool srgb) {
    assets::Image img;
    std::string err;
    if (bytes.empty() || !assets::decode_image_rgba8(bytes, img, err) || img.width == 0 || img.height == 0 ||
        img.pixels.size() < static_cast<std::size_t>(img.width) * img.height * 4u) return nullptr;
    const std::uint32_t longest = std::max(img.width, img.height);
    const std::uint32_t w = longest > kMaxRasterTexSide ? std::max(1u, static_cast<std::uint32_t>(std::uint64_t{img.width} * kMaxRasterTexSide / longest)) : img.width;
    const std::uint32_t h = longest > kMaxRasterTexSide ? std::max(1u, static_cast<std::uint32_t>(std::uint64_t{img.height} * kMaxRasterTexSide / longest)) : img.height;
    auto out = std::make_shared<RasterTex>();
    out->width = w;
    out->height = h;
    out->rgba.resize(static_cast<std::size_t>(w) * h * 4u);
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint32_t y0 = static_cast<std::uint32_t>(std::uint64_t{y} * img.height / h);
        const std::uint32_t y1 = std::max(y0 + 1u, static_cast<std::uint32_t>(std::uint64_t{y + 1u} * img.height / h));
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t x0 = static_cast<std::uint32_t>(std::uint64_t{x} * img.width / w);
            const std::uint32_t x1 = std::max(x0 + 1u, static_cast<std::uint32_t>(std::uint64_t{x + 1u} * img.width / w));
            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            std::uint32_t count = 0;
            for (std::uint32_t sy = y0; sy < y1; ++sy) {
                for (std::uint32_t sx = x0; sx < x1; ++sx) {
                    const std::size_t o = (static_cast<std::size_t>(sy) * img.width + sx) * 4u;
                    float r = static_cast<float>(img.pixels[o]) / 255.0f;
                    float g = static_cast<float>(img.pixels[o + 1]) / 255.0f;
                    float b = static_cast<float>(img.pixels[o + 2]) / 255.0f;
                    const float a = static_cast<float>(img.pixels[o + 3]) / 255.0f;
                    if (srgb) { r = srgb_to_lin(r); g = srgb_to_lin(g); b = srgb_to_lin(b); }
                    acc[0] += r; acc[1] += g; acc[2] += b; acc[3] += a;
                    ++count;
                }
            }
            const float inv = 1.0f / static_cast<float>(std::max(1u, count));
            const std::size_t d = (static_cast<std::size_t>(y) * w + x) * 4u;
            out->rgba[d] = acc[0] * inv;
            out->rgba[d + 1] = acc[1] * inv;
            out->rgba[d + 2] = acc[2] * inv;
            out->rgba[d + 3] = acc[3] * inv;
        }
    }
    return out;
}

std::shared_ptr<const RasterTex> load_cached_raster_tex(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, bool srgb) {
    const std::string key = snap.project_root + "|" + entry.path + "|" + entry.content_hash.hex() + (srgb ? "|s" : "|l");
    {
        const std::lock_guard lock(g_raster_tex_mutex);
        if (const auto it = g_raster_tex_cache.find(key); it != g_raster_tex_cache.end()) {
            it->second.used = ++g_raster_tex_tick;
            return it->second.tex;
        }
    }
    std::string full;
    std::vector<std::uint8_t> bytes;
    if (!resolve_entry_file(snap, entry.path, full) || !platform::read_file(full, bytes)) return nullptr;
    std::shared_ptr<const RasterTex> decoded = decode_raster_tex(bytes, srgb);
    {
        const std::lock_guard lock(g_raster_tex_mutex);
        store_raster_tex_locked(key, decoded);
    }
    return decoded;
}

std::shared_ptr<const RasterTex> load_cached_embedded_tex(const core::Sha256& model_hash, std::size_t idx,
                                                          std::span<const std::uint8_t> bytes, bool srgb) {
    const std::string key = "emb|" + model_hash.hex() + "|" + std::to_string(idx) + (srgb ? "|s" : "|l");
    {
        const std::lock_guard lock(g_raster_tex_mutex);
        if (const auto it = g_raster_tex_cache.find(key); it != g_raster_tex_cache.end()) {
            it->second.used = ++g_raster_tex_tick;
            return it->second.tex;
        }
    }
    std::shared_ptr<const RasterTex> decoded = decode_raster_tex(bytes, srgb);
    {
        const std::lock_guard lock(g_raster_tex_mutex);
        store_raster_tex_locked(key, decoded);
    }
    return decoded;
}

std::array<float, 4> sample_bilinear(const RasterTex& tex, float u, float v) noexcept {
    u -= std::floor(u);
    v -= std::floor(v);
    const float fx = u * static_cast<float>(tex.width) - 0.5f;
    const float fy = v * static_cast<float>(tex.height) - 0.5f;
    const int x0 = core::saturate_cast<int>(std::floor(fx));
    const int y0 = core::saturate_cast<int>(std::floor(fy));
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const auto wrap = [](int i, std::uint32_t n) noexcept -> std::uint32_t {
        const int ni = static_cast<int>(n);
        int r = i % ni;
        if (r < 0) r += ni;
        return static_cast<std::uint32_t>(r);
    };
    const std::uint32_t ax = wrap(x0, tex.width), bx = wrap(x0 + 1, tex.width);
    const std::uint32_t ay = wrap(y0, tex.height), by = wrap(y0 + 1, tex.height);
    const auto px = [&](std::uint32_t x, std::uint32_t y) noexcept {
        return &tex.rgba[(static_cast<std::size_t>(y) * tex.width + x) * 4u];
    };
    const float* p00 = px(ax, ay);
    const float* p10 = px(bx, ay);
    const float* p01 = px(ax, by);
    const float* p11 = px(bx, by);
    const float w00 = (1.0f - tx) * (1.0f - ty);
    const float w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty;
    const float w11 = tx * ty;
    return {
        p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11,
        p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11,
        p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11,
        p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11};
}

struct RasterMaterial {
    V3 base_color{0.76f, 0.78f, 0.80f};
    float base_alpha = 1.0f;
    V3 emissive{0.0f, 0.0f, 0.0f};
    float metallic = 0.0f;
    float roughness = 1.0f - renderer::kDefaultSmoothness;
    float cutoff = 0.5f;
    bool alpha_clip = false;
    bool unlit = false;
    bool double_sided = false;
    bool vertex_colors = false;
    std::array<float, 4> uv_st{1.0f, 1.0f, 0.0f, 0.0f};
    std::shared_ptr<const RasterTex> base_tex;
};

struct DrawMesh {
    const assets::MeshPrimitive* prim = nullptr;
    scene::Mat4 world{};
    RasterMaterial mat;
};

bool read_vec4_json(const Value* v, std::array<float, 4>& out) noexcept {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return false;
    const auto& a = v->as_array();
    if (!a[0].is_number() || !a[1].is_number() || !a[2].is_number()) return false;
    out[0] = static_cast<float>(a[0].as_double());
    out[1] = static_cast<float>(a[1].as_double());
    out[2] = static_cast<float>(a[2].as_double());
    out[3] = a.size() >= 4 && a[3].is_number() ? static_cast<float>(a[3].as_double()) : 1.0f;
    return true;
}

bool parse_material_json_file(const ThumbDbSnapshot& snap, const ThumbAssetEntry& mat_entry, RasterMaterial& out,
                              std::vector<std::pair<std::string, const ThumbAssetEntry*>>* deps_out) {
    std::string full, text;
    if (!resolve_entry_file(snap, mat_entry.path, full) || !platform::read_text(full, text)) return false;
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(platform::without_utf8_bom(text), doc, perr) || doc.type() != Type::Object) return false;
    renderer::link_material_types();
    renderer::MaterialAsset asset;
    std::string aerr;
    if (asset.from_json(doc, aerr)) {
        const renderer::GpuMaterial gm = asset.record();
        out.base_color = {gm.base_color[0], gm.base_color[1], gm.base_color[2]};
        out.base_alpha = gm.base_color[3];
        out.emissive = {gm.emission_color[0], gm.emission_color[1], gm.emission_color[2]};
        out.metallic = std::clamp(gm.metallic, 0.0f, 1.0f);
        out.roughness = std::clamp(1.0f - gm.smoothness, 0.045f, 1.0f);
        out.cutoff = gm.alpha_cutoff;
        for (std::size_t i = 0; i < 4; ++i) out.uv_st[i] = gm.tiling_offset[i];
        out.unlit = (gm.flags & renderer::kUnlit) != 0;
        out.alpha_clip = (gm.flags & renderer::kAlphaClip) != 0;
        out.double_sided = (gm.flags & renderer::kDoubleSided) != 0;
    } else if (const Value* props = doc.find("properties"); props != nullptr && props->type() == Type::Object) {
        std::array<float, 4> c{};
        if (read_vec4_json(props->find("_BaseColor"), c) || read_vec4_json(props->find("_Color"), c) || read_vec4_json(props->find("_Tint"), c)) {
            out.base_color = {c[0], c[1], c[2]};
            out.base_alpha = c[3];
        }
        if (read_vec4_json(props->find("_EmissionColor"), c) || read_vec4_json(props->find("_EmissiveColor"), c)) out.emissive = {c[0], c[1], c[2]};
        if (read_vec4_json(props->find("_BaseMap_ST"), c)) out.uv_st = c;
        if (const Value* m = props->find("_Metallic"); m != nullptr && m->is_number()) out.metallic = std::clamp(static_cast<float>(m->as_double()), 0.0f, 1.0f);
        if (const Value* sm = props->find("_Smoothness"); sm != nullptr && sm->is_number()) out.roughness = std::clamp(1.0f - static_cast<float>(sm->as_double()), 0.045f, 1.0f);
        if (const Value* cut = props->find("_Cutoff"); cut != nullptr && cut->is_number()) out.cutoff = std::clamp(static_cast<float>(cut->as_double()), 0.0f, 1.0f);
        if (const Value* ac = props->find("_AlphaClip"); ac != nullptr && ac->type() == Type::Bool) out.alpha_clip = ac->as_bool();
        if (const Value* sh = doc.find("shader"); sh != nullptr && sh->type() == Type::String) out.unlit = sh->as_string() == "Unlit" || sh->as_string() == "ParticlesUnlit";
    }
    std::vector<std::pair<std::string, const ThumbAssetEntry*>> tex_slots;
    if (const Value* tex = doc.find("textures"); tex != nullptr && tex->type() == Type::Object) {
        for (const auto& [k, v] : tex->as_object()) {
            if (v.type() != Type::String || v.as_string().empty()) continue;
            const ThumbAssetEntry* te = snap.find_texture_ref(v.as_string());
            tex_slots.emplace_back(k, te);
        }
    }
    std::sort(tex_slots.begin(), tex_slots.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const auto pick_slot = [&](std::string_view slot) -> const ThumbAssetEntry* {
        for (const auto& [k, te] : tex_slots) if (k == slot && te != nullptr) return te;
        return nullptr;
    };
    const ThumbAssetEntry* base_e = pick_slot("_BaseMap");
    if (base_e == nullptr) base_e = pick_slot("Base_Map");
    if (base_e == nullptr) base_e = pick_slot("_DiffuseMap");
    if (base_e == nullptr) base_e = pick_slot("Diffuse_Map");
    if (base_e == nullptr) base_e = pick_slot("_MainTex");
    if (base_e == nullptr) {
        for (const auto& [k, te] : tex_slots) {
            if (te == nullptr) continue;
            if (k.find("Bump") != std::string::npos || k.find("Normal") != std::string::npos || k.find("Metallic") != std::string::npos ||
                k.find("Spec") != std::string::npos || k.find("Rough") != std::string::npos || k.find("Emission") != std::string::npos ||
                k.find("Emissive") != std::string::npos || k.find("Occlusion") != std::string::npos || k.find("Mask") != std::string::npos ||
                k.find("Detail") != std::string::npos) continue;
            base_e = te;
            break;
        }
    }
    if (base_e != nullptr) out.base_tex = load_cached_raster_tex(snap, *base_e, true);
    if (deps_out != nullptr) *deps_out = std::move(tex_slots);
    return true;
}

bool load_model_entry(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, assets::Model& out) {
    std::vector<std::uint8_t> bytes;
    if (entry.imported && !entry.intermediate_model.empty() && platform::read_file(entry.intermediate_model, bytes) && assets::deserialize_model(bytes, out)) return true;
    bytes.clear();
    std::string full, err;
    return resolve_entry_file(snap, entry.path, full) && platform::read_file(full, bytes) && assets::load_model_source(bytes, full, out, err);
}

scene::Mat4 node_world_matrix(const assets::Model& m, int node_idx) noexcept {
    std::vector<int> chain;
    for (int cur = node_idx, guard = 0; cur >= 0 && static_cast<std::size_t>(cur) < m.nodes.size() && guard < 128; cur = m.nodes[static_cast<std::size_t>(cur)].parent, ++guard) {
        chain.push_back(cur);
    }
    scene::Mat4 world = scene::Mat4::identity();
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const assets::NodeData& n = m.nodes[static_cast<std::size_t>(*it)];
        const scene::Mat4 local = scene::Mat4::trs(
            schema::Vec3{n.translation.x, n.translation.y, n.translation.z},
            schema::Quat{n.rotation.x, n.rotation.y, n.rotation.z, n.rotation.w},
            schema::Vec3{n.scale.x, n.scale.y, n.scale.z});
        world = world * local;
    }
    return world;
}

// Resolves an embedded or external texture referenced by an imported Model material.
std::shared_ptr<const RasterTex> resolve_model_tex(const ThumbDbSnapshot& snap, const core::Sha256& model_hash,
                                                   const assets::Model& model, std::string_view model_dir,
                                                   std::string_view image_ref) {
    if (image_ref.empty()) return nullptr;
    if (image_ref.starts_with("embedded:")) {
        std::size_t idx = 0;
        for (const char c : image_ref.substr(9)) {
            if (c < '0' || c > '9') return nullptr;
            idx = idx * 10u + static_cast<std::size_t>(c - '0');
        }
        if (idx < model.embedded_images.size()) {
            return load_cached_embedded_tex(model_hash, idx, model.embedded_images[idx], true);
        }
        return nullptr;
    }
    if (const ThumbAssetEntry* te = snap.find_texture_ref(image_ref, model_dir)) {
        return load_cached_raster_tex(snap, *te, true);
    }
    return nullptr;
}

RasterMaterial raster_material_from_model(const ThumbDbSnapshot& snap, const core::Sha256& model_hash,
                                          const assets::Model& model, std::string_view model_dir, int mat_index) {
    RasterMaterial out;
    if (mat_index < 0 || static_cast<std::size_t>(mat_index) >= model.materials.size()) return out;
    const assets::MaterialData& md = model.materials[static_cast<std::size_t>(mat_index)];
    out.base_color = {md.base_color.x, md.base_color.y, md.base_color.z};
    out.base_alpha = md.base_color.w;
    out.emissive = {md.emissive.x, md.emissive.y, md.emissive.z};
    out.metallic = std::clamp(md.metallic, 0.0f, 1.0f);
    out.roughness = std::clamp(md.roughness, 0.045f, 1.0f);
    out.cutoff = md.alpha_cutoff;
    out.alpha_clip = md.alpha == assets::MaterialData::Alpha::Mask;
    out.unlit = md.unlit;
    out.double_sided = md.double_sided;
    out.vertex_colors = md.vertex_colors;
    out.uv_st = {md.base_color_texture.uv_scale.x, md.base_color_texture.uv_scale.y,
                 md.base_color_texture.uv_offset.x, md.base_color_texture.uv_offset.y};
    out.base_tex = resolve_model_tex(snap, model_hash, model, model_dir, md.base_color_texture.image);
    return out;
}

// Hashes a model's import identity and snapshot dependencies without loading the model file.
void hash_model_snapshot(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, core::Sha256Stream& hs) {
    hash_u32(hs, assets::kModelImporterVersion);
    hash_u32(hs, entry.importer_version);
    hash_u32(hs, entry.key_version);
    hash_u32(hs, (entry.imported ? 1u : 0u) | (entry.import_settings_known ? 2u : 0u));
    hash_tag(hs, entry.import_settings);
    hash_sha(hs, entry.content_hash);
    std::vector<std::string> deps = entry.dependencies;
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    const std::string model_dir = parent_rel(entry.path);
    for (const std::string& dep : deps) {
        hash_tag(hs, dep);
        if (const auto it = snap.all_hashes.find(dep); it != snap.all_hashes.end()) {
            hash_sha(hs, it->second);
        } else if (const ThumbAssetEntry* te = snap.find_texture_ref(dep, model_dir)) {
            hash_tag(hs, te->path);
            hash_sha(hs, te->content_hash);
        } else {
            hash_tag(hs, "missing");
        }
    }
}

void hash_material_snapshot(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, core::Sha256Stream& hs,
                            std::vector<std::pair<std::string, std::string>>* tex_slots_out = nullptr) {
    hash_sha(hs, entry.content_hash);
    std::string full, text;
    if (!resolve_entry_file(snap, entry.path, full) || !platform::read_text(full, text)) return;
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(platform::without_utf8_bom(text), doc, perr) || doc.type() != Type::Object) return;
    std::vector<std::pair<std::string, std::string>> raw_slots;
    if (const Value* tex = doc.find("textures"); tex != nullptr && tex->type() == Type::Object) {
        for (const auto& [k, v] : tex->as_object()) {
            if (v.type() == Type::String && !v.as_string().empty()) raw_slots.emplace_back(k, v.as_string());
        }
    }
    std::sort(raw_slots.begin(), raw_slots.end());
    for (const auto& [slot, ref] : raw_slots) {
        hash_tag(hs, slot);
        if (const ThumbAssetEntry* te = snap.find_texture_ref(ref)) {
            hash_tag(hs, te->path);
            hash_sha(hs, te->content_hash);
            if (tex_slots_out != nullptr) tex_slots_out->emplace_back(slot, te->path);
        } else {
            hash_tag(hs, ref);
        }
    }
}

core::Sha256 hash_document_memory(const scene::Document& doc) {
    core::Sha256Stream hs;
    for (const auto& [name, v] : doc.singletons()) {
        hs.update(name);
        hs.update(core::json::write(v));
    }
    for (const scene::LocalId id : doc.roots()) hs.update(core::json::write(doc.entity_json(id)));
    return hs.finish();
}

assets::MeshPrimitive make_unit_cube() {
    assets::MeshPrimitive p;
    p.name = "cube";
    struct Face { float n[3]; float v[4][3]; };
    static constexpr Face kFaces[6] = {
        {{0, 0, 1}, {{-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}}},
        {{0, 0, -1}, {{0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}}},
        {{1, 0, 0}, {{0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}},
        {{-1, 0, 0}, {{-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f}}},
        {{0, 1, 0}, {{-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}}},
        {{0, -1, 0}, {{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f}}}};
    static constexpr float kUv[4][2] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
    for (const Face& f : kFaces) {
        const auto base = static_cast<std::uint32_t>(p.positions.size());
        for (int i = 0; i < 4; ++i) {
            p.positions.push_back({f.v[i][0], f.v[i][1], f.v[i][2]});
            p.normals.push_back({f.n[0], f.n[1], f.n[2]});
            p.uv0.push_back({kUv[i][0], kUv[i][1]});
        }
        p.indices.insert(p.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    p.bounds_min = {-0.5f, -0.5f, -0.5f};
    p.bounds_max = {0.5f, 0.5f, 0.5f};
    return p;
}

assets::MeshPrimitive make_unit_sphere() {
    assets::MeshPrimitive p;
    p.name = "sphere";
    constexpr int kStacks = 14, kSlices = 22;
    for (int y = 0; y <= kStacks; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(kStacks);
        const float phi = v * kPi;
        const float sp = std::sin(phi), cp = std::cos(phi);
        for (int x = 0; x <= kSlices; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(kSlices);
            const float theta = u * 2.0f * kPi;
            const float nx = sp * std::cos(theta), ny = cp, nz = sp * std::sin(theta);
            p.positions.push_back({nx * 0.5f, ny * 0.5f, nz * 0.5f});
            p.normals.push_back({nx, ny, nz});
            p.uv0.push_back({u, v});
        }
    }
    const std::uint32_t stride = static_cast<std::uint32_t>(kSlices + 1);
    for (int y = 0; y < kStacks; ++y) {
        for (int x = 0; x < kSlices; ++x) {
            const std::uint32_t i0 = static_cast<std::uint32_t>(y) * stride + static_cast<std::uint32_t>(x);
            const std::uint32_t i1 = i0 + 1u;
            const std::uint32_t i2 = i0 + stride;
            const std::uint32_t i3 = i2 + 1u;
            p.indices.insert(p.indices.end(), {i0, i2, i1, i1, i2, i3});
        }
    }
    p.bounds_min = {-0.5f, -0.5f, -0.5f};
    p.bounds_max = {0.5f, 0.5f, 0.5f};
    return p;
}

assets::MeshPrimitive make_unit_plane() {
    assets::MeshPrimitive p;
    p.name = "plane";
    p.positions = {{-0.5f, 0.0f, 0.5f}, {0.5f, 0.0f, 0.5f}, {0.5f, 0.0f, -0.5f}, {-0.5f, 0.0f, -0.5f}};
    p.normals = {{0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}};
    p.uv0 = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
    p.indices = {0, 1, 2, 0, 2, 3};
    p.bounds_min = {-0.5f, 0.0f, -0.5f};
    p.bounds_max = {0.5f, 0.0f, 0.5f};
    return p;
}

assets::MeshPrimitive make_unit_cylinder() {
    assets::MeshPrimitive p;
    p.name = "cylinder";
    constexpr int kSegs = 20;
    for (int i = 0; i <= kSegs; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(kSegs);
        const float a = u * 2.0f * kPi;
        const float cx = std::cos(a), sz = std::sin(a);
        p.positions.push_back({cx * 0.5f, -0.5f, sz * 0.5f});
        p.normals.push_back({cx, 0.0f, sz});
        p.uv0.push_back({u, 1.0f});
        p.positions.push_back({cx * 0.5f, 0.5f, sz * 0.5f});
        p.normals.push_back({cx, 0.0f, sz});
        p.uv0.push_back({u, 0.0f});
    }
    for (int i = 0; i < kSegs; ++i) {
        const std::uint32_t b = static_cast<std::uint32_t>(i * 2);
        p.indices.insert(p.indices.end(), {b, b + 2, b + 3, b, b + 3, b + 1});
    }
    const std::uint32_t top_c = static_cast<std::uint32_t>(p.positions.size());
    p.positions.push_back({0.0f, 0.5f, 0.0f});
    p.normals.push_back({0.0f, 1.0f, 0.0f});
    p.uv0.push_back({0.5f, 0.5f});
    for (int i = 0; i <= kSegs; ++i) {
        const float a = static_cast<float>(i) / static_cast<float>(kSegs) * 2.0f * kPi;
        p.positions.push_back({std::cos(a) * 0.5f, 0.5f, std::sin(a) * 0.5f});
        p.normals.push_back({0.0f, 1.0f, 0.0f});
        p.uv0.push_back({0.5f + std::cos(a) * 0.5f, 0.5f + std::sin(a) * 0.5f});
    }
    for (int i = 0; i < kSegs; ++i) {
        p.indices.insert(p.indices.end(), {top_c, top_c + 1u + static_cast<std::uint32_t>(i + 1), top_c + 1u + static_cast<std::uint32_t>(i)});
    }
    p.bounds_min = {-0.5f, -0.5f, -0.5f};
    p.bounds_max = {0.5f, 0.5f, 0.5f};
    return p;
}

const assets::MeshPrimitive* builtin_primitive(std::string_view name) {
    static const assets::MeshPrimitive kCube = make_unit_cube();
    static const assets::MeshPrimitive kSphere = make_unit_sphere();
    static const assets::MeshPrimitive kPlane = make_unit_plane();
    static const assets::MeshPrimitive kCylinder = make_unit_cylinder();
    const std::string low = lower_ascii(name);
    if (low == "cube" || low == "box") return &kCube;
    if (low == "sphere" || low == "capsule") return &kSphere;
    if (low == "plane" || low == "quad") return &kPlane;
    if (low == "cylinder") return &kCylinder;
    return nullptr;
}

V3 transform_pt(const scene::Mat4& m, const V3& p) noexcept {
    return {
        m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3),
        m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3),
        m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3)};
}

// Cofactor matrix of the upper 3x3 linear block for accurate normal transformation under non-uniform scale.
struct NormalMat3 {
    float c[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    V3 apply(const V3& n) const noexcept {
        return {
            c[0] * n.x + c[1] * n.y + c[2] * n.z,
            c[3] * n.x + c[4] * n.y + c[5] * n.z,
            c[6] * n.x + c[7] * n.y + c[8] * n.z};
    }
};

NormalMat3 normal_matrix_of(const scene::Mat4& m) noexcept {
    const float a00 = m.at(0, 0), a01 = m.at(0, 1), a02 = m.at(0, 2);
    const float a10 = m.at(1, 0), a11 = m.at(1, 1), a12 = m.at(1, 2);
    const float a20 = m.at(2, 0), a21 = m.at(2, 1), a22 = m.at(2, 2);
    NormalMat3 nm;
    nm.c[0] = a11 * a22 - a12 * a21;
    nm.c[1] = a12 * a20 - a10 * a22;
    nm.c[2] = a10 * a21 - a11 * a20;
    nm.c[3] = a02 * a21 - a01 * a22;
    nm.c[4] = a00 * a22 - a02 * a20;
    nm.c[5] = a01 * a20 - a00 * a21;
    nm.c[6] = a01 * a12 - a02 * a11;
    nm.c[7] = a02 * a10 - a00 * a12;
    nm.c[8] = a00 * a11 - a01 * a10;
    return nm;
}

V3 env_studio(const V3& d, float rough) noexcept {
    const float t = std::clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    const V3 ground{0.10f, 0.11f, 0.13f};
    const V3 horizon{0.34f, 0.37f, 0.42f};
    const V3 zenith{0.50f, 0.62f, 0.78f};
    const V3 sky = t < 0.5f ? lerp3(ground, horizon, t * 2.0f) : lerp3(horizon, zenith, (t - 0.5f) * 2.0f);
    const V3 key_dir = norm3({0.58f, 0.72f, 0.40f});
    const float sun = std::max(0.0f, dot3(d, key_dir));
    const float gloss = std::pow(sun, std::max(4.0f, (1.0f - rough) * 96.0f)) * (1.2f - rough * 0.8f);
    return sky + V3{1.0f, 0.96f, 0.90f} * gloss;
}

V3 shade_pbr(const RasterMaterial& m, const V3& albedo, const V3& n, const V3& view_dir) noexcept {
    if (m.unlit) return albedo + m.emissive;
    const float rough = m.roughness;
    const float a2 = rough * rough * rough * rough;
    const float ndv = std::max(0.001f, dot3(n, view_dir));
    const V3 f0 = lerp3({0.04f, 0.04f, 0.04f}, albedo, m.metallic);
    const V3 diff_albedo = albedo * (1.0f - m.metallic);
    const auto light = [&](const V3& ldir, const V3& lcol) noexcept -> V3 {
        const float ndl = std::max(0.0f, dot3(n, ldir));
        if (ndl <= 0.0f) return {};
        const V3 hv = norm3(ldir + view_dir);
        const float ndh = std::max(0.0f, dot3(n, hv));
        const float vdh = std::max(0.0f, dot3(view_dir, hv));
        const float denom = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float D = a2 / std::max(1e-5f, kPi * denom * denom);
        const float k = (rough + 1.0f) * (rough + 1.0f) * 0.125f;
        const float gv = ndv / (ndv * (1.0f - k) + k);
        const float gl = ndl / (ndl * (1.0f - k) + k);
        const float omv = 1.0f - vdh;
        const float fres = omv * omv * omv * omv * omv;
        const V3 F = f0 + (V3{1.0f, 1.0f, 1.0f} - f0) * fres;
        const V3 spec = F * (D * gv * gl / std::max(1e-4f, 4.0f * ndv * ndl));
        const V3 kd = (V3{1.0f, 1.0f, 1.0f} - F) * (1.0f - m.metallic);
        return (kd * diff_albedo * (1.0f / kPi) + spec) * lcol * ndl;
    };
    static const V3 kKeyDir = norm3({0.58f, 0.72f, 0.40f});
    static const V3 kFillDir = norm3({-0.65f, 0.25f, 0.68f});
    static const V3 kRimDir = norm3({-0.25f, 0.45f, -0.86f});
    V3 color = light(kKeyDir, {2.4f, 2.32f, 2.20f});
    color = color + light(kFillDir, {0.65f, 0.78f, 0.96f});
    color = color + light(kRimDir, {0.50f, 0.56f, 0.68f});
    const V3 refl = norm3(n * (2.0f * dot3(n, view_dir)) - view_dir);
    const float om = 1.0f - ndv;
    const float fres_env = om * om * om * om * om;
    const V3 F_env = f0 + (V3{std::max(1.0f - rough, f0.x), std::max(1.0f - rough, f0.y), std::max(1.0f - rough, f0.z)} - f0) * fres_env;
    color = color + diff_albedo * env_studio(n, 1.0f) * 0.42f + F_env * env_studio(refl, rough) * 0.65f;
    return color + m.emissive;
}

bool rasterize_scene(const std::vector<DrawMesh>& draws, std::uint32_t size, std::vector<std::uint8_t>& out_rgba, const FigureView* from = nullptr) {
    if (draws.empty() || size == 0) return false;
    V3 bmin{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    V3 bmax{-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
    std::size_t total_tris = 0;
    std::size_t total_verts = 0;
    for (const DrawMesh& d : draws) {
        if (d.prim == nullptr || d.prim->positions.empty() || d.prim->indices.size() < 3) continue;
        total_tris += d.prim->indices.size() / 3;
        total_verts += d.prim->positions.size();
        for (const assets::Vec3& p : d.prim->positions) {
            const V3 w = transform_pt(d.world, {p.x, p.y, p.z});
            if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z)) continue;
            bmin = {std::min(bmin.x, w.x), std::min(bmin.y, w.y), std::min(bmin.z, w.z)};
            bmax = {std::max(bmax.x, w.x), std::max(bmax.y, w.y), std::max(bmax.z, w.z)};
        }
    }
    if (total_tris == 0 || bmin.x > bmax.x) return false;

    const V3 center = from != nullptr ? V3{from->x, from->y, from->z} : (bmin + bmax) * 0.5f;
    const V3 half = (bmax - bmin) * 0.5f;
    const float radius = from != nullptr ? std::max(1e-3f, from->height * 0.5f) : std::max(1e-4f, len3(half));

    // Fixed three-quarter neutral studio camera framing the tight projected bounds.
    const V3 view_back = from != nullptr ? V3{std::sin(from->yaw) * std::cos(from->pitch), std::sin(from->pitch), std::cos(from->yaw) * std::cos(from->pitch)} : norm3({0.58f, 0.42f, 0.70f});
    const V3 cam_right = norm3(cross3({0.0f, 1.0f, 0.0f}, view_back));
    const V3 cam_up = cross3(view_back, cam_right);
    const V3 cam_fwd = view_back * -1.0f;
    constexpr float kFovY = 36.0f * (kPi / 180.0f);
    const float tan_half = std::tan(kFovY * 0.5f);

    float req_dist = radius / tan_half;
    const auto fit_point = [&](const V3& w) {
        const V3 rel = w - center;
        const float px = std::fabs(dot3(rel, cam_right));
        const float py = std::fabs(dot3(rel, cam_up));
        const float pz = dot3(rel, view_back);  // positive toward camera
        const float need = std::max(px, py) / (tan_half * 0.84f) + pz;
        req_dist = std::max(req_dist, need);
    };
    if (from != nullptr) {
        req_dist = radius / (tan_half * 0.9f);
    } else if (total_verts <= 32'000) {
        for (const DrawMesh& d : draws) {
            if (d.prim == nullptr) continue;
            for (const assets::Vec3& p : d.prim->positions) fit_point(transform_pt(d.world, {p.x, p.y, p.z}));
        }
    } else {
        for (int c = 0; c < 8; ++c) {
            fit_point({(c & 1) ? bmax.x : bmin.x, (c & 2) ? bmax.y : bmin.y, (c & 4) ? bmax.z : bmin.z});
        }
    }
    if (from == nullptr) req_dist = std::max(req_dist, radius * 1.35f);
    const V3 eye = center + view_back * req_dist;
    const float z_near = from != nullptr ? req_dist * 0.02f : std::max(1e-4f, req_dist - radius * 2.5f);

    const std::uint32_t ss = size <= 192u ? 2u : 1u;
    const std::uint32_t rw = size * ss, rh = size * ss;
    std::vector<V3> color_buf(static_cast<std::size_t>(rw) * rh);
    std::vector<float> z_buf(static_cast<std::size_t>(rw) * rh, std::numeric_limits<float>::max());
    for (std::uint32_t y = 0; y < rh; ++y) {
        const float ty = rh > 1 ? static_cast<float>(y) / static_cast<float>(rh - 1) : 0.0f;
        const V3 bg = lerp3({0.030f, 0.035f, 0.044f}, {0.015f, 0.017f, 0.022f}, ty);
        for (std::uint32_t x = 0; x < rw; ++x) color_buf[static_cast<std::size_t>(y) * rw + x] = bg;
    }
    // the ground of a posed figure: a line every half metre that stands still while the figure travels
    if (from != nullptr) for (std::uint32_t y = 0; y < rh; ++y) for (std::uint32_t x = 0; x < rw; ++x) {
        const float tx = (static_cast<float>(x) + 0.5f) / static_cast<float>(rw) * 2 - 1, ty = 1 - (static_cast<float>(y) + 0.5f) / static_cast<float>(rh) * 2;
        const V3 ray = cam_fwd + cam_right * (tx * tan_half) + cam_up * (ty * tan_half);
        const float t = (from->ground - eye.y) / ray.y;
        if (!(t > z_near)) continue;
        const float gx = eye.x + ray.x * t, gz = eye.z + ray.z * t, texel = 2 * tan_half * t / static_cast<float>(rw), slope = std::max(0.05f, std::fabs(ray.y));
        const float away = std::hypot(gx - center.x, gz - center.z) / (radius * 3);
        if (away >= 1) continue;
        const float line_x = std::fabs(gx * 2 - std::round(gx * 2)) / 2, line_z = std::fabs(gz * 2 - std::round(gz * 2)) / 2;
        const float on = std::max(std::clamp(1.5f - line_x / texel, 0.0f, 1.0f), std::clamp(1.5f - line_z * slope / texel, 0.0f, 1.0f));
        V3& c = color_buf[static_cast<std::size_t>(y) * rw + x];
        c = c + V3{0.012f, 0.014f, 0.018f} * (1 - away) + V3{0.05f, 0.055f, 0.065f} * (on * (1 - away));
    }

    const float half_w = static_cast<float>(rw) * 0.5f;
    const float half_h = static_cast<float>(rh) * 0.5f;
    const float proj_scale = half_h / tan_half;
    const std::size_t tri_step = total_tris > kMaxRasterTriangles ? (total_tris + kMaxRasterTriangles - 1) / kMaxRasterTriangles : 1;

    struct ProjV {
        float sx = 0, sy = 0, inv_z = 0, cam_z = 0;
        V3 world, normal;
        float u = 0, v = 0;
        V3 color{1.0f, 1.0f, 1.0f};
        bool valid = false;
    };
    std::vector<ProjV> projected;

    for (const DrawMesh& d : draws) {
        if (d.prim == nullptr || d.prim->positions.empty() || d.prim->indices.size() < 3) continue;
        const assets::MeshPrimitive& prim = *d.prim;
        const NormalMat3 nm = normal_matrix_of(d.world);
        const bool has_normals = prim.normals.size() == prim.positions.size();
        const bool has_uv0 = prim.uv0.size() == prim.positions.size();
        const bool has_colors = d.mat.vertex_colors && prim.colors.size() == prim.positions.size();

        projected.resize(prim.positions.size());
        for (std::size_t i = 0; i < prim.positions.size(); ++i) {
            const assets::Vec3& p = prim.positions[i];
            const V3 wp = transform_pt(d.world, {p.x, p.y, p.z});
            const V3 rel = wp - eye;
            const float cz = dot3(rel, cam_fwd);
            ProjV& pv = projected[i];
            if (cz <= z_near || !std::isfinite(cz)) { pv.valid = false; continue; }
            const float inv_z = 1.0f / cz;
            pv.sx = half_w + dot3(rel, cam_right) * proj_scale * inv_z;
            pv.sy = half_h - dot3(rel, cam_up) * proj_scale * inv_z;
            pv.inv_z = inv_z;
            pv.cam_z = cz;
            pv.world = wp;
            pv.normal = has_normals ? norm3(nm.apply({prim.normals[i].x, prim.normals[i].y, prim.normals[i].z})) : V3{0.0f, 1.0f, 0.0f};
            if (has_uv0) {
                pv.u = prim.uv0[i].x * d.mat.uv_st[0] + d.mat.uv_st[2];
                pv.v = prim.uv0[i].y * d.mat.uv_st[1] + d.mat.uv_st[3];
            } else {
                pv.u = pv.v = 0.0f;
            }
            pv.color = has_colors ? V3{prim.colors[i].x, prim.colors[i].y, prim.colors[i].z} : V3{1.0f, 1.0f, 1.0f};
            pv.valid = true;
        }

        const std::size_t n_tris = prim.indices.size() / 3;
        for (std::size_t t = 0; t < n_tris; t += tri_step) {
            const std::uint32_t i0 = prim.indices[t * 3];
            const std::uint32_t i1 = prim.indices[t * 3 + 1];
            const std::uint32_t i2 = prim.indices[t * 3 + 2];
            if (i0 >= projected.size() || i1 >= projected.size() || i2 >= projected.size()) continue;
            const ProjV& v0 = projected[i0];
            const ProjV& v1 = projected[i1];
            const ProjV& v2 = projected[i2];
            if (!v0.valid || !v1.valid || !v2.valid) continue;

            // Screen-space signed area (y points down; CCW in right-handed camera has area < 0).
            float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v2.sx - v0.sx) * (v1.sy - v0.sy);
            if (std::fabs(area) < 1e-4f) continue;
            const bool back_face = area > 0.0f;
            if (back_face && !d.mat.double_sided) continue;

            const float min_xf = std::min({v0.sx, v1.sx, v2.sx});
            const float max_xf = std::max({v0.sx, v1.sx, v2.sx});
            const float min_yf = std::min({v0.sy, v1.sy, v2.sy});
            const float max_yf = std::max({v0.sy, v1.sy, v2.sy});
            if (max_xf < 0.0f || min_xf >= static_cast<float>(rw) || max_yf < 0.0f || min_yf >= static_cast<float>(rh)) continue;

            const int x0 = std::max(0, core::saturate_cast<int>(std::floor(min_xf)));
            const int x1 = std::min(static_cast<int>(rw) - 1, core::saturate_cast<int>(std::ceil(max_xf)));
            const int y0 = std::max(0, core::saturate_cast<int>(std::floor(min_yf)));
            const int y1 = std::min(static_cast<int>(rh) - 1, core::saturate_cast<int>(std::ceil(max_yf)));
            const float inv_area = 1.0f / area;

            V3 flat_n{0.0f, 1.0f, 0.0f};
            if (!has_normals) {
                flat_n = norm3(cross3(v1.world - v0.world, v2.world - v0.world));
                if (back_face) flat_n = flat_n * -1.0f;
            }

            for (int y = y0; y <= y1; ++y) {
                const float py = static_cast<float>(y) + 0.5f;
                for (int x = x0; x <= x1; ++x) {
                    const float px = static_cast<float>(x) + 0.5f;
                    const float e0 = (v2.sx - v1.sx) * (py - v1.sy) - (v2.sy - v1.sy) * (px - v1.sx);
                    const float e1 = (v0.sx - v2.sx) * (py - v2.sy) - (v0.sy - v2.sy) * (px - v2.sx);
                    const float e2 = (v1.sx - v0.sx) * (py - v0.sy) - (v1.sy - v0.sy) * (px - v0.sx);
                    if (back_face ? (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) : (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f)) continue;

                    const float w0 = e0 * inv_area;
                    const float w1 = e1 * inv_area;
                    const float w2 = 1.0f - w0 - w1;
                    const float inv_z = w0 * v0.inv_z + w1 * v1.inv_z + w2 * v2.inv_z;
                    if (inv_z <= 0.0f) continue;
                    const float z = 1.0f / inv_z;
                    const std::size_t idx = static_cast<std::size_t>(y) * rw + static_cast<std::size_t>(x);
                    if (z >= z_buf[idx]) continue;

                    const float p0 = w0 * v0.inv_z * z;
                    const float p1 = w1 * v1.inv_z * z;
                    const float p2 = 1.0f - p0 - p1;

                    V3 albedo = d.mat.base_color;
                    float alpha = d.mat.base_alpha;
                    if (has_colors) albedo = albedo * (v0.color * p0 + v1.color * p1 + v2.color * p2);
                    if (d.mat.base_tex) {
                        const float u = v0.u * p0 + v1.u * p1 + v2.u * p2;
                        const float v = v0.v * p0 + v1.v * p1 + v2.v * p2;
                        const auto s = sample_bilinear(*d.mat.base_tex, u, v);
                        albedo = albedo * V3{s[0], s[1], s[2]};
                        alpha *= s[3];
                    }
                    if (d.mat.alpha_clip && alpha < d.mat.cutoff) continue;

                    V3 n = has_normals ? norm3(v0.normal * p0 + v1.normal * p1 + v2.normal * p2) : flat_n;
                    if (back_face && has_normals) n = n * -1.0f;
                    const V3 wp = v0.world * p0 + v1.world * p1 + v2.world * p2;
                    const V3 view_dir = norm3(eye - wp);
                    const V3 shaded = shade_pbr(d.mat, albedo, n, view_dir);
                    if (alpha < 0.99f && !d.mat.alpha_clip) {
                        color_buf[idx] = lerp3(color_buf[idx], shaded, std::clamp(alpha, 0.0f, 1.0f));
                    } else {
                        z_buf[idx] = z;
                        color_buf[idx] = shaded;
                    }
                }
            }
        }
    }

    out_rgba.resize(static_cast<std::size_t>(size) * size * 4u);
    const float inv_ss = 1.0f / static_cast<float>(ss * ss);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            V3 acc{};
            for (std::uint32_t sy = 0; sy < ss; ++sy) {
                for (std::uint32_t sx = 0; sx < ss; ++sx) {
                    acc = acc + color_buf[static_cast<std::size_t>(y * ss + sy) * rw + (x * ss + sx)];
                }
            }
            const V3 mapped = aces(acc * inv_ss);
            const std::size_t o = (static_cast<std::size_t>(y) * size + x) * 4u;
            out_rgba[o] = core::saturate_cast<std::uint8_t>(std::round(lin_to_srgb(mapped.x) * 255.0f));
            out_rgba[o + 1] = core::saturate_cast<std::uint8_t>(std::round(lin_to_srgb(mapped.y) * 255.0f));
            out_rgba[o + 2] = core::saturate_cast<std::uint8_t>(std::round(lin_to_srgb(mapped.z) * 255.0f));
            out_rgba[o + 3] = 255u;
        }
    }
    return true;
}

bool entity_active_in_tree(const scene::Document& doc, scene::LocalId id) {
    for (int guard = 0; id.valid() && guard < 128; ++guard) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) return false;
        if (const auto it = e->components.find("Enabled"); it != e->components.end() && it->second.type() == Type::Object) {
            if (const Value* v = it->second.find("value"); v != nullptr && v->type() == Type::Bool && !v->as_bool()) return false;
            if (const Value* v = it->second.find("enabled"); v != nullptr && v->type() == Type::Bool && !v->as_bool()) return false;
        }
        id = e->parent;
    }
    return true;
}

void hash_prefab_folder(const std::string& project_root, std::string_view rel_path, core::Sha256Stream& h) {
    const std::string dir = platform::join(project_root, rel_path);
    const auto add_file = [&](const std::string& name, const std::string& full) {
        std::vector<std::uint8_t> bytes;
        if (platform::read_file(full, bytes)) {
            hash_tag(h, name);
            h.update(bytes);
        }
    };
    add_file(std::string(rel_path) + "/scene.json", platform::join(dir, "scene.json"));
    const std::string objs = platform::join(dir, "objects");
    std::vector<platform::FileInfo> files;
    if (platform::list_directory(objs, files)) {
        std::sort(files.begin(), files.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& fi : files) {
            if (!fi.directory && !fi.link && fi.name.ends_with(".json")) {
                add_file(std::string(rel_path) + "/objects/" + fi.name, platform::join(objs, fi.name));
            }
        }
    }
}
}  // namespace

const ThumbAssetEntry* ThumbDbSnapshot::find_path(std::string_view path) const noexcept {
    const auto it = by_path.find(path);
    return it == by_path.end() ? nullptr : &entries[it->second];
}

const ThumbAssetEntry* ThumbDbSnapshot::find_id(assets::AssetId id) const noexcept {
    if (!id.valid()) return nullptr;
    const auto it = by_id.find(id.value);
    return it == by_id.end() ? nullptr : &entries[it->second];
}

const ThumbAssetEntry* ThumbDbSnapshot::find_texture_ref(std::string_view ref, std::string_view model_dir) const noexcept {
    if (ref.empty()) return nullptr;
    if (const assets::AssetId id = assets::AssetId::parse(ref); id.valid()) {
        const ThumbAssetEntry* e = find_id(id);
        return e != nullptr && e->kind == assets::Kind::Texture ? e : nullptr;
    }
    std::string_view trimmed = ref;
    if (trimmed.starts_with("asset:")) trimmed.remove_prefix(6);
    if (trimmed.starts_with("assets/")) trimmed.remove_prefix(7);
    if (const ThumbAssetEntry* exact = find_path(trimmed); exact != nullptr && exact->kind == assets::Kind::Texture) return exact;
    if (!model_dir.empty()) {
        const std::string rel = normalize_rel(model_dir, trimmed);
        if (const ThumbAssetEntry* e = find_path(rel); e != nullptr && e->kind == assets::Kind::Texture) return e;
        const std::string_view base = basename_of(trimmed);
        for (const std::string_view sub : {std::string_view(""), std::string_view("Textures"), std::string_view("textures")}) {
            const std::string cand = normalize_rel(sub.empty() ? std::string(model_dir) : std::string(model_dir) + "/" + std::string(sub), base);
            if (const ThumbAssetEntry* e = find_path(cand); e != nullptr && e->kind == assets::Kind::Texture) return e;
        }
    }
    const std::string base_low = lower_ascii(basename_of(trimmed));
    if (const auto it = textures_by_name.find(base_low); it != textures_by_name.end() && !it->second.empty()) {
        return &entries[it->second.front()];
    }
    return nullptr;
}

std::shared_ptr<const ThumbDbSnapshot> build_thumb_db_snapshot(Session& s) {
    assets::Database* db = s.assets();
    if (db == nullptr) return nullptr;
    auto snap = std::make_shared<ThumbDbSnapshot>();
    snap->project_root = s.project_folder();
    snap->resolved_root = s.resolved_root();
    std::string thumbs_dir, err;
    if (s.cache_file("thumbnails", thumbs_dir, err)) snap->thumbs_dir = std::move(thumbs_dir);
    const auto hold = s.asset_lock();
    snap->assets_dir = std::string(db->assets_dir());
    snap->db_revision = db->revision();
    const std::deque<assets::AssetRecord>& recs = db->records();
    snap->entries.reserve(recs.size());
    snap->all_hashes.reserve(recs.size());
    for (const assets::AssetRecord& r : recs) {
        snap->all_hashes.emplace(r.path, r.content_hash);
        const bool is_mat = r.path.ends_with(".material.json");
        if (r.kind != assets::Kind::Texture && r.kind != assets::Kind::Model && !is_mat) continue;
        ThumbAssetEntry e;
        e.id = r.id;
        e.kind = r.kind;
        e.is_material = is_mat;
        e.imported = r.imported;
        e.in_flight = r.in_flight;
        e.import_settings_known = r.import_settings_known;
        e.importer_version = r.importer_version;
        e.key_version = r.key_version;
        e.path = r.path;
        if (r.kind == assets::Kind::Model && r.imported && !r.intermediate_files.empty()) {
            e.intermediate_model = platform::join(r.intermediate_dir, r.intermediate_files[0]);
        }
        e.import_settings = r.import_settings;
        e.content_hash = r.content_hash;
        if (r.kind == assets::Kind::Model) {
            e.dependencies = r.dependencies;
            for (const assets::SubAsset& sub : r.subassets) {
                if (sub.name.starts_with("mesh:") || sub.name.starts_with("material:")) e.subassets.emplace_back(sub.id, sub.name);
            }
        }
        const std::size_t idx = snap->entries.size();
        snap->entries.push_back(std::move(e));
        const ThumbAssetEntry& stored = snap->entries[idx];
        snap->by_path.emplace(stored.path, idx);
        snap->by_id.emplace(stored.id.value, idx);
        for (const auto& [sid, sname] : stored.subassets) snap->subasset_owner.emplace(sid.value, std::pair<std::size_t, std::string>(idx, sname));
        if (stored.kind == assets::Kind::Texture) {
            snap->textures_by_name[lower_ascii(basename_of(stored.path))].push_back(idx);
        }
    }
    return snap;
}

void clear_thumb_render_caches() {
    const std::lock_guard lock(g_raster_tex_mutex);
    g_raster_tex_cache.clear();
    g_raster_tex_bytes = 0;
}

bool render_material_thumb(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, std::uint32_t size,
                           const core::Sha256* prev_hash, ThumbRenderResult& out) {
    if (size == 0) return false;
    std::string mat_file, text;
    if (!resolve_entry_file(snap, entry.path, mat_file) || !platform::read_text(mat_file, text)) return false;
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(platform::without_utf8_bom(text), doc, perr) || doc.type() != Type::Object) return false;

    std::vector<std::pair<std::string, std::string>> raw_slots;
    if (const Value* tex = doc.find("textures"); tex != nullptr && tex->type() == Type::Object) {
        for (const auto& [k, v] : tex->as_object()) {
            if (v.type() == Type::String && !v.as_string().empty()) raw_slots.emplace_back(k, v.as_string());
        }
    }
    std::sort(raw_slots.begin(), raw_slots.end());

    core::Sha256Stream hs;
    hash_tag(hs, kThumbFormatVersion);
    hash_tag(hs, "material");
    hash_sha(hs, entry.content_hash);
    std::vector<std::pair<std::string, const ThumbAssetEntry*>> resolved_slots;
    for (const auto& [slot, ref] : raw_slots) {
        hash_tag(hs, slot);
        if (const ThumbAssetEntry* te = snap.find_texture_ref(ref)) {
            hash_tag(hs, te->path);
            hash_sha(hs, te->content_hash);
            resolved_slots.emplace_back(slot, te);
        } else {
            hash_tag(hs, ref);
        }
    }
    out.hash = hs.finish();
    if (prev_hash != nullptr && out.hash == *prev_hash) { out.unchanged = true; return true; }

    const std::string cached = cache_png_path(snap, out.hash, size);
    if (read_cached_png(cached, size, out)) return true;

    MaterialPreviewSnapshot msnap;
    msnap.material_file = std::move(mat_file);
    msnap.shape = "sphere";
    msnap.yaw = 0.45f;
    msnap.pitch = 0.25f;
    msnap.width = size;
    msnap.height = size;
    for (const auto& [slot, te] : resolved_slots) {
        std::string tf;
        if (resolve_entry_file(snap, te->path, tf)) {
            msnap.texture_files.emplace_back(slot, std::move(tf));
            msnap.texture_hashes.emplace_back(slot, te->content_hash.hex());
        }
    }
    std::string err;
    if (!render_material_preview_snapshot(msnap, out.rgba, err) || out.rgba.empty()) return false;
    out.width = size;
    out.height = size;
    write_cached_png(cached, out.width, out.height, out.rgba);
    return true;
}

bool render_model_thumb(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, std::uint32_t size,
                        const core::Sha256* prev_hash, ThumbRenderResult& out) {
    if (size == 0 || entry.in_flight) return false;

    core::Sha256Stream hs;
    hash_tag(hs, kThumbFormatVersion);
    hash_tag(hs, "model");
    hash_model_snapshot(snap, entry, hs);
    out.hash = hs.finish();
    if (prev_hash != nullptr && out.hash == *prev_hash) { out.unchanged = true; return true; }

    const std::string cached = cache_png_path(snap, out.hash, size);
    if (read_cached_png(cached, size, out)) return true;

    assets::Model model;
    if (!load_model_entry(snap, entry, model)) return false;

    const std::string model_dir = parent_rel(entry.path);
    std::vector<RasterMaterial> mats(model.materials.size());
    for (std::size_t i = 0; i < model.materials.size(); ++i) {
        mats[i] = raster_material_from_model(snap, entry.content_hash, model, model_dir, static_cast<int>(i));
    }
    const RasterMaterial fallback_mat;
    std::vector<DrawMesh> draws;
    if (!model.nodes.empty()) {
        for (std::size_t n = 0; n < model.nodes.size(); ++n) {
            const int mi = model.nodes[n].mesh;
            if (mi < 0 || static_cast<std::size_t>(mi) >= model.meshes.size()) continue;
            const scene::Mat4 world = node_world_matrix(model, static_cast<int>(n));
            for (const assets::MeshPrimitive& prim : model.meshes[static_cast<std::size_t>(mi)].primitives) {
                const RasterMaterial& rm = prim.material >= 0 && static_cast<std::size_t>(prim.material) < mats.size() ? mats[static_cast<std::size_t>(prim.material)] : fallback_mat;
                draws.push_back({&prim, world, rm});
            }
        }
    } else {
        for (const assets::MeshData& md : model.meshes) {
            for (const assets::MeshPrimitive& prim : md.primitives) {
                const RasterMaterial& rm = prim.material >= 0 && static_cast<std::size_t>(prim.material) < mats.size() ? mats[static_cast<std::size_t>(prim.material)] : fallback_mat;
                draws.push_back({&prim, scene::Mat4::identity(), rm});
            }
        }
    }
    if (!rasterize_scene(draws, size, out.rgba)) return false;
    out.width = size;
    out.height = size;
    write_cached_png(cached, out.width, out.height, out.rgba);
    return true;
}

bool render_prefab_thumb(const ThumbDbSnapshot& snap, std::string_view prefab_path,
                         const std::shared_ptr<const scene::Document>& dirty_raw,
                         std::uint32_t size, const core::Sha256* prev_hash, ThumbRenderResult& out) {
    if (prefab_path.empty() || size == 0 || snap.resolved_root == nullptr) return false;
    scene::Document disk_root;
    const scene::Document* root_doc = dirty_raw.get();
    if (root_doc == nullptr) {
        std::vector<scene::Issue> issues;
        if (!disk_root.load(snap.resolved_root, prefab_path, issues)) return false;
        root_doc = &disk_root;
    }

    std::map<std::string, std::unique_ptr<scene::Document>, std::less<>> nested_docs;
    std::set<std::string> touched_prefabs;
    if (dirty_raw == nullptr) touched_prefabs.emplace(prefab_path);
    scene::PrefabLoader loader = [&](std::string_view p) -> const scene::Document* {
        if (const auto it = nested_docs.find(p); it != nested_docs.end()) return it->second.get();
        auto doc = std::make_unique<scene::Document>();
        std::vector<scene::Issue> issues;
        if (!doc->load(snap.resolved_root, p, issues)) {
            nested_docs.emplace(std::string(p), nullptr);
            return nullptr;
        }
        touched_prefabs.emplace(p);
        const scene::Document* raw = doc.get();
        nested_docs.emplace(std::string(p), std::move(doc));
        return raw;
    };

    scene::Document expanded;
    std::vector<scene::Issue> exp_issues;
    (void)scene::expand_prefabs(*root_doc, loader, expanded, exp_issues);

    const auto lookup_mat_idx = [&](std::string_view ref) -> std::size_t {
        if (ref.empty()) return std::numeric_limits<std::size_t>::max();
        const ThumbAssetEntry* me = nullptr;
        if (const assets::AssetId id = assets::AssetId::parse(ref); id.valid()) me = snap.find_id(id);
        else {
            std::string_view trimmed = ref;
            if (trimmed.starts_with("asset:")) trimmed.remove_prefix(6);
            if (trimmed.starts_with("assets/")) trimmed.remove_prefix(7);
            me = snap.find_path(trimmed);
        }
        if (me == nullptr || !me->is_material) return std::numeric_limits<std::size_t>::max();
        return static_cast<std::size_t>(me - snap.entries.data());
    };

    const auto lookup_model_ref = [&](std::string_view mesh_ref, std::size_t& model_idx, std::string& want_mesh_name) {
        model_idx = std::numeric_limits<std::size_t>::max();
        want_mesh_name.clear();
        if (const assets::AssetId mid = assets::AssetId::parse(mesh_ref); mid.valid()) {
            if (const auto sub = snap.subasset_owner.find(mid.value); sub != snap.subasset_owner.end()) {
                model_idx = sub->second.first;
                if (sub->second.second.starts_with("mesh:")) want_mesh_name = sub->second.second.substr(5);
            } else if (const auto it = snap.by_id.find(mid.value); it != snap.by_id.end()) {
                model_idx = it->second;
            }
        } else {
            std::string_view path_part = mesh_ref;
            if (const std::size_t hash_pos = path_part.find('#'); hash_pos != std::string_view::npos) {
                std::string_view frag = path_part.substr(hash_pos + 1);
                if (frag.starts_with("mesh:")) want_mesh_name = std::string(frag.substr(5));
                path_part = path_part.substr(0, hash_pos);
            }
            if (path_part.starts_with("asset:")) path_part.remove_prefix(6);
            if (path_part.starts_with("assets/")) path_part.remove_prefix(7);
            if (const auto it = snap.by_path.find(path_part); it != snap.by_path.end()) model_idx = it->second;
        }
        if (model_idx >= snap.entries.size() || snap.entries[model_idx].kind != assets::Kind::Model) {
            model_idx = std::numeric_limits<std::size_t>::max();
        }
    };

    // First pass: collect referenced models and materials from the expanded prefab before loading any model file.
    struct MeshItem {
        scene::LocalId id;
        std::string mesh_ref;
        std::size_t model_idx = std::numeric_limits<std::size_t>::max();
        std::string want_mesh_name;
        std::vector<std::size_t> mat_idxs;
        std::size_t single_mat_idx = std::numeric_limits<std::size_t>::max();
    };
    std::vector<MeshItem> items;
    std::map<std::string, std::size_t> ref_models;
    std::map<std::string, std::size_t> ref_mats;

    for (const scene::LocalId id : expanded.all()) {
        if (!entity_active_in_tree(expanded, id)) continue;
        const scene::Entity* e = expanded.find(id);
        if (e == nullptr) continue;
        const auto mr_it = e->components.find("MeshRenderer");
        if (mr_it == e->components.end() || mr_it->second.type() != Type::Object) continue;
        const Value& mr = mr_it->second;
        const Value* mesh_val = mr.find("mesh");
        if (mesh_val == nullptr || mesh_val->type() != Type::String || mesh_val->as_string().empty()) continue;

        MeshItem item;
        item.id = id;
        item.mesh_ref = mesh_val->as_string();
        if (const Value* mats = mr.find("materials"); mats != nullptr && mats->type() == Type::Array) {
            for (const Value& mv : mats->as_array()) {
                const std::size_t mi = mv.type() == Type::String ? lookup_mat_idx(mv.as_string()) : std::numeric_limits<std::size_t>::max();
                item.mat_idxs.push_back(mi);
                if (mi < snap.entries.size()) ref_mats[snap.entries[mi].path] = mi;
            }
        }
        if (const Value* mv = mr.find("material"); mv != nullptr && mv->type() == Type::String) {
            item.single_mat_idx = lookup_mat_idx(mv->as_string());
            if (item.single_mat_idx < snap.entries.size()) ref_mats[snap.entries[item.single_mat_idx].path] = item.single_mat_idx;
        }
        if (builtin_primitive(item.mesh_ref) == nullptr) {
            lookup_model_ref(item.mesh_ref, item.model_idx, item.want_mesh_name);
            if (item.model_idx < snap.entries.size()) {
                if (snap.entries[item.model_idx].in_flight) return false;
                ref_models[snap.entries[item.model_idx].path] = item.model_idx;
            }
        }
        items.push_back(std::move(item));
    }

    core::Sha256Stream hs;
    hash_tag(hs, kThumbFormatVersion);
    hash_tag(hs, "prefab");
    hash_tag(hs, prefab_path);
    if (dirty_raw != nullptr) {
        hash_tag(hs, "dirty");
        hash_sha(hs, hash_document_memory(expanded));
    }
    for (const std::string& p : touched_prefabs) hash_prefab_folder(snap.project_root, p, hs);
    for (const auto& [path, idx] : ref_mats) {
        hash_tag(hs, "mat:" + path);
        hash_material_snapshot(snap, snap.entries[idx], hs);
    }
    for (const auto& [path, idx] : ref_models) {
        hash_tag(hs, "model:" + path);
        hash_model_snapshot(snap, snap.entries[idx], hs);
    }
    out.hash = hs.finish();
    if (prev_hash != nullptr && out.hash == *prev_hash) { out.unchanged = true; return true; }

    const std::string cached = cache_png_path(snap, out.hash, size);
    if (read_cached_png(cached, size, out)) return true;

    // Cache miss: load only the models and materials required to rasterise this prefab.
    struct LoadedModel {
        const ThumbAssetEntry* entry = nullptr;
        assets::Model model;
    };
    std::unordered_map<std::size_t, std::unique_ptr<LoadedModel>> loaded_models;
    std::unordered_map<std::size_t, RasterMaterial> loaded_mats;

    const auto get_model = [&](std::size_t entry_idx) -> const LoadedModel* {
        if (const auto it = loaded_models.find(entry_idx); it != loaded_models.end()) return it->second.get();
        const ThumbAssetEntry& me = snap.entries[entry_idx];
        auto lm = std::make_unique<LoadedModel>();
        lm->entry = &me;
        if (!load_model_entry(snap, me, lm->model)) {
            loaded_models.emplace(entry_idx, nullptr);
            return nullptr;
        }
        const LoadedModel* raw = lm.get();
        loaded_models.emplace(entry_idx, std::move(lm));
        return raw;
    };

    const auto get_mat = [&](std::size_t idx, RasterMaterial& rm) -> bool {
        if (idx >= snap.entries.size()) return false;
        if (const auto it = loaded_mats.find(idx); it != loaded_mats.end()) { rm = it->second; return true; }
        RasterMaterial parsed;
        if (!parse_material_json_file(snap, snap.entries[idx], parsed, nullptr)) return false;
        loaded_mats.emplace(idx, parsed);
        rm = std::move(parsed);
        return true;
    };

    std::vector<DrawMesh> draws;
    for (const MeshItem& item : items) {
        const auto mat_for_slot = [&](std::size_t slot, const RasterMaterial& fallback) {
            RasterMaterial rm = fallback;
            if (slot < item.mat_idxs.size() && get_mat(item.mat_idxs[slot], rm)) return rm;
            if (get_mat(item.single_mat_idx, rm)) return rm;
            return rm;
        };

        scene::Mat4 world;
        {
            const schema::ReadScope schema_read("editor.thumbs");
            world = scene::document_world_matrix(expanded, item.id);
        }
        if (const assets::MeshPrimitive* bp = builtin_primitive(item.mesh_ref)) {
            draws.push_back({bp, world, mat_for_slot(0, RasterMaterial{})});
            continue;
        }
        if (item.model_idx >= snap.entries.size()) continue;
        const LoadedModel* lm = get_model(item.model_idx);
        if (lm == nullptr) continue;

        const std::string model_dir = parent_rel(lm->entry->path);
        const auto add_mesh_data = [&](const assets::MeshData& md, const scene::Mat4& mworld) {
            for (std::size_t pi = 0; pi < md.primitives.size(); ++pi) {
                const assets::MeshPrimitive& prim = md.primitives[pi];
                const RasterMaterial base_m = raster_material_from_model(snap, lm->entry->content_hash, lm->model, model_dir, prim.material);
                draws.push_back({&prim, mworld, mat_for_slot(pi, base_m)});
            }
        };

        if (!item.want_mesh_name.empty()) {
            for (const assets::MeshData& md : lm->model.meshes) {
                if (md.name == item.want_mesh_name) { add_mesh_data(md, world); break; }
            }
        } else if (!lm->model.nodes.empty()) {
            for (std::size_t n = 0; n < lm->model.nodes.size(); ++n) {
                const int mi = lm->model.nodes[n].mesh;
                if (mi >= 0 && static_cast<std::size_t>(mi) < lm->model.meshes.size()) {
                    add_mesh_data(lm->model.meshes[static_cast<std::size_t>(mi)], world * node_world_matrix(lm->model, static_cast<int>(n)));
                }
            }
        } else {
            for (const assets::MeshData& md : lm->model.meshes) add_mesh_data(md, world);
        }
    }

    // A mesh-less prefab renders a neutral studio cube emblem so its tile never appears blank.
    if (draws.empty()) {
        RasterMaterial emblem;
        emblem.base_color = {0.35f, 0.56f, 0.85f};
        emblem.roughness = 0.42f;
        draws.push_back({builtin_primitive("cube"), scene::Mat4::identity(), emblem});
    }
    if (!rasterize_scene(draws, size, out.rgba)) return false;
    out.width = size;
    out.height = size;
    write_cached_png(cached, out.width, out.height, out.rgba);
    return true;
}

// --- a figure in any pose ----------------------------------------------------------------------------------

struct PosedFigure::Data {
    struct Piece {
        assets::MeshPrimitive rest, posed;
        RasterMaterial mat;
        std::vector<std::string> joints;       // names by the primitive's joint index
        std::vector<scene::Mat4> inverse_bind;
        std::string bone;                      // of a piece without joints
        scene::Mat4 under{};
    };
    std::mutex drawing;  // the posed copies are one picture's at a time
    std::vector<Piece> pieces;
    animation::Skeleton skeleton;
};

PosedFigure::PosedFigure(std::unique_ptr<Data> data) : data_(std::move(data)) {}
PosedFigure::~PosedFigure() = default;
const animation::Skeleton& PosedFigure::skeleton() const noexcept { return data_->skeleton; }

std::shared_ptr<PosedFigure> PosedFigure::load(const ThumbDbSnapshot& snap, std::span<const FigureMesh> meshes) {
    auto data = std::make_unique<Data>();
    std::map<std::size_t, std::unique_ptr<assets::Model>> models;
    const auto material_of = [&](std::string_view ref, RasterMaterial& out) {
        const assets::AssetId id = assets::AssetId::parse(ref);
        const ThumbAssetEntry* e = id.valid() ? snap.find_id(id) : ref.empty() ? nullptr : snap.find_path(ref);
        RasterMaterial read;
        if (e == nullptr || !e->is_material || !parse_material_json_file(snap, *e, read, nullptr)) return;
        out = std::move(read);
    };
    for (const FigureMesh& f : meshes) {
        std::size_t index = std::numeric_limits<std::size_t>::max();
        std::string only;
        if (const assets::AssetId id = assets::AssetId::parse(f.mesh); id.valid()) {
            if (const auto sub = snap.subasset_owner.find(id.value); sub != snap.subasset_owner.end()) {
                index = sub->second.first;
                if (sub->second.second.starts_with("mesh:")) only = sub->second.second.substr(5);
            } else if (const auto it = snap.by_id.find(id.value); it != snap.by_id.end()) index = it->second;
        } else if (const auto it = snap.by_path.find(std::string_view(f.mesh)); it != snap.by_path.end()) index = it->second;
        if (index >= snap.entries.size() || snap.entries[index].kind != assets::Kind::Model) continue;
        const ThumbAssetEntry& entry = snap.entries[index];
        if (!models.contains(index)) {
            auto model = std::make_unique<assets::Model>();
            if (!load_model_entry(snap, entry, *model)) model.reset();
            models.emplace(index, std::move(model));
        }
        const assets::Model* m = models.at(index).get();
        if (m == nullptr) continue;
        const std::string folder = parent_rel(entry.path);
        for (std::size_t n = 0; n < m->nodes.size(); ++n) {
            const assets::NodeData& node = m->nodes[n];
            if (node.mesh < 0 || static_cast<std::size_t>(node.mesh) >= m->meshes.size()) continue;
            const assets::MeshData& mesh = m->meshes[static_cast<std::size_t>(node.mesh)];
            if (!only.empty() && mesh.name != only) continue;
            const assets::SkinData* skin = node.skin >= 0 && static_cast<std::size_t>(node.skin) < m->skins.size() ? &m->skins[static_cast<std::size_t>(node.skin)] : nullptr;
            if (skin != nullptr && data->skeleton.size() == 0) {
                std::vector<int> joint_bones;
                std::string error;
                if (!animation::skeleton_from_model(*m, node.skin, data->skeleton, joint_bones, error)) data->skeleton = {};
            }
            for (std::size_t p = 0; p < mesh.primitives.size(); ++p) {
                const assets::MeshPrimitive& prim = mesh.primitives[p];
                if (prim.positions.empty() || prim.indices.size() < 3) continue;
                Data::Piece piece;
                piece.rest.positions = prim.positions;
                if (prim.normals.size() == prim.positions.size()) piece.rest.normals = prim.normals;
                piece.rest.joints = prim.joints;
                piece.rest.weights = prim.weights;
                piece.posed.positions = prim.positions;
                piece.posed.normals = piece.rest.normals;
                piece.posed.uv0 = prim.uv0;
                piece.posed.colors = prim.colors;
                piece.posed.indices = prim.indices;
                piece.mat = raster_material_from_model(snap, entry.content_hash, *m, folder, prim.material);
                material_of(p < f.materials.size() ? f.materials[p] : f.material, piece.mat);
                if (skin != nullptr && prim.joints.size() == prim.positions.size() * 4 && prim.weights.size() == prim.joints.size()) {
                    for (std::size_t j = 0; j < skin->joints.size(); ++j) {
                        const int at = skin->joints[j];
                        piece.joints.push_back(at >= 0 && static_cast<std::size_t>(at) < m->nodes.size() ? m->nodes[static_cast<std::size_t>(at)].name : std::string());
                        scene::Mat4 inverse;
                        if (j < skin->inverse_bind.size()) std::copy(std::begin(skin->inverse_bind[j].m), std::end(skin->inverse_bind[j].m), std::begin(inverse.m));
                        piece.inverse_bind.push_back(inverse);
                    }
                } else if (!f.bone.empty()) {
                    piece.bone = f.bone;
                    piece.under = f.under;
                } else if (node.parent >= 0) {
                    piece.bone = m->nodes[static_cast<std::size_t>(node.parent)].name;
                    piece.under = scene::Mat4::trs({node.translation.x, node.translation.y, node.translation.z}, {node.rotation.x, node.rotation.y, node.rotation.z, node.rotation.w}, {node.scale.x, node.scale.y, node.scale.z});
                }
                data->pieces.push_back(std::move(piece));
            }
        }
    }
    if (!meshes.empty() && std::ranges::none_of(data->pieces, [](const Data::Piece& p) { return !p.joints.empty(); })) return nullptr;
    return std::make_shared<PosedFigure>(std::move(data));
}

bool PosedFigure::draw(std::span<const std::string> names, std::span<const int> parents, std::span<const scene::Mat4> bones, const FigureView& view, std::uint32_t size, std::vector<std::uint8_t>& rgba) {
    if (bones.empty() || names.size() != bones.size() || parents.size() != bones.size()) return false;
    const std::lock_guard one(data_->drawing);
    std::unordered_map<std::string_view, std::size_t> by_name;
    for (std::size_t b = 0; b < names.size(); ++b) by_name.emplace(names[b], b);
    std::vector<DrawMesh> draws;
    for (Data::Piece& p : data_->pieces) {
        if (p.joints.empty()) {
            const auto at = by_name.find(p.bone);
            if (at != by_name.end()) draws.push_back({&p.posed, bones[at->second] * p.under, p.mat});
            continue;
        }
        std::vector<scene::Mat4> skin(p.joints.size());
        for (std::size_t j = 0; j < skin.size(); ++j) if (const auto at = by_name.find(p.joints[j]); at != by_name.end()) skin[j] = bones[at->second] * p.inverse_bind[j];
        for (std::size_t v = 0; v < p.rest.positions.size(); ++v) {
            const V3 at{p.rest.positions[v].x, p.rest.positions[v].y, p.rest.positions[v].z};
            const V3 n = p.rest.normals.empty() ? V3{} : V3{p.rest.normals[v].x, p.rest.normals[v].y, p.rest.normals[v].z};
            V3 to{}, turned{};
            float sum = 0;
            for (std::size_t k = 0; k < 4; ++k) {
                const float w = p.rest.weights[v * 4 + k];
                const std::size_t j = p.rest.joints[v * 4 + k];
                if (w <= 0 || j >= skin.size()) continue;
                const scene::Mat4& m = skin[j];
                to = to + transform_pt(m, at) * w;
                turned = turned + V3{m.at(0, 0) * n.x + m.at(0, 1) * n.y + m.at(0, 2) * n.z, m.at(1, 0) * n.x + m.at(1, 1) * n.y + m.at(1, 2) * n.z, m.at(2, 0) * n.x + m.at(2, 1) * n.y + m.at(2, 2) * n.z} * w;
                sum += w;
            }
            if (sum <= 0) { to = at; turned = n; sum = 1; }
            to = to * (1 / sum);
            p.posed.positions[v] = {to.x, to.y, to.z};
            if (!p.rest.normals.empty()) p.posed.normals[v] = {turned.x, turned.y, turned.z};
        }
        draws.push_back({&p.posed, scene::Mat4::identity(), p.mat});
    }
    // a figure without a mesh: a slim diamond from each bone to its parent
    assets::MeshPrimitive limbs;
    if (data_->pieces.empty()) {
        for (std::size_t b = 0; b < bones.size(); ++b) {
            if (parents[b] < 0 || static_cast<std::size_t>(parents[b]) >= bones.size()) continue;
            const scene::Mat4 &a = bones[static_cast<std::size_t>(parents[b])], &c = bones[b];
            const V3 from{a.at(0, 3), a.at(1, 3), a.at(2, 3)}, to{c.at(0, 3), c.at(1, 3), c.at(2, 3)}, way = to - from;
            const float length = len3(way);
            // from the ground up to the hips is the figure's origin and no limb
            if (length < 1e-4f || (parents[static_cast<std::size_t>(parents[b])] < 0 && from.y < view.ground + 0.05f * view.height && length > 0.3f * view.height)) continue;
            const V3 along = way * (1 / length), side = norm3(cross3(along, std::fabs(along.y) < 0.9f ? V3{0, 1, 0} : V3{1, 0, 0})), up = cross3(side, along);
            const float thick = std::min(length * 0.16f, view.height * 0.028f);
            const auto first = static_cast<std::uint32_t>(limbs.positions.size());
            const V3 belt = from + way * 0.25f;
            for (const V3& at : {from, belt + side * thick, belt + up * thick, belt - side * thick, belt - up * thick, to}) limbs.positions.push_back({at.x, at.y, at.z});
            for (std::uint32_t k = 0; k < 4; ++k) {
                const std::uint32_t here = first + 1 + k, next = first + 1 + (k + 1) % 4;
                limbs.indices.insert(limbs.indices.end(), {first, next, here, first + 5, here, next});
            }
        }
        RasterMaterial bone;
        bone.base_color = {0.55f, 0.66f, 0.80f};
        bone.double_sided = true;
        draws.push_back({&limbs, scene::Mat4::identity(), bone});
    }
    return rasterize_scene(draws, size, rgba, &view);
}

}  // namespace jage::editor
