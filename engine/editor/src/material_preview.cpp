// Live material preview renderer (sphere, cube, plane) with downscaled mipmaps and anisotropic filtering.

#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/gpu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace jage::editor {
namespace {
using core::json::Type;
using core::json::Value;

constexpr float kPi = 3.14159265358979323846f;
constexpr std::uint32_t kMaxPreviewTexSide = 256;

struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3 operator+(const Vec3& o) const noexcept { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const noexcept { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const noexcept { return {x * s, y * s, z * s}; }
    Vec3 operator*(const Vec3& o) const noexcept { return {x * o.x, y * o.y, z * o.z}; }
};

float dot(const Vec3& a, const Vec3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3& a, const Vec3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float length(const Vec3& v) noexcept { return std::sqrt(std::max(0.0f, dot(v, v))); }
Vec3 normalize(const Vec3& v) noexcept { const float l = length(v); return l > 1e-6f ? v * (1.0f / l) : Vec3{0, 0, 1}; }
Vec3 lerp(const Vec3& a, const Vec3& b, float t) noexcept { return a * (1.0f - t) + b * t; }

float srgb_to_linear(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linear_to_srgb(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

void hash_u64(std::uint64_t& h, std::uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ull;
}

void hash_sv(std::uint64_t& h, std::string_view s) noexcept {
    for (const char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 1099511628211ull;
    }
    hash_u64(h, 0xffull);
}

void hash_identity(std::uint64_t& h, const platform::FileIdentity& fid) noexcept {
    hash_u64(h, fid.size);
    hash_u64(h, static_cast<std::uint64_t>(fid.modified_ns));
    hash_u64(h, static_cast<std::uint64_t>(fid.changed_ns));
    hash_u64(h, fid.volume);
    hash_u64(h, fid.file);
}

struct MipLevel {
    std::uint32_t width = 0, height = 0;
    std::vector<float> rgba;
};

struct CachedMipTexture {
    platform::FileIdentity id;
    std::string content_hash;
    std::vector<MipLevel> mips;
};

std::mutex g_tex_mutex;
std::map<std::string, std::shared_ptr<const CachedMipTexture>, std::less<>> g_tex_cache;

// Decodes a texture downscaled to at most kMaxPreviewTexSide and builds a linear mipmap chain.
std::shared_ptr<const CachedMipTexture> load_preview_texture_file(const std::string& full, bool srgb, bool is_normal, std::string_view expected_hash = {}) {
    if (full.empty()) return nullptr;
    platform::FileIdentity fid;
    if (!platform::file_identity(full, fid)) return nullptr;
    const std::string key = full + (srgb ? "|srgb" : is_normal ? "|norm" : "|lin");
    {
        const std::lock_guard lock(g_tex_mutex);
        if (const auto it = g_tex_cache.find(key); it != g_tex_cache.end() && it->second != nullptr && it->second->id == fid &&
            (expected_hash.empty() || it->second->content_hash == expected_hash)) {
            return it->second->mips.empty() ? nullptr : it->second;
        }
    }
    std::vector<std::uint8_t> bytes;
    platform::FileIdentity read_fid;
    if (!platform::read_file_identity(full, 128ull << 20, bytes, read_fid) || bytes.empty()) return nullptr;
    assets::Image img;
    std::string err;
    auto built = std::make_shared<CachedMipTexture>();
    built->id = read_fid;
    built->content_hash = std::string(expected_hash);
    if (assets::decode_image_rgba8(bytes, img, err) && img.width > 0 && img.height > 0 &&
        img.pixels.size() >= static_cast<std::size_t>(img.width) * img.height * 4u) {
        const std::uint32_t max_side = std::max(img.width, img.height);
        const float down = max_side > kMaxPreviewTexSide ? static_cast<float>(kMaxPreviewTexSide) / static_cast<float>(max_side) : 1.0f;
        const std::uint32_t w0 = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(img.width) * down)));
        const std::uint32_t h0 = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(img.height) * down)));
        MipLevel base;
        base.width = w0;
        base.height = h0;
        base.rgba.resize(static_cast<std::size_t>(w0) * h0 * 4u);
        for (std::uint32_t y = 0; y < h0; ++y) {
            const std::uint32_t sy0 = y * img.height / h0;
            const std::uint32_t sy1 = std::max(sy0 + 1u, (y + 1u) * img.height / h0);
            for (std::uint32_t x = 0; x < w0; ++x) {
                const std::uint32_t sx0 = x * img.width / w0;
                const std::uint32_t sx1 = std::max(sx0 + 1u, (x + 1u) * img.width / w0);
                float acc[4] = {0, 0, 0, 0};
                std::uint32_t count = 0;
                for (std::uint32_t sy = sy0; sy < sy1; ++sy) {
                    for (std::uint32_t sx = sx0; sx < sx1; ++sx) {
                        const std::size_t o = (static_cast<std::size_t>(sy) * img.width + sx) * 4u;
                        float r = static_cast<float>(img.pixels[o]) / 255.0f;
                        float g = static_cast<float>(img.pixels[o + 1]) / 255.0f;
                        float b = static_cast<float>(img.pixels[o + 2]) / 255.0f;
                        const float a = static_cast<float>(img.pixels[o + 3]) / 255.0f;
                        if (srgb) { r = srgb_to_linear(r); g = srgb_to_linear(g); b = srgb_to_linear(b); }
                        acc[0] += r; acc[1] += g; acc[2] += b; acc[3] += a;
                        ++count;
                    }
                }
                const float inv = 1.0f / static_cast<float>(std::max(1u, count));
                const std::size_t dst = (static_cast<std::size_t>(y) * w0 + x) * 4u;
                base.rgba[dst] = acc[0] * inv;
                base.rgba[dst + 1] = acc[1] * inv;
                base.rgba[dst + 2] = acc[2] * inv;
                base.rgba[dst + 3] = acc[3] * inv;
            }
        }
        built->mips.push_back(std::move(base));
        while (built->mips.back().width > 1u || built->mips.back().height > 1u) {
            const MipLevel& prev = built->mips.back();
            MipLevel next;
            next.width = std::max(1u, prev.width / 2u);
            next.height = std::max(1u, prev.height / 2u);
            next.rgba.resize(static_cast<std::size_t>(next.width) * next.height * 4u);
            for (std::uint32_t y = 0; y < next.height; ++y) {
                const std::uint32_t y0 = std::min(prev.height - 1u, y * 2u);
                const std::uint32_t y1 = std::min(prev.height - 1u, y0 + 1u);
                for (std::uint32_t x = 0; x < next.width; ++x) {
                    const std::uint32_t x0 = std::min(prev.width - 1u, x * 2u);
                    const std::uint32_t x1 = std::min(prev.width - 1u, x0 + 1u);
                    const std::size_t o00 = (static_cast<std::size_t>(y0) * prev.width + x0) * 4u;
                    const std::size_t o10 = (static_cast<std::size_t>(y0) * prev.width + x1) * 4u;
                    const std::size_t o01 = (static_cast<std::size_t>(y1) * prev.width + x0) * 4u;
                    const std::size_t o11 = (static_cast<std::size_t>(y1) * prev.width + x1) * 4u;
                    const std::size_t d = (static_cast<std::size_t>(y) * next.width + x) * 4u;
                    for (std::size_t c = 0; c < 4u; ++c)
                        next.rgba[d + c] = 0.25f * (prev.rgba[o00 + c] + prev.rgba[o10 + c] + prev.rgba[o01 + c] + prev.rgba[o11 + c]);
                    if (is_normal) {
                        const Vec3 n = normalize({next.rgba[d] * 2.0f - 1.0f, next.rgba[d + 1] * 2.0f - 1.0f, next.rgba[d + 2] * 2.0f - 1.0f});
                        next.rgba[d] = n.x * 0.5f + 0.5f;
                        next.rgba[d + 1] = n.y * 0.5f + 0.5f;
                        next.rgba[d + 2] = n.z * 0.5f + 0.5f;
                    }
                }
            }
            built->mips.push_back(std::move(next));
        }
    }
    const std::lock_guard lock(g_tex_mutex);
    if (g_tex_cache.size() >= 48) g_tex_cache.clear();
    g_tex_cache[key] = built;
    return built->mips.empty() ? nullptr : built;
}

std::array<float, 4> sample_mip_bilinear(const MipLevel& mip, float u, float v) noexcept {
    float fu = u - std::floor(u);
    float fv = v - std::floor(v);
    if (fu < 0.0f) fu += 1.0f;
    if (fv < 0.0f) fv += 1.0f;
    const float gx = fu * static_cast<float>(mip.width) - 0.5f;
    const float gy = fv * static_cast<float>(mip.height) - 0.5f;
    const float fx = gx - std::floor(gx);
    const float fy = gy - std::floor(gy);
    const int ix0 = core::saturate_cast<int>(std::floor(gx));
    const int iy0 = core::saturate_cast<int>(std::floor(gy));
    const int w = static_cast<int>(mip.width);
    const int h = static_cast<int>(mip.height);
    const auto wrap = [](int i, int n) noexcept -> std::size_t {
        int r = i % n;
        if (r < 0) r += n;
        return static_cast<std::size_t>(r);
    };
    const std::size_t x0 = wrap(ix0, w), x1 = wrap(ix0 + 1, w);
    const std::size_t y0 = wrap(iy0, h), y1 = wrap(iy0 + 1, h);
    const std::size_t o00 = (y0 * mip.width + x0) * 4u;
    const std::size_t o10 = (y0 * mip.width + x1) * 4u;
    const std::size_t o01 = (y1 * mip.width + x0) * 4u;
    const std::size_t o11 = (y1 * mip.width + x1) * 4u;
    std::array<float, 4> out{};
    for (std::size_t i = 0; i < 4u; ++i) {
        const float top = mip.rgba[o00 + i] * (1.0f - fx) + mip.rgba[o10 + i] * fx;
        const float bot = mip.rgba[o01 + i] * (1.0f - fx) + mip.rgba[o11 + i] * fx;
        out[i] = top * (1.0f - fy) + bot * fy;
    }
    return out;
}

std::array<float, 4> sample_trilinear(const CachedMipTexture& tex, float u, float v, float lod) noexcept {
    const float max_lod = static_cast<float>(tex.mips.size() - 1u);
    const float clamped = std::clamp(lod, 0.0f, max_lod);
    const std::size_t l0 = static_cast<std::size_t>(core::saturate_cast<int>(std::floor(clamped)));
    const std::size_t l1 = std::min(l0 + 1u, tex.mips.size() - 1u);
    const float f = clamped - static_cast<float>(l0);
    const auto s0 = sample_mip_bilinear(tex.mips[l0], u, v);
    if (l0 == l1 || f <= 1e-4f) return s0;
    const auto s1 = sample_mip_bilinear(tex.mips[l1], u, v);
    return {s0[0] + (s1[0] - s0[0]) * f, s0[1] + (s1[1] - s0[1]) * f, s0[2] + (s1[2] - s0[2]) * f, s0[3] + (s1[3] - s0[3]) * f};
}

std::array<float, 4> sample_aniso(const CachedMipTexture& tex, float u, float v, float dux, float dvx, float duy, float dvy) noexcept {
    if (tex.mips.empty()) return {1, 1, 1, 1};
    const float w0 = static_cast<float>(tex.mips[0].width);
    const float h0 = static_cast<float>(tex.mips[0].height);
    const float tx_x = dux * w0, tx_y = dvx * h0;
    const float ty_x = duy * w0, ty_y = dvy * h0;
    const float len_x = std::sqrt(tx_x * tx_x + tx_y * tx_y);
    const float len_y = std::sqrt(ty_x * ty_x + ty_y * ty_y);
    const bool x_major = len_x >= len_y;
    const float major_len = x_major ? len_x : len_y;
    const float minor_len = x_major ? len_y : len_x;
    const float maj_u = x_major ? dux : duy;
    const float maj_v = x_major ? dvx : dvy;
    const float ratio = minor_len > 1e-4f ? std::clamp(major_len / minor_len, 1.0f, 8.0f) : 1.0f;
    const int taps = std::clamp(core::saturate_cast<int>(std::ceil(ratio)), 1, 8);
    const float lod = std::max(0.0f, std::log2(std::max(major_len / static_cast<float>(taps), 1e-4f)) - 0.35f);
    if (taps <= 1) return sample_trilinear(tex, u, v, lod);
    std::array<float, 4> acc{0, 0, 0, 0};
    const float inv = 1.0f / static_cast<float>(taps);
    for (int i = 0; i < taps; ++i) {
        const float t = (static_cast<float>(i) + 0.5f) * inv - 0.5f;
        const auto s = sample_trilinear(tex, u + maj_u * t, v + maj_v * t, lod);
        for (std::size_t c = 0; c < 4u; ++c) acc[c] += s[c];
    }
    for (std::size_t c = 0; c < 4u; ++c) acc[c] *= inv;
    return acc;
}

struct CachedMaterialRefs {
    platform::FileIdentity id;
    std::vector<std::pair<std::string, std::string>> raw_textures;
};

std::mutex g_meta_mutex;
std::map<std::string, CachedMaterialRefs, std::less<>> g_meta_cache;

// Resolves a material path strictly inside the project assets directory.
bool resolve_confined_material(Session& s, std::string_view rel_path, std::string& full, std::string& error) {
    if (rel_path.empty()) { error = "path is required"; return false; }
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "no project asset database"; return false; }
    if (!db->file(rel_path, full, error) || full.empty()) {
        if (error.empty()) error = "material path outside project assets: " + std::string(rel_path);
        return false;
    }
    return true;
}

std::string resolve_confined_texture(const assets::Database* db, std::string_view ref) {
    if (db == nullptr || ref.empty()) return {};
    std::string rel(ref);
    const assets::AssetId id = assets::AssetId::parse(ref);
    if (id.valid()) {
        const auto rec = db->find(id);
        if (rec == nullptr || rec->kind != assets::Kind::Texture) return {};
        rel = rec->path;
    } else if (const auto rec = db->find_path(rel); rec == nullptr || rec->kind != assets::Kind::Texture) {
        return {};
    }
    return db->checked_file(rel);
}

bool cached_material_textures(const std::string& full, const platform::FileIdentity& fid, std::vector<std::pair<std::string, std::string>>& out) {
    {
        const std::lock_guard lock(g_meta_mutex);
        if (const auto it = g_meta_cache.find(full); it != g_meta_cache.end() && it->second.id == fid) {
            out = it->second.raw_textures;
            return true;
        }
    }
    std::string text;
    if (!platform::read_text(full, text)) return false;
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(text, doc, perr) || doc.type() != Type::Object) return false;
    std::vector<std::pair<std::string, std::string>> refs;
    if (const Value* tex = doc.find("textures"); tex != nullptr && tex->type() == Type::Object) {
        for (const auto& [k, v] : tex->as_object()) {
            if (v.type() == Type::String && !v.as_string().empty()) refs.emplace_back(k, v.as_string());
        }
    }
    {
        const std::lock_guard lock(g_meta_mutex);
        if (g_meta_cache.size() >= 128) g_meta_cache.clear();
        g_meta_cache[full] = CachedMaterialRefs{fid, refs};
    }
    out = std::move(refs);
    return true;
}

// "material:<path>|<shape>|<yaw_milli>|<pitch_milli>|<W>x<H>"
bool parse_preview_source(std::string_view source, std::string_view& path, std::string_view& shape, int& yaw_m, int& pitch_m, std::uint32_t& w, std::uint32_t& h) noexcept {
    if (!source.starts_with("material:")) return false;
    std::string_view rest = source.substr(9);
    std::array<std::string_view, 5> parts{};
    std::size_t n = 0;
    while (n < 5) {
        const std::size_t bar = rest.find('|');
        parts[n++] = bar == std::string_view::npos ? rest : rest.substr(0, bar);
        if (bar == std::string_view::npos) break;
        rest = rest.substr(bar + 1);
    }
    if (n < 5 || parts[0].empty()) return false;
    yaw_m = 450;
    pitch_m = 250;
    (void)std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), yaw_m);
    (void)std::from_chars(parts[3].data(), parts[3].data() + parts[3].size(), pitch_m);
    const std::size_t xpos = parts[4].find('x');
    if (xpos == std::string_view::npos) return false;
    w = 256;
    h = 256;
    (void)std::from_chars(parts[4].data(), parts[4].data() + xpos, w);
    (void)std::from_chars(parts[4].data() + xpos + 1, parts[4].data() + parts[4].size(), h);
    w = std::clamp(w, 16u, 512u);
    h = std::clamp(h, 16u, 512u);
    path = parts[0];
    shape = parts[1];
    return true;
}

struct PreviewMat {
    Vec3 base_color{0.8f, 0.8f, 0.8f};
    float base_alpha = 1.0f;
    Vec3 emission{0.0f, 0.0f, 0.0f};
    Vec3 spec_color{0.2f, 0.2f, 0.2f};
    float metallic = 0.0f;
    float smoothness = renderer::kDefaultSmoothness;
    float occlusion = 1.0f;
    float bump_scale = 1.0f;
    float cutoff = 0.5f;
    std::array<float, 4> st{1.0f, 1.0f, 0.0f, 0.0f};
    bool unlit = false;
    bool alpha_clip = false;
    bool transparent = false;
    bool specular_workflow = false;
    std::shared_ptr<const CachedMipTexture> base_map;
    std::shared_ptr<const CachedMipTexture> bump_map;
    std::shared_ptr<const CachedMipTexture> metal_map;
    std::shared_ptr<const CachedMipTexture> emission_map;
    std::shared_ptr<const CachedMipTexture> occ_map;
};

bool read_vec4(const Value* v, std::array<float, 4>& out) noexcept {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return false;
    const auto& a = v->as_array();
    out[0] = static_cast<float>(a[0].as_double());
    out[1] = static_cast<float>(a[1].as_double());
    out[2] = static_cast<float>(a[2].as_double());
    out[3] = a.size() >= 4 ? static_cast<float>(a[3].as_double()) : 1.0f;
    return true;
}

bool load_preview_material_from_snapshot(const MaterialPreviewSnapshot& snap, PreviewMat& out, std::string& error) {
    std::string text;
    if (!platform::read_text(snap.material_file, text)) { error = "cannot read material " + snap.material_file; return false; }
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(text, doc, perr) || doc.type() != Type::Object) { error = "material is not JSON"; return false; }
    renderer::link_material_types();
    renderer::MaterialAsset asset;
    std::string aerr;
    if (asset.from_json(doc, aerr)) {
        const renderer::GpuMaterial gm = asset.record();
        out.base_color = {gm.base_color[0], gm.base_color[1], gm.base_color[2]};
        out.base_alpha = gm.base_color[3];
        out.emission = {gm.emission_color[0], gm.emission_color[1], gm.emission_color[2]};
        out.spec_color = {gm.specular_color[0], gm.specular_color[1], gm.specular_color[2]};
        out.metallic = std::clamp(gm.metallic, 0.0f, 1.0f);
        out.smoothness = std::clamp(gm.smoothness, 0.0f, 1.0f);
        out.occlusion = std::clamp(gm.occlusion_strength, 0.0f, 1.0f);
        out.bump_scale = gm.normal_scale;
        out.cutoff = gm.alpha_cutoff;
        for (int i = 0; i < 4; ++i) out.st[static_cast<std::size_t>(i)] = gm.tiling_offset[i];
        out.unlit = (gm.flags & renderer::kUnlit) != 0;
        out.alpha_clip = (gm.flags & renderer::kAlphaClip) != 0;
        out.transparent = (gm.flags & renderer::kTransparent) != 0;
        out.specular_workflow = (gm.flags & renderer::kSpecularWorkflow) != 0;
    } else if (const Value* props = doc.find("properties"); props != nullptr && props->type() == Type::Object) {
        std::array<float, 4> c{};
        if (read_vec4(props->find("_BaseColor"), c) || read_vec4(props->find("_Color"), c) || read_vec4(props->find("_Tint"), c)) {
            out.base_color = {c[0], c[1], c[2]};
            out.base_alpha = c[3];
        }
        if (read_vec4(props->find("_EmissionColor"), c) || read_vec4(props->find("_EmissiveColor"), c)) out.emission = {c[0], c[1], c[2]};
        if (read_vec4(props->find("_BaseMap_ST"), c)) out.st = c;
        if (const Value* m = props->find("_Metallic"); m != nullptr && m->is_number()) out.metallic = std::clamp(static_cast<float>(m->as_double()), 0.0f, 1.0f);
        if (const Value* sm = props->find("_Smoothness"); sm != nullptr && sm->is_number()) out.smoothness = std::clamp(static_cast<float>(sm->as_double()), 0.0f, 1.0f);
        if (const Value* cut = props->find("_Cutoff"); cut != nullptr && cut->is_number()) out.cutoff = std::clamp(static_cast<float>(cut->as_double()), 0.0f, 1.0f);
        if (const Value* ac = props->find("_AlphaClip"); ac != nullptr && ac->type() == Type::Bool) out.alpha_clip = ac->as_bool();
        if (const Value* sf = props->find("_Surface"); sf != nullptr && sf->type() == Type::String) out.transparent = sf->as_string() == "transparent";
        if (const Value* sh = doc.find("shader"); sh != nullptr && sh->type() == Type::String) out.unlit = sh->as_string() == "Unlit" || sh->as_string() == "ParticlesUnlit";
    }
    const auto find_tex = [&](std::string_view slot) -> std::string {
        for (const auto& [k, f] : snap.texture_files) if (k == slot) return f;
        return {};
    };
    const auto find_hash = [&](std::string_view slot) -> std::string_view {
        for (const auto& [k, h] : snap.texture_hashes) if (k == slot) return h;
        return {};
    };
    const auto load_slot = [&](std::string_view slot, bool srgb, bool is_normal) {
        const std::string f = find_tex(slot);
        return f.empty() ? std::shared_ptr<const CachedMipTexture>{} : load_preview_texture_file(f, srgb, is_normal, find_hash(slot));
    };
    out.base_map = load_slot("_BaseMap", true, false);
    if (!out.base_map) out.base_map = load_slot("Base_Map", true, false);
    if (!out.base_map) out.base_map = load_slot("_DiffuseMap", true, false);
    if (!out.base_map) out.base_map = load_slot("Diffuse_Map", true, false);
    if (!out.base_map) out.base_map = load_slot("_MainTex", true, false);
    if (!out.base_map) {
        for (const auto& [k, f] : snap.texture_files) {
            if (k.find("Bump") != std::string::npos || k.find("Normal") != std::string::npos || k.find("Metallic") != std::string::npos ||
                k.find("Spec") != std::string::npos || k.find("Rough") != std::string::npos || k.find("Emission") != std::string::npos ||
                k.find("Emissive") != std::string::npos || k.find("Occlusion") != std::string::npos || k.find("Mask") != std::string::npos ||
                k.find("Detail") != std::string::npos) continue;
            out.base_map = load_preview_texture_file(f, true, false, find_hash(k));
            if (out.base_map) break;
        }
    }
    out.bump_map = load_slot("_BumpMap", false, true);
    if (!out.bump_map) out.bump_map = load_slot("Normal_Map", false, true);
    if (!out.bump_map) out.bump_map = load_slot("_NormalMap", false, true);
    out.metal_map = load_slot(out.specular_workflow ? "_SpecGlossMap" : "_MetallicGlossMap", out.specular_workflow, false);
    if (!out.metal_map && out.specular_workflow) out.metal_map = load_slot("_SpecularColorMap", true, false);
    if (!out.metal_map && !out.specular_workflow) out.metal_map = load_slot("_MetallicMap", false, false);
    out.emission_map = load_slot("_EmissionMap", true, false);
    if (!out.emission_map) out.emission_map = load_slot("Emission_Map", true, false);
    if (!out.emission_map) out.emission_map = load_slot("_EmissiveMap", true, false);
    out.occ_map = load_slot("_OcclusionMap", false, false);
    if (!out.occ_map) out.occ_map = load_slot("Occlusion_Map", false, false);
    return true;
}

struct Hit {
    float t = 1e9f;
    Vec3 p, n, tangent, bitangent;
    float u = 0, v = 0;
    float inv_extent = 1.0f;
    bool is_sphere = false;
    bool hit = false;
};

Hit intersect_sphere(const Vec3& ro, const Vec3& rd) noexcept {
    constexpr float r = 0.88f;
    const float b = dot(ro, rd);
    const float c = dot(ro, ro) - r * r;
    const float d = b * b - c;
    if (d < 0.0f) return {};
    const float t = -b - std::sqrt(d);
    if (t <= 0.01f) return {};
    Hit h;
    h.hit = true;
    h.is_sphere = true;
    h.t = t;
    h.p = ro + rd * t;
    h.n = normalize(h.p);
    h.u = 0.5f + std::atan2(h.n.x, h.n.z) / (2.0f * kPi);
    h.v = 0.5f - std::asin(std::clamp(h.n.y, -1.0f, 1.0f)) / kPi;
    const float xz = std::sqrt(h.n.x * h.n.x + h.n.z * h.n.z);
    h.tangent = xz > 1e-5f ? Vec3{h.n.z / xz, 0.0f, -h.n.x / xz} : Vec3{1.0f, 0.0f, 0.0f};
    h.bitangent = normalize(cross(h.n, h.tangent));
    return h;
}

Hit intersect_cube(const Vec3& ro, const Vec3& rd) noexcept {
    constexpr float half = 0.64f;
    float tmin = -1e9f, tmax = 1e9f;
    int axis = -1;
    float sign = 1.0f;
    const float roa[3] = {ro.x, ro.y, ro.z};
    const float rda[3] = {rd.x, rd.y, rd.z};
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(rda[i]) < 1e-6f) {
            if (roa[i] < -half || roa[i] > half) return {};
            continue;
        }
        float t1 = (-half - roa[i]) / rda[i];
        float t2 = (half - roa[i]) / rda[i];
        float s = -1.0f;
        if (t1 > t2) { std::swap(t1, t2); s = 1.0f; }
        if (t1 > tmin) { tmin = t1; axis = i; sign = s; }
        tmax = std::min(tmax, t2);
        if (tmin > tmax) return {};
    }
    if (tmin <= 0.01f || axis < 0) return {};
    Hit h;
    h.hit = true;
    h.t = tmin;
    h.p = ro + rd * tmin;
    const float inv = 1.0f / (2.0f * half);
    h.inv_extent = inv;
    if (axis == 0) {
        h.n = {sign, 0.0f, 0.0f};
        h.u = (sign > 0 ? -h.p.z : h.p.z) * inv + 0.5f;
        h.v = 0.5f - h.p.y * inv;
        h.tangent = {0.0f, 0.0f, -sign};
        h.bitangent = {0.0f, -1.0f, 0.0f};
    } else if (axis == 1) {
        h.n = {0.0f, sign, 0.0f};
        h.u = h.p.x * inv + 0.5f;
        h.v = (sign > 0 ? h.p.z : -h.p.z) * inv + 0.5f;
        h.tangent = {1.0f, 0.0f, 0.0f};
        h.bitangent = {0.0f, 0.0f, sign};
    } else {
        h.n = {0.0f, 0.0f, sign};
        h.u = (sign > 0 ? h.p.x : -h.p.x) * inv + 0.5f;
        h.v = 0.5f - h.p.y * inv;
        h.tangent = {sign, 0.0f, 0.0f};
        h.bitangent = {0.0f, -1.0f, 0.0f};
    }
    return h;
}

Hit intersect_plane(const Vec3& ro, const Vec3& rd) noexcept {
    constexpr float half = 0.85f;
    if (std::fabs(rd.z) < 1e-6f) return {};
    const float t = -ro.z / rd.z;
    if (t <= 0.01f) return {};
    const Vec3 p = ro + rd * t;
    if (std::fabs(p.x) > half || std::fabs(p.y) > half) return {};
    Hit h;
    h.hit = true;
    h.t = t;
    h.p = p;
    const float flip = rd.z > 0.0f ? -1.0f : 1.0f;
    h.n = {0.0f, 0.0f, flip};
    h.inv_extent = 1.0f / (2.0f * half);
    h.u = p.x * h.inv_extent + 0.5f;
    h.v = 0.5f - p.y * h.inv_extent;
    h.tangent = {flip, 0.0f, 0.0f};
    h.bitangent = {0.0f, -1.0f, 0.0f};
    return h;
}

void hit_uv_diff(const Hit& h, const Vec3& eye, const Vec3& rd_n, float& du, float& dv) noexcept {
    const float denom = dot(rd_n, h.n);
    if (std::fabs(denom) < 1e-4f) { du = dv = 0.0f; return; }
    const float tn = dot(h.p - eye, h.n) / denom;
    const Vec3 pn = eye + rd_n * tn;
    if (h.is_sphere) {
        const Vec3 nn = normalize(pn);
        const float u2 = 0.5f + std::atan2(nn.x, nn.z) / (2.0f * kPi);
        const float v2 = 0.5f - std::asin(std::clamp(nn.y, -1.0f, 1.0f)) / kPi;
        du = u2 - h.u;
        if (du > 0.5f) du -= 1.0f;
        if (du < -0.5f) du += 1.0f;
        dv = v2 - h.v;
        return;
    }
    const Vec3 dp = pn - h.p;
    du = dot(dp, h.tangent) * h.inv_extent;
    dv = dot(dp, h.bitangent) * h.inv_extent;
}

Vec3 aces_tonemap(const Vec3& c) noexcept {
    const auto f = [](float x) noexcept {
        x = std::max(0.0f, x);
        return (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    };
    return {f(c.x), f(c.y), f(c.z)};
}

Vec3 env_color(const Vec3& d, float rough) noexcept {
    const float t = std::clamp(d.y * 0.5f + 0.5f, 0.0f, 1.0f);
    const Vec3 ground{0.10f, 0.11f, 0.13f};
    const Vec3 horizon{0.34f, 0.37f, 0.42f};
    const Vec3 zenith{0.50f, 0.62f, 0.78f};
    Vec3 sky = t < 0.5f ? lerp(ground, horizon, t * 2.0f) : lerp(horizon, zenith, (t - 0.5f) * 2.0f);
    const Vec3 key_dir = normalize({0.58f, 0.72f, 0.40f});
    const float sun = std::max(0.0f, dot(d, key_dir));
    const float gloss = std::pow(sun, std::max(4.0f, (1.0f - rough) * 96.0f)) * (1.2f - rough * 0.8f);
    return sky + Vec3{1.0f, 0.96f, 0.90f} * gloss;
}

Vec3 shade_hit(const PreviewMat& m, const Hit& h, const Vec3& view_dir, float dux, float dvx, float duy, float dvy, float& out_alpha) noexcept {
    const float u = h.u * m.st[0] + m.st[2];
    const float v = h.v * m.st[1] + m.st[3];
    const float sdux = dux * m.st[0], sdvx = dvx * m.st[1];
    const float sduy = duy * m.st[0], sdvy = dvy * m.st[1];
    Vec3 albedo = m.base_color;
    float alpha = m.base_alpha;
    if (m.base_map) {
        const auto s = sample_aniso(*m.base_map, u, v, sdux, sdvx, sduy, sdvy);
        albedo = albedo * Vec3{s[0], s[1], s[2]};
        alpha *= s[3];
    }
    out_alpha = std::clamp(alpha, 0.0f, 1.0f);
    Vec3 emit = m.emission;
    if (m.emission_map) {
        const auto s = sample_aniso(*m.emission_map, u, v, sdux, sdvx, sduy, sdvy);
        emit = emit * Vec3{s[0], s[1], s[2]};
    }
    if (m.unlit) return albedo + emit;
    Vec3 n = h.n;
    if (m.bump_map && std::fabs(m.bump_scale) > 1e-4f) {
        const auto s = sample_aniso(*m.bump_map, u, v, sdux, sdvx, sduy, sdvy);
        const float nx = (s[0] * 2.0f - 1.0f) * m.bump_scale;
        const float ny = (s[1] * 2.0f - 1.0f) * m.bump_scale;
        const float nz = std::sqrt(std::max(0.0f, 1.0f - std::min(1.0f, nx * nx + ny * ny)));
        n = normalize(h.tangent * nx + h.bitangent * ny + h.n * nz);
    }
    float metallic = m.metallic;
    float smoothness = m.smoothness;
    Vec3 f0 = lerp(Vec3{0.04f, 0.04f, 0.04f}, albedo, metallic);
    if (m.metal_map) {
        const auto s = sample_aniso(*m.metal_map, u, v, sdux, sdvx, sduy, sdvy);
        if (m.specular_workflow) {
            f0 = {s[0] * m.spec_color.x, s[1] * m.spec_color.y, s[2] * m.spec_color.z};
            smoothness *= s[3];
        } else {
            metallic *= s[0];
            smoothness *= s[3];
            f0 = lerp(Vec3{0.04f, 0.04f, 0.04f}, albedo, metallic);
        }
    } else if (m.specular_workflow) {
        f0 = m.spec_color;
    }
    float ao = 1.0f;
    if (m.occ_map) {
        const auto s = sample_aniso(*m.occ_map, u, v, sdux, sdvx, sduy, sdvy);
        ao = 1.0f - m.occlusion * (1.0f - s[0]);
    }
    const float rough = std::clamp(1.0f - smoothness, 0.045f, 1.0f);
    const float a2 = rough * rough * rough * rough;
    const float ndv = std::max(0.001f, dot(n, view_dir));
    const Vec3 diff_albedo = m.specular_workflow ? albedo : albedo * (1.0f - metallic);

    const auto light_contrib = [&](const Vec3& ldir, const Vec3& lcol) noexcept -> Vec3 {
        const float ndl = std::max(0.0f, dot(n, ldir));
        if (ndl <= 0.0f) return {};
        const Vec3 hv = normalize(ldir + view_dir);
        const float ndh = std::max(0.0f, dot(n, hv));
        const float vdh = std::max(0.0f, dot(view_dir, hv));
        const float denom = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float D = a2 / std::max(1e-5f, kPi * denom * denom);
        const float k = (rough + 1.0f) * (rough + 1.0f) * 0.125f;
        const float gv = ndv / (ndv * (1.0f - k) + k);
        const float gl = ndl / (ndl * (1.0f - k) + k);
        const float fres = std::pow(1.0f - vdh, 5.0f);
        const Vec3 F = f0 + (Vec3{1.0f, 1.0f, 1.0f} - f0) * fres;
        const Vec3 spec = F * (D * gv * gl / std::max(1e-4f, 4.0f * ndv * ndl));
        const Vec3 kd = (Vec3{1.0f, 1.0f, 1.0f} - F) * (1.0f - metallic);
        return (kd * diff_albedo * (1.0f / kPi) + spec) * lcol * ndl;
    };

    Vec3 color = light_contrib(normalize({0.58f, 0.72f, 0.40f}), {2.4f, 2.32f, 2.20f});
    color = color + light_contrib(normalize({-0.65f, 0.25f, 0.68f}), {0.65f, 0.78f, 0.96f});
    color = color + light_contrib(normalize({-0.25f, 0.45f, -0.86f}), {0.50f, 0.56f, 0.68f});
    const Vec3 refl = normalize(n * (2.0f * dot(n, view_dir)) - view_dir);
    const float fres_env = std::pow(1.0f - ndv, 5.0f);
    const Vec3 F_env = f0 + (Vec3{std::max(1.0f - rough, f0.x), std::max(1.0f - rough, f0.y), std::max(1.0f - rough, f0.z)} - f0) * fres_env;
    color = color + diff_albedo * env_color(n, 1.0f) * (0.42f * ao) + F_env * env_color(refl, rough) * (0.65f * ao);
    return color + emit;
}

Vec3 background_color(std::uint32_t x, std::uint32_t y, std::uint32_t h, bool checker) noexcept {
    if (checker) {
        const bool light = (((x / 10u) + (y / 10u)) & 1u) == 0u;
        return light ? Vec3{0.055f, 0.062f, 0.075f} : Vec3{0.025f, 0.029f, 0.036f};
    }
    const float ty = h > 1 ? static_cast<float>(y) / static_cast<float>(h - 1) : 0.0f;
    return lerp({0.030f, 0.035f, 0.044f}, {0.015f, 0.017f, 0.022f}, ty);
}

std::atomic<std::uint64_t> g_preview_renders{0};
std::atomic<std::uint64_t> g_preview_off_main{0};
}  // namespace

std::uint64_t material_preview_render_count() noexcept { return g_preview_renders.load(std::memory_order_relaxed); }
std::uint64_t material_preview_off_main_renders() noexcept { return g_preview_off_main.load(std::memory_order_relaxed); }

std::uint64_t material_preview_key(std::string_view source) noexcept {
    std::string_view path, shape;
    int yaw_m = 0, pitch_m = 0;
    std::uint32_t w = 0, h = 0;
    if (!parse_preview_source(source, path, shape, yaw_m, pitch_m, w, h)) return 0;
    return core::fnv1a64("matprev:" + std::string(path)) | 1u;
}

bool material_preview_fingerprint(Session& s, std::string_view source, std::uint64_t& key, std::uint64_t& fingerprint, std::uint32_t& width, std::uint32_t& height) {
    std::string_view path, shape;
    int yaw_m = 0, pitch_m = 0;
    if (!parse_preview_source(source, path, shape, yaw_m, pitch_m, width, height)) return false;
    std::string full, error;
    if (!resolve_confined_material(s, path, full, error)) return false;
    platform::FileIdentity mat_fid;
    if (!platform::file_identity(full, mat_fid)) return false;
    std::vector<std::pair<std::string, std::string>> raw_refs;
    if (!cached_material_textures(full, mat_fid, raw_refs)) return false;
    key = core::fnv1a64("matprev:" + std::string(path)) | 1u;
    std::uint64_t h = 14695981039346656037ull;
    hash_sv(h, path);
    hash_sv(h, shape);
    hash_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(yaw_m)));
    hash_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(pitch_m)));
    hash_u64(h, width);
    hash_u64(h, height);
    hash_identity(h, mat_fid);
    const assets::Database* db = s.assets();
    for (const auto& [slot, ref] : raw_refs) {
        hash_sv(h, slot);
        const std::string tex_full = resolve_confined_texture(db, ref);
        hash_sv(h, tex_full);
        platform::FileIdentity tex_fid;
        if (!tex_full.empty() && platform::file_identity(tex_full, tex_fid)) hash_identity(h, tex_fid);
    }
    fingerprint = h | 1u;
    return true;
}

bool prepare_material_preview_snapshot(Session& s, std::string_view source, MaterialPreviewSnapshot& out, std::string& error) {
    std::string_view path, shape;
    int yaw_m = 0, pitch_m = 0;
    std::uint32_t w = 256, h = 256;
    if (!parse_preview_source(source, path, shape, yaw_m, pitch_m, w, h)) { error = "invalid material preview source"; return false; }
    std::uint64_t key = 0, fp = 0;
    if (!material_preview_fingerprint(s, source, key, fp, w, h)) { error = "cannot resolve material " + std::string(path); return false; }
    std::string full;
    if (!resolve_confined_material(s, path, full, error)) return false;
    platform::FileIdentity mat_fid;
    if (!platform::file_identity(full, mat_fid)) { error = "cannot stat material " + std::string(path); return false; }
    std::vector<std::pair<std::string, std::string>> raw_refs;
    if (!cached_material_textures(full, mat_fid, raw_refs)) { error = "cannot read material " + std::string(path); return false; }
    out = MaterialPreviewSnapshot{};
    out.key = key;
    out.fingerprint = fp;
    out.material_file = std::move(full);
    out.shape = std::string(shape);
    out.yaw = static_cast<float>(yaw_m) * 0.001f;
    out.pitch = static_cast<float>(pitch_m) * 0.001f;
    out.width = w;
    out.height = h;
    const assets::Database* db = s.assets();
    for (const auto& [slot, ref] : raw_refs) {
        const std::string tex_full = resolve_confined_texture(db, ref);
        if (!tex_full.empty()) out.texture_files.emplace_back(slot, tex_full);
    }
    return true;
}

bool render_material_preview_snapshot(const MaterialPreviewSnapshot& snap, std::vector<std::uint8_t>& rgba, std::string& error) {
    g_preview_renders.fetch_add(1, std::memory_order_relaxed);
    if (jobs::started() && jobs::current_worker() != 0u) g_preview_off_main.fetch_add(1, std::memory_order_relaxed);
    const std::uint32_t width = std::clamp(snap.width, 16u, 512u);
    const std::uint32_t height = std::clamp(snap.height, 16u, 512u);
    PreviewMat mat;
    if (!load_preview_material_from_snapshot(snap, mat, error)) return false;

    const float clamped_pitch = std::clamp(snap.pitch, -1.35f, 1.35f);
    constexpr float dist = 2.65f;
    const Vec3 eye{
        dist * std::cos(clamped_pitch) * std::sin(snap.yaw),
        dist * std::sin(clamped_pitch),
        dist * std::cos(clamped_pitch) * std::cos(snap.yaw)
    };
    const Vec3 fwd = normalize(eye * -1.0f);
    const Vec3 right = normalize(cross(fwd, {0.0f, 1.0f, 0.0f}));
    const Vec3 up = cross(right, fwd);
    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    constexpr float tan_half = 0.42f;
    const float step_x = (2.0f / static_cast<float>(width)) * aspect * tan_half;
    const float step_y = (2.0f / static_cast<float>(height)) * tan_half;
    const bool show_checker = mat.transparent || mat.alpha_clip;

    rgba.assign(static_cast<std::size_t>(width) * height * 4u, 255u);
    static constexpr float kSub[2] = {0.25f, 0.75f};
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const Vec3 bg = background_color(x, y, height, show_checker);
            Vec3 acc{};
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    const float ndc_x = ((static_cast<float>(x) + kSub[sx]) / static_cast<float>(width) * 2.0f - 1.0f) * aspect * tan_half;
                    const float ndc_y = (1.0f - (static_cast<float>(y) + kSub[sy]) / static_cast<float>(height) * 2.0f) * tan_half;
                    const Vec3 rd = normalize(fwd + right * ndc_x + up * ndc_y);
                    Hit h = snap.shape == "cube" ? intersect_cube(eye, rd) : snap.shape == "plane" ? intersect_plane(eye, rd) : intersect_sphere(eye, rd);
                    Vec3 sample = bg;
                    if (h.hit) {
                        const Vec3 rd_x = normalize(fwd + right * (ndc_x + step_x) + up * ndc_y);
                        const Vec3 rd_y = normalize(fwd + right * ndc_x + up * (ndc_y - step_y));
                        float dux = 0, dvx = 0, duy = 0, dvy = 0;
                        hit_uv_diff(h, eye, rd_x, dux, dvx);
                        hit_uv_diff(h, eye, rd_y, duy, dvy);
                        float alpha = 1.0f;
                        const Vec3 lit = shade_hit(mat, h, rd * -1.0f, dux, dvx, duy, dvy, alpha);
                        if (mat.alpha_clip && alpha < mat.cutoff) sample = bg;
                        else if (mat.transparent) sample = lerp(bg, lit, alpha);
                        else sample = lit;
                    }
                    acc = acc + sample * 0.25f;
                }
            }
            const Vec3 mapped = aces_tonemap(acc);
            const std::size_t o = (static_cast<std::size_t>(y) * width + x) * 4u;
            rgba[o] = core::saturate_cast<std::uint8_t>(std::round(linear_to_srgb(mapped.x) * 255.0f));
            rgba[o + 1] = core::saturate_cast<std::uint8_t>(std::round(linear_to_srgb(mapped.y) * 255.0f));
            rgba[o + 2] = core::saturate_cast<std::uint8_t>(std::round(linear_to_srgb(mapped.z) * 255.0f));
            rgba[o + 3] = 255u;
        }
    }
    return true;
}

bool render_material_preview_image(Session& s, std::string_view path, std::string_view shape, float yaw, float pitch, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba, std::string& error) {
    const int yaw_m = core::saturate_cast<int>(std::round(yaw * 1000.0f));
    const int pitch_m = core::saturate_cast<int>(std::round(pitch * 1000.0f));
    const std::string src = "material:" + std::string(path) + "|" + std::string(shape) + "|" + std::to_string(yaw_m) + "|" + std::to_string(pitch_m) + "|" + std::to_string(std::clamp(width, 16u, 512u)) + "x" + std::to_string(std::clamp(height, 16u, 512u));
    MaterialPreviewSnapshot snap;
    if (!prepare_material_preview_snapshot(s, src, snap, error)) return false;
    snap.yaw = yaw;
    snap.pitch = pitch;
    return render_material_preview_snapshot(snap, rgba, error);
}

}  // namespace jage::editor
