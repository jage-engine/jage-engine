// Octahedral impostor bake (manual chapter 15, "Impostors"): CPU rasteriser, deterministic, no fused multiply-adds.
#include "jage/assets/impostor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>

#include "impostor_read.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"

// No fused multiply-adds: every operation rounds on its own, so a bake gives the same bytes on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace {

Vec3 sub(const Vec3& a, const Vec3& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(const Vec3& a, const Vec3& b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(const Vec3& a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot3(const Vec3& a, const Vec3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross3(const Vec3& a, const Vec3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalized(const Vec3& v) noexcept {
    const float l = std::sqrt(dot3(v, v));
    return l > 0.0f ? Vec3{v.x / l, v.y / l, v.z / l} : v;
}
Vec3 lerp3(const Vec3& a, const Vec3& b, float t) noexcept { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }
float saturate(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }

// sRGB in tables: the decode of every 8-bit code and the midpoint between two codes (encode rounds in sRGB)
struct SrgbTables {
    float to_linear[256];
    float midpoint[256];
};
double srgb_decode(double v) noexcept { return v <= 0.04045 ? v / 12.92 : core::detmath::pow((v + 0.055) / 1.055, 2.4); }
const SrgbTables& srgb_tables() {
    static const SrgbTables tables = [] {
        SrgbTables t{};
        for (int c = 0; c < 256; ++c) {
            t.to_linear[c] = static_cast<float>(srgb_decode(static_cast<double>(c) / 255.0));
            t.midpoint[c] = c == 0 ? -1.0f : static_cast<float>(srgb_decode((static_cast<double>(c) - 0.5) / 255.0));
        }
        return t;
    }();
    return tables;
}
std::uint8_t srgb8(float linear) noexcept {
    const SrgbTables& t = srgb_tables();
    int lo = 0, hi = 255;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (t.midpoint[mid] <= linear) lo = mid; else hi = mid - 1;
    }
    return static_cast<std::uint8_t>(lo);
}
std::uint8_t unorm8(float v) noexcept { return jage::core::saturate_cast<std::uint8_t>(std::floor(saturate(v) * 255.0f + 0.5f)); }

// A material map on the CPU: RGBA float mips (colour decoded to linear), box-filtered, with the texture's sampler state.
struct Texture {
    std::vector<std::vector<float>> mips;
    std::vector<std::uint32_t> widths, heights;
    SamplerSettings sampler;
    [[nodiscard]] bool valid() const noexcept { return !mips.empty(); }
};
Texture make_texture(const Image& source, bool colour, const SamplerSettings& sampler, const MipSettings& mips = {}, bool normal = false) {
    Texture t;
    t.sampler = sampler;
    if (source.width == 0 || source.height == 0 || source.pixels.empty()) return t;
    Image rgba8;
    const Image* img = &source;
    if (source.format != PixelFormat::RGBA8) { convert(source, PixelFormat::RGBA8, rgba8); rgba8.srgb = source.srgb; img = &rgba8; }
    const bool decode = colour && img->srgb;
    const SrgbTables& tables = srgb_tables();
    const auto push = [&](const Image& of) {
        std::vector<float> level(static_cast<std::size_t>(of.width) * of.height * 4);
        for (std::size_t i = 0; i < level.size(); ++i) {
            const std::uint8_t v = of.pixels[i];
            level[i] = decode && (i % 4) != 3 ? tables.to_linear[v] : static_cast<float>(v) / 255.0f;
        }
        t.mips.push_back(std::move(level));
        t.widths.push_back(of.width);
        t.heights.push_back(of.height);
    };
    if (!(mips == MipSettings{})) {
        MipSettings asked = mips;
        asked.edge_u = sampler.wrap_u; asked.edge_v = sampler.wrap_v;
        for (const Image& level : build_mips(*img, normal ? TextureRole::Normal : TextureRole::Color, 0, asked)) push(level);
        return t;
    }
    push(*img);
    std::uint32_t w = img->width, h = img->height;
    while (w > 1 || h > 1) {
        const std::uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        const std::vector<float>& src = t.mips.back();
        std::vector<float> dst(static_cast<std::size_t>(nw) * nh * 4);
        for (std::uint32_t y = 0; y < nh; ++y) for (std::uint32_t x = 0; x < nw; ++x) {
            const std::uint32_t x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1), y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
            for (std::uint32_t c = 0; c < 4; ++c) {
                const float a = src[(static_cast<std::size_t>(y0) * w + x0) * 4 + c], b = src[(static_cast<std::size_t>(y0) * w + x1) * 4 + c];
                const float d = src[(static_cast<std::size_t>(y1) * w + x0) * 4 + c], e = src[(static_cast<std::size_t>(y1) * w + x1) * 4 + c];
                dst[(static_cast<std::size_t>(y) * nw + x) * 4 + c] = ((a + b) + (d + e)) * 0.25f;
            }
        }
        w = nw; h = nh;
        t.mips.push_back(std::move(dst));
        t.widths.push_back(w);
        t.heights.push_back(h);
    }
    return t;
}
// The level of detail of a triangle's samples: half the log2 of texels per sample plus the mip bias, clamped to the chain.
struct Lod { std::uint32_t level = 0; float fraction = 0; };
Lod texture_lod(const Texture& t, float uv_area, float sample_area) noexcept {
    Lod l;
    if (!t.valid() || sample_area <= 0.0f) return l;
    const float ratio = uv_area * static_cast<float>(t.widths[0]) * static_cast<float>(t.heights[0]) / sample_area;
    const std::int64_t top = static_cast<std::int64_t>(t.mips.size() - 1);
    // the integer part and the fraction kept apart, so the integer part stays exact at any level
    std::int64_t whole_level = 0;
    float part = 0.0f;
    if (ratio > 0.0f) {
        int exponent = 0;
        const float mantissa = std::frexp(ratio, &exponent);  // ratio = mantissa * 2^exponent, mantissa in [0.5, 1)
        // log2(2 mantissa) in [0, 1), held below 1 so that (1 + f) / 2 stays below 1
        const float f = std::min(static_cast<float>(core::detmath::log(2.0 * static_cast<double>(mantissa)) / 0.69314718055994530942), 0.9999997f);
        const std::int64_t whole = exponent - 1;  // floor(log2(ratio))
        whole_level = whole >= 0 ? whole / 2 : -((-whole + 1) / 2);  // floor(whole / 2)
        part = (static_cast<float>(whole - 2 * whole_level) + f) * 0.5f;  // in [0, 1)
    } else {
        whole_level = -1;  // no uv area: below the chain (level 0 unless a bias reaches past it)
    }
    part += t.sampler.mip_bias;
    const float carry = std::floor(part);
    const std::int64_t level = whole_level + static_cast<std::int64_t>(carry);
    if (level < 0) return l;
    if (level >= top) { l.level = static_cast<std::uint32_t>(top); return l; }
    l.level = static_cast<std::uint32_t>(level);
    l.fraction = part - carry;
    return l;
}
// A texel index of a level along one axis under a wrap mode (`n` texels)
std::size_t wrap_texel(std::int64_t i, std::uint32_t n, TextureWrap mode) noexcept {
    const std::int64_t m = static_cast<std::int64_t>(n);
    switch (mode) {
        case TextureWrap::Clamp: return static_cast<std::size_t>(std::clamp<std::int64_t>(i, 0, m - 1));
        case TextureWrap::Mirror: { const std::int64_t k = ((i % (2 * m)) + 2 * m) % (2 * m); return static_cast<std::size_t>(k < m ? k : 2 * m - 1 - k); }
        case TextureWrap::MirrorOnce: { const std::int64_t k = i < 0 ? -i - 1 : i; return static_cast<std::size_t>(std::min(k, m - 1)); }
        case TextureWrap::Repeat: break;
    }
    return static_cast<std::size_t>(((i % m) + m) % m);
}
// One level: bilinear, or the nearest texel (point)
std::array<float, 4> sample_level(const Texture& t, std::uint32_t level, float u, float v, bool point) noexcept {
    const std::vector<float>& m = t.mips[level];
    const std::uint32_t w = t.widths[level], h = t.heights[level];
    const TextureWrap wu = t.sampler.wrap_u, wv = t.sampler.wrap_v;
    // Repeat folds the coordinate first (the default wrap, the addressing below then repeats too)
    if (wu == TextureWrap::Repeat) u = u - std::floor(u);
    if (wv == TextureWrap::Repeat) v = v - std::floor(v);
    std::array<float, 4> r{};
    if (point) {
        const std::size_t x = wrap_texel(jage::core::saturate_cast<std::int64_t>(std::floor(u * static_cast<float>(w))), w, wu), y = wrap_texel(jage::core::saturate_cast<std::int64_t>(std::floor(v * static_cast<float>(h))), h, wv);
        for (std::size_t c = 0; c < 4; ++c) r[c] = m[(y * w + x) * 4 + c];
        return r;
    }
    const float x = u * static_cast<float>(w) - 0.5f, y = v * static_cast<float>(h) - 0.5f;
    const float fx = std::floor(x), fy = std::floor(y);
    const float ax = x - fx, ay = y - fy;
    const std::int64_t ix = static_cast<std::int64_t>(fx), iy = static_cast<std::int64_t>(fy);
    const std::size_t x0 = wrap_texel(ix, w, wu), x1 = wrap_texel(ix + 1, w, wu), y0 = wrap_texel(iy, h, wv), y1 = wrap_texel(iy + 1, h, wv);
    for (std::size_t c = 0; c < 4; ++c) {
        const float a = m[(y0 * w + x0) * 4 + c], b = m[(y0 * w + x1) * 4 + c], d = m[(y1 * w + x0) * 4 + c], e = m[(y1 * w + x1) * 4 + c];
        const float top = a + (b - a) * ax, bottom = d + (e - d) * ax;
        r[c] = top + (bottom - top) * ay;
    }
    return r;
}
// Samples under the sampler state: Point nearest level and texel, Bilinear the integer level, Trilinear blends two.
std::array<float, 4> sample(const Texture& t, const Lod& lod, float u, float v) noexcept {
    const std::uint32_t last = static_cast<std::uint32_t>(t.mips.size() - 1);
    switch (t.sampler.filter) {
        case TextureFilter::Point: return sample_level(t, std::min(lod.level + (lod.fraction >= 0.5f ? 1u : 0u), last), u, v, true);
        case TextureFilter::Trilinear: {
            const std::array<float, 4> a = sample_level(t, lod.level, u, v, false);
            if (lod.fraction <= 0.0f || lod.level >= last) return a;
            const std::array<float, 4> b = sample_level(t, lod.level + 1, u, v, false);
            std::array<float, 4> r{};
            for (std::size_t c = 0; c < 4; ++c) r[c] = a[c] + (b[c] - a[c]) * lod.fraction;
            return r;
        }
        case TextureFilter::Bilinear: break;
    }
    return sample_level(t, lod.level, u, v, false);
}

// a two-channel normal texel: x from alpha times red, y from green, slope scaled, z from unit length
Vec3 unpack_scale_normal(const std::array<float, 4>& p, float s) noexcept {
    const float x = (p[3] * p[0] * 2.0f - 1.0f) * s, y = (p[1] * 2.0f - 1.0f) * s;
    return {x, y, std::max(1.0e-16f, std::sqrt(1.0f - saturate(x * x + y * y)))};
}
// lit.slang's unpack_normal: every shader unpacks the same two-channel form (manual 15)
Vec3 unpack_lit_normal(const std::array<float, 4>& p, float s) noexcept { return unpack_scale_normal(p, s); }
// lit.slang's blend_normal_rnm: reoriented normal mapping (Barre-Brisebois and Hill 2012)
Vec3 blend_rnm(const Vec3& n1, const Vec3& n2) noexcept {
    const Vec3 base{n1.x, n1.y, n1.z + 1.0f};
    const Vec3 detail{-n2.x, -n2.y, n2.z};
    const float k = dot3(base, detail);
    return {base.x * k / base.z - detail.x, base.y * k / base.z - detail.y, base.z * k / base.z - detail.z};
}

struct PreparedPart {
    const ImpostorPart* part = nullptr;
    Texture base, metallic_gloss, occlusion, normal, parallax, emission, detail_albedo, detail_normal, detail_mask;
    std::vector<Vec3> normals;  // per vertex (face normals spread when the mesh has none)
};

// A part's maps as CPU textures and its vertex normals (face normals spread, area weighted, where the mesh has none)
void prepare_part(const ImpostorPart& p, PreparedPart& pp) {
    const ImpostorSurface& m = p.surface;
    pp.part = &p;
    pp.base = make_texture(m.base_map, true, m.base_sampler, m.mips[0]);
    pp.metallic_gloss = make_texture(m.metallic_gloss_map, false, m.metallic_gloss_sampler, m.mips[1]);
    pp.occlusion = make_texture(m.occlusion_map, false, m.occlusion_sampler, m.mips[2]);
    pp.normal = make_texture(m.normal_map, false, m.normal_sampler, m.mips[3], true);
    pp.parallax = make_texture(m.parallax_map, false, m.parallax_sampler, m.mips[4]);
    pp.emission = make_texture(m.emission_map, true, m.emission_sampler, m.mips[5]);
    if (m.detail) { pp.detail_albedo = make_texture(m.detail_albedo_map, false, m.detail_albedo_sampler, m.mips[6]); pp.detail_normal = make_texture(m.detail_normal_map, false, m.detail_normal_sampler, m.mips[7], true); pp.detail_mask = make_texture(m.detail_mask, false, m.detail_mask_sampler, m.mips[8]); }
    const std::size_t vn = p.mesh.positions.size();
    if (p.mesh.normals.size() == vn) { pp.normals = p.mesh.normals; return; }
    pp.normals.assign(vn, Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < p.mesh.indices.size(); t += 3) {
        const std::uint32_t a = p.mesh.indices[t], b = p.mesh.indices[t + 1], c = p.mesh.indices[t + 2];
        if (a >= vn || b >= vn || c >= vn) continue;
        const Vec3 f = cross3(sub(p.mesh.positions[b], p.mesh.positions[a]), sub(p.mesh.positions[c], p.mesh.positions[a]));
        pp.normals[a] = add(pp.normals[a], f); pp.normals[b] = add(pp.normals[b], f); pp.normals[c] = add(pp.normals[c], f);
    }
    for (Vec3& n : pp.normals) n = normalized(n);
}

// What one sample of a surface gives the atlases
struct SampleValue { float albedo[3]; Vec3 normal; float metallic, smoothness, occlusion; float emission[3]; };

// A frame's samples (supersampled), resolved into the atlas region
struct SampleBuffer {
    std::vector<float> depth;     // towards the viewer; lowest float: empty
    std::vector<float> values;    // per sample: albedo rgb, normal xyz, metallic, smoothness, occlusion, emission rgb
    static constexpr std::size_t kStride = 12;
};

// The material model at a sample (`dir`: the frame's view direction, `local_y`: object-space height); false: clipped.
struct SampleInputs { Vec2 uv; Vec3 n_geo; Vec4 tangent; bool front; bool has_tangent; float local_y; Lod levels[9]; };
bool shade_sample(const PreparedPart& pp, const SampleInputs& in, const Vec3& dir, SampleValue& out) {
    const ImpostorSurface& m = pp.part->surface;
    Vec2 uv = impostor_material_uv(in.uv, m.tiling_offset);  // lit.slang's base_uv, the large-world ports' unity_uv form
    const Vec3 n0 = normalized(in.n_geo);
    const Vec3 t = normalized(Vec3{in.tangent.x, in.tangent.y, in.tangent.z});
    const float handedness = in.tangent.w >= 0.0f ? 1.0f : -1.0f;
    const Vec3 b = scale(cross3(n0, t), handedness);
    for (int k = 0; k < 3; ++k) out.emission[k] = 0.0f;
    // Lit (lit.slang's shade_lit order): parallax, base and alpha, normal and detail normal, detail albedo, the workflow, occlusion, emission
    if (pp.parallax.valid() && in.has_tangent) {
        const Vec3 view_ts = normalized(Vec3{dot3(t, dir), dot3(b, dir), dot3(n0, dir)});
        const float h = sample(pp.parallax, in.levels[4], uv.x, uv.y)[m.parallax_channel] * m.parallax - m.parallax * m.parallax_surface;
        const float dz = view_ts.z + m.parallax_bias;
        uv = Vec2{uv.x + h * (view_ts.x / dz), uv.y - h * (view_ts.y / dz) * m.parallax_ratio};  // the bitangent points up the image, the uv's v down it
    }
    const std::array<float, 4> base_map = pp.base.valid() ? sample(pp.base, in.levels[0], uv.x, uv.y) : std::array<float, 4>{1, 1, 1, 1};
    float albedo[3];
    // Lit reads no vertex colour (Toon and Flat do, and bake through this model without it)
    for (int k = 0; k < 3; ++k) albedo[k] = base_map[static_cast<std::size_t>(k)] * m.base_color[k];
    float alpha = base_map[3] * m.base_color[3];
    if (m.smoothness_from_albedo_alpha) alpha = m.base_color[3];  // with the smoothness in the base alpha only _BaseColor's alpha counts
    if (m.alpha_clip && alpha < m.cutoff) return false;
    Vec3 normal_ts{0, 0, 1};
    bool has_normal = false;
    if (pp.normal.valid() && in.has_tangent) { normal_ts = unpack_lit_normal(sample(pp.normal, in.levels[3], uv.x, uv.y), m.normal_scale); has_normal = true; }
    float mask = 1.0f;
    if (m.detail) {
        if (pp.detail_mask.valid()) mask = sample(pp.detail_mask, in.levels[8], uv.x, uv.y)[3];
        const Vec2 duv = impostor_material_uv(uv, m.detail_tiling_offset);  // lit.slang's detail_uv: base_uv of the base map's uv
        if (pp.detail_normal.valid() && in.has_tangent) {
            const Vec3 dn = unpack_lit_normal(sample(pp.detail_normal, in.levels[7], duv.x, duv.y), m.detail_normal_scale);
            normal_ts = normalized(lerp3(normal_ts, blend_rnm(normal_ts, dn), mask));
            has_normal = true;
        }
        // source: own, manual 15 "Lit and Complex Lit"
        std::array<float, 4> d{0.5f, 0.5f, 0.5f, 1};
        if (pp.detail_albedo.valid()) d = sample(pp.detail_albedo, in.levels[6], duv.x, duv.y);
        const float strength = mask * (m.detail_scaled ? m.detail_albedo_scale : 1.0f);
        for (int k = 0; k < 3; ++k) {
            const float contrast = 2.0f * d[static_cast<std::size_t>(k)] - 1.0f;
            albedo[k] *= std::max(0.0f, 1.0f + strength * contrast);
        }
    }
    Vec3 n = n0;
    if (has_normal) n = normalized(add(add(scale(t, normal_ts.x), scale(b, normal_ts.y)), scale(n0, normal_ts.z)));
    if (!in.front) n = scale(n, -1.0f);
    const std::array<float, 4> mg = pp.metallic_gloss.valid() ? sample(pp.metallic_gloss, in.levels[1], uv.x, uv.y) : std::array<float, 4>{1, 1, 1, 1};
    const float gloss = m.smoothness_from_albedo_alpha ? base_map[3] : mg[3];
    out.smoothness = gloss * m.smoothness;
    if (m.specular_workflow) {
        float spec[3];
        for (int k = 0; k < 3; ++k) spec[k] = pp.metallic_gloss.valid() ? mg[static_cast<std::size_t>(k)] : m.specular_color[k];
        if (!pp.metallic_gloss.valid() && std::max({spec[0], spec[1], spec[2]}) <= 0.25f) {
            out.metallic = 0.0f;
        } else {
            const float r = std::max({spec[0], spec[1], spec[2]});
            const float metallic = std::max(0.0f, 1.0f - (1.0f - r) / 0.96f);
            const float diffuse_scale = metallic > 0.0f ? 1.0f : (1.0f - r) / 0.96f;
            for (float& a : albedo) a = a * diffuse_scale;
            out.metallic = metallic;
        }
    } else {
        out.metallic = pp.metallic_gloss.valid() ? mg[0] : m.metallic;
    }
    out.occlusion = pp.occlusion.valid() ? 1.0f + (sample(pp.occlusion, in.levels[2], uv.x, uv.y)[1] - 1.0f) * m.occlusion_strength : 1.0f;
    if (m.emission[0] != 0.0f || m.emission[1] != 0.0f || m.emission[2] != 0.0f) {
        const std::array<float, 4> e = pp.emission.valid() ? sample(pp.emission, in.levels[5], uv.x, uv.y) : std::array<float, 4>{1, 1, 1, 1};
        for (int k = 0; k < 3; ++k) out.emission[k] = e[static_cast<std::size_t>(k)] * m.emission[k];
    }
    for (int k = 0; k < 3; ++k) out.albedo[k] = albedo[k];
    out.normal = n;
    return true;
}

// a frame's resolved texels before quantising the emission (it takes the whole atlas's largest value)
struct FrameResult { std::uint32_t covered = 0; std::vector<float> emission; };

std::uint8_t depth_code(float d_norm) noexcept {
    const float c = std::clamp(d_norm, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(1u + core::saturate_cast<std::uint32_t>(std::floor(c * 254.0f + 0.5f)));
}

void bake_frame(std::span<const PreparedPart> parts, const ImpostorSettings& s, const Vec3& centre, float radius, std::uint32_t frame, bool emissive, ImpostorBlob& out, std::vector<std::uint8_t>& full_surface, FrameResult& result) {
    note_derivation_work();
    const std::uint32_t fx = frame % s.frames, fy = frame / s.frames;
    const Vec3 dir = impostor_frame_direction(fx, fy, s.frames, s.layout);
    Vec3 right, up;
    impostor_frame_basis(dir, right, up);
    const std::uint32_t ss = s.supersample, fw = out.frame_width, fh = out.frame_height;
    const std::uint32_t side_w = fw * ss, side_h = fh * ss;
    const std::size_t count = static_cast<std::size_t>(side_w) * side_h;
    SampleBuffer buf;
    buf.depth.assign(count, std::numeric_limits<float>::lowest());
    buf.values.assign(count * SampleBuffer::kStride, 0.0f);
    // texel size stays the uncropped square's (frame_size over 2 * radius), cut about the centre to fw x fh
    const float to_samples = static_cast<float>(s.frame_size * ss) / (2.0f * radius);
    const float half_w = static_cast<float>(side_w) * 0.5f, half_h = static_cast<float>(side_h) * 0.5f;
    for (const PreparedPart& pp : parts) {
        const MeshPrimitive& mesh = pp.part->mesh;
        const ImpostorSurface& m = pp.part->surface;
        const std::vector<Vec3>& positions = mesh.positions;
        const std::size_t vn = positions.size();
        if (vn == 0 || mesh.indices.size() < 3) continue;
        std::vector<float> px(vn), py(vn), pz(vn);
        for (std::size_t i = 0; i < vn; ++i) {
            const Vec3 local = sub(positions[i], centre);
            px[i] = half_w + dot3(local, right) * to_samples;
            py[i] = half_h - dot3(local, up) * to_samples;
            pz[i] = dot3(local, dir);
        }
        const bool has_uv = mesh.uv0.size() == vn, has_tangent = mesh.tangents.size() == vn;
        const bool both_faces = m.double_sided;
        const Texture* maps[9] = {&pp.base, &pp.metallic_gloss, &pp.occlusion, &pp.normal, &pp.parallax, &pp.emission, &pp.detail_albedo, &pp.detail_normal, &pp.detail_mask};
        for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
            const std::uint32_t i0 = mesh.indices[t], i1 = mesh.indices[t + 1], i2 = mesh.indices[t + 2];
            if (i0 >= vn || i1 >= vn || i2 >= vn) continue;
            const Vec3 face = cross3(sub(positions[i1], positions[i0]), sub(positions[i2], positions[i0]));
            const float facing = dot3(face, dir);
            if (facing == 0.0f || (facing < 0.0f && !both_faces)) continue;
            const bool front = facing > 0.0f || !m.flip_back_normals;
            const float area = (px[i1] - px[i0]) * (py[i2] - py[i0]) - (py[i1] - py[i0]) * (px[i2] - px[i0]);
            if (area == 0.0f) continue;
            const float min_x = std::min({px[i0], px[i1], px[i2]}), max_x = std::max({px[i0], px[i1], px[i2]});
            const float min_y = std::min({py[i0], py[i1], py[i2]}), max_y = std::max({py[i0], py[i1], py[i2]});
            if (max_x < 0.0f || max_y < 0.0f || min_x >= static_cast<float>(side_w) || min_y >= static_cast<float>(side_h)) continue;
            const std::uint32_t x0 = static_cast<std::uint32_t>(std::max(0.0f, std::floor(min_x - 0.5f))), x1 = static_cast<std::uint32_t>(std::min(static_cast<float>(side_w - 1), std::floor(max_x)));
            const std::uint32_t y0 = static_cast<std::uint32_t>(std::max(0.0f, std::floor(min_y - 0.5f))), y1 = static_cast<std::uint32_t>(std::min(static_cast<float>(side_h - 1), std::floor(max_y)));
            float uv_area = 0.0f;
            if (has_uv) {
                const Vec2& a = mesh.uv0[i0]; const Vec2& b2 = mesh.uv0[i1]; const Vec2& c = mesh.uv0[i2];
                uv_area = std::fabs(((b2.x - a.x) * (c.y - a.y) - (b2.y - a.y) * (c.x - a.x)) * m.tiling_offset[0] * m.tiling_offset[1]);
            }
            SampleInputs in{};
            for (int k = 0; k < 9; ++k) in.levels[k] = texture_lod(*maps[k], uv_area * (k >= 6 && k <= 7 ? m.detail_tiling_offset[0] * m.detail_tiling_offset[1] : 1.0f), std::fabs(area));
            in.front = front;
            in.has_tangent = has_tangent;
            for (std::uint32_t y = y0; y <= y1; ++y) for (std::uint32_t x = x0; x <= x1; ++x) {
                const float cx = static_cast<float>(x) + 0.5f, cy = static_cast<float>(y) + 0.5f;
                const float w0 = (px[i2] - px[i1]) * (cy - py[i1]) - (py[i2] - py[i1]) * (cx - px[i1]);
                const float w1 = (px[i0] - px[i2]) * (cy - py[i2]) - (py[i0] - py[i2]) * (cx - px[i2]);
                const float w2 = (px[i1] - px[i0]) * (cy - py[i0]) - (py[i1] - py[i0]) * (cx - px[i0]);
                if (area > 0.0f ? (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) : (w0 > 0.0f || w1 > 0.0f || w2 > 0.0f)) continue;
                const float b0 = w0 / area, b1 = w1 / area, b2 = w2 / area;
                const float z = (b0 * pz[i0] + b1 * pz[i1]) + b2 * pz[i2];
                const std::size_t si = static_cast<std::size_t>(y) * side_w + x;
                if (!(z > buf.depth[si])) continue;
                in.uv = has_uv ? Vec2{(b0 * mesh.uv0[i0].x + b1 * mesh.uv0[i1].x) + b2 * mesh.uv0[i2].x, (b0 * mesh.uv0[i0].y + b1 * mesh.uv0[i1].y) + b2 * mesh.uv0[i2].y} : Vec2{0, 0};
                const Vec3& n0 = pp.normals[i0]; const Vec3& n1 = pp.normals[i1]; const Vec3& n2 = pp.normals[i2];
                in.n_geo = Vec3{(b0 * n0.x + b1 * n1.x) + b2 * n2.x, (b0 * n0.y + b1 * n1.y) + b2 * n2.y, (b0 * n0.z + b1 * n1.z) + b2 * n2.z};
                if (has_tangent) { const Vec4& t0 = mesh.tangents[i0]; const Vec4& t1 = mesh.tangents[i1]; const Vec4& t2 = mesh.tangents[i2]; in.tangent = Vec4{(b0 * t0.x + b1 * t1.x) + b2 * t2.x, (b0 * t0.y + b1 * t1.y) + b2 * t2.y, (b0 * t0.z + b1 * t1.z) + b2 * t2.z, t0.w}; }
                else in.tangent = Vec4{1, 0, 0, 1};
                in.local_y = (b0 * mesh.positions[i0].y + b1 * mesh.positions[i1].y) + b2 * mesh.positions[i2].y;
                SampleValue sv{};
                if (!shade_sample(pp, in, dir, sv)) continue;
                buf.depth[si] = z;
                float* v = &buf.values[si * SampleBuffer::kStride];
                v[0] = sv.albedo[0]; v[1] = sv.albedo[1]; v[2] = sv.albedo[2];
                v[3] = sv.normal.x; v[4] = sv.normal.y; v[5] = sv.normal.z;
                v[6] = sv.metallic; v[7] = sv.smoothness; v[8] = sv.occlusion;
                v[9] = sv.emission[0]; v[10] = sv.emission[1]; v[11] = sv.emission[2];
            }
        }
    }
    const std::uint32_t ox = fx * fw, oy = fy * fh;
    if (emissive) result.emission.assign(static_cast<std::size_t>(fw) * fh * 3, 0.0f);
    const float inv_2r = 1.0f / (2.0f * radius);
    for (std::uint32_t ty = 0; ty < fh; ++ty) for (std::uint32_t tx = 0; tx < fw; ++tx) {
        float acc[SampleBuffer::kStride] = {};
        float depth = 0.0f;
        std::uint32_t k = 0;
        for (std::uint32_t sy = 0; sy < ss; ++sy) for (std::uint32_t sx = 0; sx < ss; ++sx) {
            const std::size_t si = static_cast<std::size_t>(ty * ss + sy) * side_w + (tx * ss + sx);
            if (buf.depth[si] == std::numeric_limits<float>::lowest()) continue;
            ++k;
            depth += buf.depth[si];
            for (std::size_t c = 0; c < SampleBuffer::kStride; ++c) acc[c] += buf.values[si * SampleBuffer::kStride + c];
        }
        const std::size_t idx = static_cast<std::size_t>(oy + ty) * out.atlas_width + (ox + tx);
        const std::size_t o = idx * 4;
        if (k == 0) { out.albedo[o + 3] = 0; out.depth[idx] = 0; continue; }
        const float inv = 1.0f / static_cast<float>(k);
        ++result.covered;
        out.albedo[o] = srgb8(acc[0] * inv); out.albedo[o + 1] = srgb8(acc[1] * inv); out.albedo[o + 2] = srgb8(acc[2] * inv);
        out.albedo[o + 3] = std::max<std::uint8_t>(1, unorm8(static_cast<float>(k) / static_cast<float>(ss * ss)));
        // normal holds the samples' mean object-space normal (rgb), shorter the more they differ, and occlusion (a); depth holds sentinel code 1..255
        const Vec3 n = scale(Vec3{acc[3], acc[4], acc[5]}, inv);
        out.normal[o] = unorm8(n.x * 0.5f + 0.5f); out.normal[o + 1] = unorm8(n.y * 0.5f + 0.5f); out.normal[o + 2] = unorm8(n.z * 0.5f + 0.5f);
        out.normal[o + 3] = unorm8(acc[8] * inv);
        out.depth[idx] = depth_code(0.5f + depth * inv * inv_2r);
        full_surface[o] = unorm8(acc[6] * inv); full_surface[o + 1] = unorm8(acc[7] * inv); full_surface[o + 2] = 0; full_surface[o + 3] = 255;
        if (emissive) for (std::size_t c = 0; c < 3; ++c) result.emission[(static_cast<std::size_t>(ty) * fw + tx) * 3 + c] = acc[9 + c] * inv;
    }
}

struct GridFrameBasis { Vec3 dir, right, up; std::uint32_t ox, oy; };

// Half-size surface (metallic, smoothness, T, visibility v) for one frame from full-res channels and all frames' depths.
void build_surface_frame(const ImpostorBlob& blob, std::span<const std::uint8_t> full_surface, std::span<const GridFrameBasis> grid, std::uint32_t frame, std::vector<std::uint8_t>& out_surface) {
    const std::uint32_t fw = blob.frame_width, fh = blob.frame_height;
    const std::uint32_t hw = fw / 2, hh = fh / 2;
    const std::uint32_t sw = blob.atlas_width / 2;
    const std::uint32_t fx = frame % blob.settings.frames, fy = frame / blob.settings.frames;
    const std::uint32_t ox = fx * fw, oy = fy * fh, sox = fx * hw, soy = fy * hh;
    const GridFrameBasis& fb = grid[frame];
    const float radius = blob.radius;
    const float crop_x = static_cast<float>(fw) / static_cast<float>(blob.settings.frame_size);
    const float crop_y = static_cast<float>(fh) / static_cast<float>(blob.settings.frame_size);
    const float inv_2r_cx = 1.0f / (2.0f * radius * crop_x);
    const float inv_2r_cy = 1.0f / (2.0f * radius * crop_y);
    const float bias = 3.0f * radius / static_cast<float>(blob.settings.frame_size);
    const std::uint32_t kUnset = 0xFFFFFFFFu;
    std::vector<std::uint32_t> ring(static_cast<std::size_t>(hw) * hh, kUnset);
    std::vector<std::uint32_t> frontier;
    auto sat = [&](std::uint32_t x, std::uint32_t y) { return (static_cast<std::size_t>(soy + y) * sw + (sox + x)) * 4; };
    for (std::uint32_t hy = 0; hy < hh; ++hy) for (std::uint32_t hx = 0; hx < hw; ++hx) {
        std::uint32_t sum_m = 0, sum_s = 0, sum_t = 0, cov = 0;
        std::uint8_t best_code = 0;
        std::uint32_t best_tx = 0, best_ty = 0;
        for (std::uint32_t dy = 0; dy < 2; ++dy) for (std::uint32_t dx = 0; dx < 2; ++dx) {
            const std::uint32_t tx = hx * 2 + dx, ty = hy * 2 + dy;
            const std::size_t idx = static_cast<std::size_t>(oy + ty) * blob.atlas_width + (ox + tx);
            const std::uint8_t dc = blob.depth[idx];
            if (dc == 0) continue;
            const std::size_t fo = idx * 4;
            sum_m += full_surface[fo]; sum_s += full_surface[fo + 1]; sum_t += full_surface[fo + 2];
            ++cov;
            if (dc > best_code) { best_code = dc; best_tx = tx; best_ty = ty; }
        }
        if (cov == 0) continue;
        // reconstruct the frontmost covered texel's local point and normal for depth-grid sky visibility
        const std::size_t bidx = static_cast<std::size_t>(oy + best_ty) * blob.atlas_width + (ox + best_tx);
        const float u = (static_cast<float>(best_tx) + 0.5f) / static_cast<float>(fw);
        const float v = (static_cast<float>(best_ty) + 0.5f) / static_cast<float>(fh);
        const float rx = (u * 2.0f - 1.0f) * crop_x * radius;
        const float ry = (1.0f - v * 2.0f) * crop_y * radius;
        const float rz = ((static_cast<float>(best_code - 1u) / 254.0f) * 2.0f - 1.0f) * radius;
        const Vec3 local = add(add(scale(fb.right, rx), scale(fb.up, ry)), scale(fb.dir, rz));
        const Vec3 nrm = normalized(Vec3{static_cast<float>(blob.normal[bidx * 4]) / 255.0f * 2.0f - 1.0f,
                                         static_cast<float>(blob.normal[bidx * 4 + 1]) / 255.0f * 2.0f - 1.0f,
                                         static_cast<float>(blob.normal[bidx * 4 + 2]) / 255.0f * 2.0f - 1.0f});
        float vis_n = 0.0f, tot_n = 0.0f, vis_up = 0.0f, tot_up = 0.0f;
        for (const GridFrameBasis& g : grid) {
            if (!(g.dir.y > 0.0f)) continue;
            const float wn = std::max(0.0f, dot3(nrm, g.dir));
            const float wu = g.dir.y;
            const float gu = 0.5f + dot3(local, g.right) * inv_2r_cx;
            const float gv = 0.5f - dot3(local, g.up) * inv_2r_cy;
            bool visible = true;
            if (gu >= 0.0f && gu < 1.0f && gv >= 0.0f && gv < 1.0f) {
                const std::uint32_t gx = std::min(fw - 1, core::saturate_cast<std::uint32_t>(std::floor(gu * static_cast<float>(fw))));
                const std::uint32_t gy = std::min(fh - 1, core::saturate_cast<std::uint32_t>(std::floor(gv * static_cast<float>(fh))));
                const std::uint8_t gc = blob.depth[static_cast<std::size_t>(g.oy + gy) * blob.atlas_width + (g.ox + gx)];
                if (gc != 0) {
                    const float zg = ((static_cast<float>(gc - 1u) / 254.0f) * 2.0f - 1.0f) * radius;
                    const float zp = dot3(local, g.dir);
                    visible = zg <= zp + bias;
                }
            }
            tot_n += wn;
            tot_up += wu;
            if (visible) { vis_n += wn; vis_up += wu; }
        }
        const float vis = tot_n > 1e-6f ? (vis_n / tot_n) : (tot_up > 1e-6f ? (vis_up / tot_up) : 1.0f);
        const std::size_t so = sat(hx, hy);
        out_surface[so] = static_cast<std::uint8_t>((sum_m + cov / 2u) / cov);
        out_surface[so + 1] = static_cast<std::uint8_t>((sum_s + cov / 2u) / cov);
        out_surface[so + 2] = static_cast<std::uint8_t>((sum_t + cov / 2u) / cov);
        out_surface[so + 3] = unorm8(vis);
        ring[static_cast<std::size_t>(hy) * hw + hx] = 0;
        frontier.push_back(hy * hw + hx);
    }
    if (frontier.empty()) {
        for (std::uint32_t y = 0; y < hh; ++y) for (std::uint32_t x = 0; x < hw; ++x) {
            const std::size_t o = sat(x, y);
            out_surface[o] = 0; out_surface[o + 1] = 0; out_surface[o + 2] = 0; out_surface[o + 3] = 255;
        }
        return;
    }
    for (std::uint32_t level = 1; !frontier.empty(); ++level) {
        std::vector<std::uint32_t> next;
        for (const std::uint32_t i : frontier) {
            const std::int32_t x = static_cast<std::int32_t>(i % hw), y = static_cast<std::int32_t>(i / hw);
            for (std::int32_t dy = -1; dy <= 1; ++dy) for (std::int32_t dx = -1; dx <= 1; ++dx) {
                const std::int32_t nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= static_cast<std::int32_t>(hw) || ny >= static_cast<std::int32_t>(hh)) continue;
                const std::uint32_t q = static_cast<std::uint32_t>(ny) * hw + static_cast<std::uint32_t>(nx);
                if (ring[q] != kUnset) continue;
                ring[q] = level;
                next.push_back(q);
            }
        }
        std::sort(next.begin(), next.end());
        for (const std::uint32_t q : next) {
            const std::int32_t x = static_cast<std::int32_t>(q % hw), y = static_cast<std::int32_t>(q / hw);
            std::uint32_t sum[4] = {}, n = 0;
            for (std::int32_t dy = -1; dy <= 1; ++dy) for (std::int32_t dx = -1; dx <= 1; ++dx) {
                const std::int32_t nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= static_cast<std::int32_t>(hw) || ny >= static_cast<std::int32_t>(hh)) continue;
                if (ring[static_cast<std::uint32_t>(ny) * hw + static_cast<std::uint32_t>(nx)] >= level) continue;
                const std::size_t o = sat(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(ny));
                for (std::size_t c = 0; c < 4; ++c) sum[c] += out_surface[o + c];
                ++n;
            }
            const std::size_t o = sat(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            for (std::size_t c = 0; c < 4; ++c) out_surface[o + c] = static_cast<std::uint8_t>((sum[c] + n / 2u) / n);
        }
        frontier = std::move(next);
    }
}

// Dilation inside a frame, ring by ring: empty texels stay depth 0 and alpha 0; albedo, normal+occlusion and emission dilate.
void dilate_frame(const ImpostorSettings& s, std::uint32_t frame, ImpostorBlob& out) {
    const std::uint32_t fw = out.frame_width, fh = out.frame_height, aw = out.atlas_width;
    const std::uint32_t ox = (frame % s.frames) * fw, oy = (frame / s.frames) * fh;
    const bool emissive = !out.emission.empty();
    auto at = [&](std::uint32_t x, std::uint32_t y) { return (static_cast<std::size_t>(oy + y) * aw + (ox + x)) * 4; };
    const std::uint32_t kUnset = 0xFFFFFFFFu;
    std::vector<std::uint32_t> ring(static_cast<std::size_t>(fw) * fh, kUnset);
    std::vector<std::uint32_t> frontier;
    for (std::uint32_t y = 0; y < fh; ++y) for (std::uint32_t x = 0; x < fw; ++x) if (out.albedo[at(x, y) + 3] != 0) { ring[static_cast<std::size_t>(y) * fw + x] = 0; frontier.push_back(y * fw + x); }
    if (frontier.empty()) {
        for (std::uint32_t y = 0; y < fh; ++y) for (std::uint32_t x = 0; x < fw; ++x) {
            const std::size_t o = at(x, y);
            out.albedo[o] = out.albedo[o + 1] = out.albedo[o + 2] = 0;
            out.normal[o] = 128; out.normal[o + 1] = 128; out.normal[o + 2] = 255; out.normal[o + 3] = 255;
            if (emissive) { out.emission[o] = out.emission[o + 1] = out.emission[o + 2] = 0; out.emission[o + 3] = 255; }
        }
        return;
    }
    for (std::uint32_t level = 1; !frontier.empty(); ++level) {
        std::vector<std::uint32_t> next;
        for (const std::uint32_t i : frontier) {
            const std::int32_t x = static_cast<std::int32_t>(i % fw), y = static_cast<std::int32_t>(i / fw);
            for (std::int32_t dy = -1; dy <= 1; ++dy) for (std::int32_t dx = -1; dx <= 1; ++dx) {
                const std::int32_t nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= static_cast<std::int32_t>(fw) || ny >= static_cast<std::int32_t>(fh)) continue;
                const std::uint32_t q = static_cast<std::uint32_t>(ny) * fw + static_cast<std::uint32_t>(nx);
                if (ring[q] != kUnset) continue;
                ring[q] = level;
                next.push_back(q);
            }
        }
        std::sort(next.begin(), next.end());
        for (const std::uint32_t q : next) {
            const std::int32_t x = static_cast<std::int32_t>(q % fw), y = static_cast<std::int32_t>(q / fw);
            std::uint32_t sum[10] = {};
            std::uint32_t n = 0;
            for (std::int32_t dy = -1; dy <= 1; ++dy) for (std::int32_t dx = -1; dx <= 1; ++dx) {
                const std::int32_t nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= static_cast<std::int32_t>(fw) || ny >= static_cast<std::int32_t>(fh)) continue;
                if (ring[static_cast<std::uint32_t>(ny) * fw + static_cast<std::uint32_t>(nx)] >= level) continue;
                const std::size_t o = at(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(ny));
                for (std::size_t c = 0; c < 3; ++c) sum[c] += out.albedo[o + c];
                for (std::size_t c = 0; c < 4; ++c) sum[3 + c] += out.normal[o + c];
                if (emissive) for (std::size_t c = 0; c < 3; ++c) sum[7 + c] += out.emission[o + c];
                ++n;
            }
            const std::size_t o = at(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            auto mean = [n](std::uint32_t v) { return static_cast<std::uint8_t>((v + n / 2) / n); };
            for (std::size_t c = 0; c < 3; ++c) out.albedo[o + c] = mean(sum[c]);
            out.albedo[o + 3] = 0;
            for (std::size_t c = 0; c < 4; ++c) out.normal[o + c] = mean(sum[3 + c]);
            if (emissive) { for (std::size_t c = 0; c < 3; ++c) out.emission[o + c] = mean(sum[7 + c]); out.emission[o + 3] = 255; }
        }
        frontier = std::move(next);
    }
}

void put(std::vector<std::uint8_t>& out, const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); out.insert(out.end(), b, b + n); }
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) { put(out, &v, 4); }
void put_bytes(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& v) { put_u32(out, static_cast<std::uint32_t>(v.size())); out.insert(out.end(), v.begin(), v.end()); }
using impostor::get;
bool get_bytes(std::span<const std::uint8_t> in, std::size_t& pos, std::vector<std::uint8_t>& out) {
    std::uint32_t n = 0;
    if (!get(in, pos, &n, 4) || n > in.size() - pos) return false;
    out.assign(in.begin() + static_cast<std::ptrdiff_t>(pos), in.begin() + static_cast<std::ptrdiff_t>(pos + n));
    pos += n;
    return true;
}

}  // namespace

// ---- public API -------------------------------------------------------------------------

bool valid_impostor_settings(const ImpostorSettings& s, std::string& error) {
    if (s.frames < 2 || s.frames > 32) { error = "impostor frames must lie in 2..32"; return false; }
    if (s.frame_size < 16 || s.frame_size > 1024 || (s.frame_size & (s.frame_size - 1)) != 0) { error = "impostor frame_size must be a power of two in 16..1024"; return false; }
    if (s.supersample < 1 || s.supersample > 4) { error = "impostor supersample must lie in 1..4"; return false; }
    return true;
}

bool valid_impostor_frame_dims(const ImpostorSettings& s, std::uint32_t frame_width, std::uint32_t frame_height) noexcept {
    std::string err;
    if (!valid_impostor_settings(s, err)) return false;
    const std::uint32_t q = s.frame_size / 4;
    if (q == 0 || frame_width == 0 || frame_height == 0 || frame_width > s.frame_size || frame_height > s.frame_size) return false;
    if (frame_width % q != 0 || frame_height % q != 0) return false;
    // half-size surface frame must keep whole 4x4 blocks
    if ((frame_width / 2) < 4 || (frame_height / 2) < 4 || (frame_width / 2) % 4 != 0 || (frame_height / 2) % 4 != 0) return false;
    return true;
}

void impostor_frame_crop(std::span<const ImpostorPart> parts, const ImpostorSettings& settings, const float center[3], float radius, std::uint32_t& frame_width, std::uint32_t& frame_height) {
    if (!(radius > 0.0f) || settings.frame_size < 16) { frame_width = frame_height = settings.frame_size; return; }
    const Vec3 c{center[0], center[1], center[2]};
    const std::uint32_t frame_count = settings.frames * settings.frames;
    float max_x = 0.0f, max_y = 0.0f;
    for (std::uint32_t f = 0; f < frame_count; ++f) {
        const Vec3 dir = impostor_frame_direction(f % settings.frames, f / settings.frames, settings.frames, settings.layout);
        Vec3 right, up;
        impostor_frame_basis(dir, right, up);
        for (const ImpostorPart& p : parts) for (std::size_t i = 0; i < p.mesh.positions.size(); ++i) {
            const Vec3 local = sub(p.mesh.positions[i], c);
            max_x = std::max(max_x, std::fabs(dot3(local, right)) / radius);
            max_y = std::max(max_y, std::fabs(dot3(local, up)) / radius);
        }
    }
    const float margin = 1.0f / static_cast<float>(settings.frame_size);
    const std::uint32_t q = settings.frame_size / 4;
    auto round_q = [&](float share) -> std::uint32_t {
        std::uint32_t n = std::clamp(jage::core::saturate_cast<std::uint32_t>(std::ceil((share + margin) * 4.0f)), 1u, 4u);
        while (n < 4u && (((n * q) / 2u) < 4u || ((n * q) / 2u) % 4u != 0u)) ++n;
        return n * q;
    };
    frame_width = round_q(max_x);
    frame_height = round_q(max_y);
}

namespace {
// The cutoff on the filtered coverage that draws as much area as the texels cover; a quarter point of each covered texel stands for its quarter.
float coverage_cutoff(const ImpostorBlob& b) {
    std::array<std::uint64_t, 256> points{};
    std::uint64_t covered = 0;
    const std::uint32_t fw = b.frame_width, fh = b.frame_height;
    for (std::uint32_t oy = 0; oy < b.atlas_height; oy += fh) for (std::uint32_t ox = 0; ox < b.atlas_width; ox += fw)
        for (std::uint32_t y = 0; y < fh; ++y) for (std::uint32_t x = 0; x < fw; ++x) {
            const auto index = [&](std::uint32_t tx, std::uint32_t ty) { return static_cast<std::size_t>(oy + ty) * b.atlas_width + ox + tx; };
            const auto at = [&](std::uint32_t tx, std::uint32_t ty) { return std::uint32_t{b.albedo[index(tx, ty) * 4 + 3]}; };
            if (b.depth[index(x, y)] == 0) continue;
            covered += 4u * at(x, y);
            for (const std::uint32_t qx : {x > 0 ? x - 1 : 0u, std::min(x + 1, fw - 1)}) for (const std::uint32_t qy : {y > 0 ? y - 1 : 0u, std::min(y + 1, fh - 1)})
                ++points[(9 * at(x, y) + 3 * at(qx, y) + 3 * at(x, qy) + at(qx, qy) + 8) / 16];
        }
    // of the cutoffs that draw the area within half a percent the nearest to one half, else the one that comes closest
    std::uint64_t drawn = 0, least = ~std::uint64_t{0};
    float cutoff = 0.5f;
    for (std::uint32_t code = 255; code > 0; --code) {
        if (points[code] == 0) continue;
        std::uint32_t below = code - 1;
        while (below > 0 && points[below] == 0) --below;
        drawn += points[code] * 255;
        const std::uint64_t off = std::max(covered / 200, drawn > covered ? drawn - covered : covered - drawn);
        const float at = std::clamp(0.5f, (static_cast<float>(below) + 0.5f) / 255.0f, (static_cast<float>(code) - 0.5f) / 255.0f);
        if (off < least || (off == least && std::fabs(at - 0.5f) < std::fabs(cutoff - 0.5f))) { least = off; cutoff = at; }
    }
    return std::clamp(cutoff, 0.25f, 0.75f);
}

float normals_away(const ImpostorBlob& b) {
    std::uint64_t all = 0, away = 0;
    for (std::uint32_t y = 0; y < b.atlas_height; ++y) for (std::uint32_t frame = 0; frame < b.settings.frames; ++frame) {
        const Vec3 d = impostor_frame_direction(frame, y / b.frame_height, b.settings.frames, b.settings.layout);
        for (std::uint32_t x = frame * b.frame_width; x < (frame + 1) * b.frame_width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * b.atlas_width + x) * 4;
            const std::uint32_t covered = b.albedo[i + 3];
            if (covered == 0) continue;
            const auto axis = [&](std::size_t c) { return static_cast<float>(b.normal[i + c]) / 127.5f - 1.0f; };
            all += covered;
            if (axis(0) * d.x + axis(1) * d.y + axis(2) * d.z < -0.1f) away += covered;
        }
    }
    return all > 0 ? static_cast<float>(static_cast<double>(away) / static_cast<double>(all)) : 0.0f;
}
}  // namespace

void impostor_finalize_atlases(ImpostorBlob& blob, std::span<const std::uint8_t> full_surface_rgba) {
    blob.cutoff = coverage_cutoff(blob);
    blob.away = normals_away(blob);
    const std::uint32_t frame_count = blob.settings.frames * blob.settings.frames;
    std::vector<GridFrameBasis> grid(frame_count);
    for (std::uint32_t f = 0; f < frame_count; ++f) {
        const std::uint32_t fx = f % blob.settings.frames, fy = f / blob.settings.frames;
        grid[f].dir = impostor_frame_direction(fx, fy, blob.settings.frames, blob.settings.layout);
        impostor_frame_basis(grid[f].dir, grid[f].right, grid[f].up);
        grid[f].ox = fx * blob.frame_width;
        grid[f].oy = fy * blob.frame_height;
    }
    const std::size_t surf_texels = static_cast<std::size_t>(blob.atlas_width / 2) * (blob.atlas_height / 2);
    blob.surface.assign(surf_texels * 4, 0);
    {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "impostor-visibility";
        pf.subsystem = "assets";
        pf.count = frame_count;
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t f = begin; f < end; ++f) build_surface_frame(blob, full_surface_rgba, grid, static_cast<std::uint32_t>(f), blob.surface);
        };
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
    {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "impostor-dilate";
        pf.subsystem = "assets";
        pf.count = frame_count;
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t f = begin; f < end; ++f) dilate_frame(blob.settings, static_cast<std::uint32_t>(f), blob);
        };
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
}

std::string_view impostor_layout_name(ImpostorLayout layout) noexcept { return layout == ImpostorLayout::Sphere ? "sphere" : "hemisphere"; }
bool parse_impostor_layout(std::string_view name, ImpostorLayout& out) noexcept {
    if (name == "hemisphere") { out = ImpostorLayout::Hemisphere; return true; }
    if (name == "sphere") { out = ImpostorLayout::Sphere; return true; }
    return false;
}

Vec3 impostor_frame_direction(std::uint32_t x, std::uint32_t y, std::uint32_t frames, ImpostorLayout layout) noexcept {
    const float last = static_cast<float>(frames > 1 ? frames - 1 : 1);
    const float fx = static_cast<float>(x) / last * 2.0f - 1.0f, fy = static_cast<float>(y) / last * 2.0f - 1.0f;
    float px = 0, py = 0, pz = 0;
    if (layout == ImpostorLayout::Sphere) {
        px = fx; py = fy; pz = 1.0f - std::fabs(fx) - std::fabs(fy);
        if (pz < 0.0f) { const float ox = (1.0f - std::fabs(fy)) * (fx >= 0.0f ? 1.0f : -1.0f), oy = (1.0f - std::fabs(fx)) * (fy >= 0.0f ? 1.0f : -1.0f); px = ox; py = oy; }
    } else {
        px = (fx + fy) * 0.5f; py = (fx - fy) * 0.5f; pz = 1.0f - std::fabs(px) - std::fabs(py);
    }
    return normalized(Vec3{px, pz, py});
}

Vec2 impostor_grid_coordinate(const Vec3& to_viewer, std::uint32_t frames, ImpostorLayout layout) noexcept {
    float px = to_viewer.x, py = to_viewer.z, pz = to_viewer.y;
    if (layout == ImpostorLayout::Hemisphere) pz = std::max(pz, 0.0f);
    const float l1 = std::fabs(px) + std::fabs(py) + std::fabs(pz);
    const float last = static_cast<float>(frames > 1 ? frames - 1 : 1);
    if (!(l1 > 1e-12f)) return {last * 0.5f, last * 0.5f};
    px /= l1; py /= l1; pz /= l1;
    float u = 0.5f, v = 0.5f;
    if (layout == ImpostorLayout::Sphere) {
        float ox = px, oy = py;
        if (pz < 0.0f) { ox = (1.0f - std::fabs(py)) * (px >= 0.0f ? 1.0f : -1.0f); oy = (1.0f - std::fabs(px)) * (py >= 0.0f ? 1.0f : -1.0f); }
        u = ox * 0.5f + 0.5f; v = oy * 0.5f + 0.5f;
    } else {
        u = (px + py) * 0.5f + 0.5f; v = (px - py) * 0.5f + 0.5f;
    }
    return {std::clamp(u * last, 0.0f, last), std::clamp(v * last, 0.0f, last)};
}

void impostor_frame_basis(const Vec3& dir, Vec3& right, Vec3& up) noexcept {
    const Vec3 up_ref = std::fabs(dir.y) > 0.9999f ? Vec3{0, 0, -1} : Vec3{0, 1, 0};
    right = normalized(cross3(up_ref, dir));
    up = cross3(dir, right);
}

Vec2 impostor_material_uv(const Vec2& uv, const float st[4]) noexcept { return {uv.x * st[0] + st[2], 1.0f - ((1.0f - uv.y) * st[1] + st[3])}; }

ImpostorFrames impostor_frames(const Vec3& to_viewer, std::uint32_t frames, ImpostorLayout layout, bool blend) noexcept {
    ImpostorFrames r;
    const Vec2 g = impostor_grid_coordinate(to_viewer, frames, layout);
    const std::uint32_t last = frames - 1;
    if (!blend) {
        const std::uint32_t x = std::min(last, core::saturate_cast<std::uint32_t>(std::floor(g.x + 0.5f)));
        const std::uint32_t y = std::min(last, core::saturate_cast<std::uint32_t>(std::floor(g.y + 0.5f)));
        const std::uint32_t f = x + y * frames;
        r.frame[0] = r.frame[1] = r.frame[2] = f;
        r.weight[0] = 1.0f; r.weight[1] = r.weight[2] = 0.0f;
        return r;
    }
    const std::uint32_t cx = std::min(last - 1, core::saturate_cast<std::uint32_t>(std::floor(g.x)));
    const std::uint32_t cy = std::min(last - 1, core::saturate_cast<std::uint32_t>(std::floor(g.y)));
    const float fx = std::clamp(g.x - static_cast<float>(cx), 0.0f, 1.0f);
    const float fy = std::clamp(g.y - static_cast<float>(cy), 0.0f, 1.0f);
    if (fx + fy <= 1.0f) {
        r.frame[0] = cx + cy * frames; r.frame[1] = (cx + 1) + cy * frames; r.frame[2] = cx + (cy + 1) * frames;
        r.weight[0] = 1.0f - fx - fy; r.weight[1] = fx; r.weight[2] = fy;
    } else {
        r.frame[0] = (cx + 1) + (cy + 1) * frames; r.frame[1] = (cx + 1) + cy * frames; r.frame[2] = cx + (cy + 1) * frames;
        r.weight[0] = fx + fy - 1.0f; r.weight[1] = 1.0f - fy; r.weight[2] = 1.0f - fx;
    }
    return r;
}

bool bake_impostor(std::span<const ImpostorPart> parts, const ImpostorSettings& settings, ImpostorBlob& out, std::string& error, std::vector<std::string>* issues, const std::function<bool()>& go_on) {
    JAGE_PROFILE_ZONE("impostor-bake", "assets");
    if (!valid_impostor_settings(settings, error)) return false;
    if (parts.empty()) { error = "impostor bake: no mesh parts"; return false; }
    bool any = false;
    Vec3 lo{0, 0, 0}, hi{0, 0, 0};
    auto extend = [&](const Vec3& v) {
        if (!any) { lo = hi = v; any = true; return; }
        lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
        hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
    };
    for (const ImpostorPart& p : parts) for (std::size_t i = 0; i < p.mesh.positions.size(); ++i) extend(p.mesh.positions[i]);
    if (!any) { error = "impostor bake: no vertices"; return false; }
    const Vec3 centre{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    float radius = 0.0f;
    for (const ImpostorPart& p : parts) for (std::size_t i = 0; i < p.mesh.positions.size(); ++i) {
        const Vec3 d = sub(p.mesh.positions[i], centre);
        radius = std::max(radius, std::sqrt(dot3(d, d)));
    }
    radius = radius * 1.0001f;
    if (!(radius > 0.0f)) { error = "impostor bake: the parts have no extent"; return false; }
    bool emissive = false;
    std::vector<PreparedPart> prepared(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const ImpostorPart& p = parts[i];
        const ImpostorSurface& m = p.surface;
        PreparedPart& pp = prepared[i];
        prepare_part(p, pp);
        if ((m.emission[0] != 0.0f || m.emission[1] != 0.0f || m.emission[2] != 0.0f)) emissive = true;
        const std::size_t vn = p.mesh.positions.size();
        const std::string name = "part " + std::to_string(i) + " (" + p.mesh.name + "): ";
        if (p.mesh.normals.size() != vn && issues != nullptr) issues->push_back(name + "no vertex normals, baked with face normals");
        if (issues != nullptr) {
            if ((pp.normal.valid() || pp.parallax.valid() || pp.detail_normal.valid()) && p.mesh.tangents.size() != vn) issues->push_back(name + "normal, detail normal and parallax maps need tangents; without them they are not baked");
            if ((pp.base.valid() || pp.metallic_gloss.valid() || pp.occlusion.valid() || pp.normal.valid() || pp.emission.valid()) && p.mesh.uv0.size() != vn) issues->push_back(name + "maps without uv0 are not baked");
        }
    }
    out = ImpostorBlob{};
    out.settings = settings;
    out.center[0] = centre.x; out.center[1] = centre.y; out.center[2] = centre.z;
    out.radius = radius;
    impostor_frame_crop(parts, settings, out.center, radius, out.frame_width, out.frame_height);
    out.atlas_width = settings.frames * out.frame_width;
    out.atlas_height = settings.frames * out.frame_height;
    out.atlas_size = std::max(out.atlas_width, out.atlas_height);
    const std::size_t texels = static_cast<std::size_t>(out.atlas_width) * out.atlas_height;
    out.albedo.assign(texels * 4, 0);
    out.normal.assign(texels * 4, 0);
    out.depth.assign(texels, 0);
    std::vector<std::uint8_t> full_surface(texels * 4, 0);
    (void)srgb_tables();
    const std::uint32_t frame_count = settings.frames * settings.frames;
    std::vector<FrameResult> results(frame_count);
    std::atomic<bool> stopped{false};
    {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "impostor-bake";
        pf.subsystem = "assets";
        pf.count = frame_count;
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t f = begin; f < end; ++f) {
                if (stopped.load(std::memory_order_relaxed)) return;
                if (go_on && !go_on()) { stopped.store(true, std::memory_order_relaxed); return; }
                bake_frame(prepared, settings, centre, radius, static_cast<std::uint32_t>(f), emissive, out, full_surface, results[f]);
            }
        };
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
    if (stopped.load(std::memory_order_relaxed)) { error = "the bake was stopped"; return false; }
    for (const FrameResult& r : results) out.covered_texels += r.covered;
    bool uniform_spec_f0 = !parts.empty();
    float spec_sum[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t spec_n = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const ImpostorPart& part = parts[i];
        if (part.surface.wind[0] > out.wind[0]) {
            out.wind[0] = part.surface.wind[0];
            out.wind[1] = part.surface.wind[1];
            out.wind[2] = part.surface.wind[2];
        }
        const float rmax = std::max({part.surface.specular_color[0], part.surface.specular_color[1], part.surface.specular_color[2]});
        if (part.surface.specular_workflow && !prepared[i].metallic_gloss.valid() && rmax <= 0.25f) {
            for (int k = 0; k < 3; ++k) spec_sum[k] += std::clamp(part.surface.specular_color[k], 0.0f, 1.0f);
            ++spec_n;
        } else {
            uniform_spec_f0 = false;
        }
    }
    if (uniform_spec_f0 && spec_n > 0) {
        for (int k = 0; k < 3; ++k) out.specular_f0[k] = spec_sum[k] / static_cast<float>(spec_n);
    }
    if (out.covered_texels == 0) { error = "impostor bake: nothing covered a texel (every face culled or clipped)"; return false; }
    if (emissive) {
        float peak = 0.0f;
        for (const FrameResult& r : results) for (const float e : r.emission) peak = std::max(peak, e);
        if (peak > 0.0f) {
            out.emission_scale = peak;
            out.emission.assign(texels * 4, 0);
            for (std::uint32_t f = 0; f < frame_count; ++f) {
                const std::uint32_t fw = out.frame_width, fh = out.frame_height;
                const std::uint32_t ox = (f % settings.frames) * fw, oy = (f / settings.frames) * fh;
                for (std::uint32_t y = 0; y < fh; ++y) for (std::uint32_t x = 0; x < fw; ++x) {
                    const std::size_t o = (static_cast<std::size_t>(oy + y) * out.atlas_width + (ox + x)) * 4, e = (static_cast<std::size_t>(y) * fw + x) * 3;
                    for (std::size_t c = 0; c < 3; ++c) out.emission[o + c] = srgb8(results[f].emission[e + c] / peak);
                    out.emission[o + 3] = 255;
                }
            }
        }
    }
    impostor_finalize_atlases(out, full_surface);
    return true;
}

void sample_surface(const ImpostorPart& part, float spacing, std::vector<SurfaceSample>& out) {
    PreparedPart pp;
    prepare_part(part, pp);
    (void)srgb_tables();
    const MeshPrimitive& mesh = part.mesh;
    const ImpostorSurface& m = part.surface;
    const std::size_t vn = mesh.positions.size();
    const bool has_uv = mesh.uv0.size() == vn, has_tangent = mesh.tangents.size() == vn;
    const Texture* maps[9] = {&pp.base, &pp.metallic_gloss, &pp.occlusion, &pp.normal, &pp.parallax, &pp.emission, &pp.detail_albedo, &pp.detail_normal, &pp.detail_mask};
    const float step = spacing > 0.0f ? spacing : 1.0f;
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const std::uint32_t i0 = mesh.indices[t], i1 = mesh.indices[t + 1], i2 = mesh.indices[t + 2];
        if (i0 >= vn || i1 >= vn || i2 >= vn) continue;
        const Vec3 face = cross3(sub(mesh.positions[i1], mesh.positions[i0]), sub(mesh.positions[i2], mesh.positions[i0]));
        const float area = 0.5f * std::sqrt(dot3(face, face));
        if (!(area > 0.0f)) continue;
        // k x k pieces whose side is at most the spacing (the longest edge over k), capped at 64 a side
        const float edge = std::max({std::sqrt(dot3(sub(mesh.positions[i1], mesh.positions[i0]), sub(mesh.positions[i1], mesh.positions[i0]))), std::sqrt(dot3(sub(mesh.positions[i2], mesh.positions[i1]), sub(mesh.positions[i2], mesh.positions[i1]))), std::sqrt(dot3(sub(mesh.positions[i0], mesh.positions[i2]), sub(mesh.positions[i0], mesh.positions[i2])))});
        const std::uint32_t k = std::clamp(jage::core::saturate_cast<std::uint32_t>(std::ceil(edge / step)), 1u, 64u);
        const float pieces = static_cast<float>(k * k);
        float uv_area = 0.0f;
        if (has_uv) {
            const Vec2& a = mesh.uv0[i0]; const Vec2& b = mesh.uv0[i1]; const Vec2& c = mesh.uv0[i2];
            uv_area = std::fabs(((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)) * m.tiling_offset[0] * m.tiling_offset[1]);
        }
        SampleInputs in{};
        for (int l = 0; l < 9; ++l) in.levels[l] = texture_lod(*maps[l], uv_area * (l >= 6 && l <= 7 ? m.detail_tiling_offset[0] * m.detail_tiling_offset[1] : 1.0f), pieces);
        in.front = true;
        in.has_tangent = has_tangent;
        const Vec3 dir = normalized(face);
        const float inv = 1.0f / static_cast<float>(k);
        // the pieces of a k-subdivided triangle: (i, j) upright and (i, j) inverted, centroids in barycentric steps of 1 / k
        for (std::uint32_t i = 0; i < k; ++i) for (std::uint32_t j = 0; i + j < k; ++j) for (int flip = 0; flip < 2; ++flip) {
            if (flip == 1 && i + j + 1 >= k) continue;
            const float u = flip == 0 ? (static_cast<float>(i) + 1.0f / 3.0f) * inv : (static_cast<float>(i) + 2.0f / 3.0f) * inv;
            const float v = flip == 0 ? (static_cast<float>(j) + 1.0f / 3.0f) * inv : (static_cast<float>(j) + 2.0f / 3.0f) * inv;
            const float b1 = u, b2 = v, b0 = 1.0f - b1 - b2;
            in.uv = has_uv ? Vec2{(b0 * mesh.uv0[i0].x + b1 * mesh.uv0[i1].x) + b2 * mesh.uv0[i2].x, (b0 * mesh.uv0[i0].y + b1 * mesh.uv0[i1].y) + b2 * mesh.uv0[i2].y} : Vec2{0, 0};
            const Vec3& n0 = pp.normals[i0]; const Vec3& n1 = pp.normals[i1]; const Vec3& n2 = pp.normals[i2];
            in.n_geo = Vec3{(b0 * n0.x + b1 * n1.x) + b2 * n2.x, (b0 * n0.y + b1 * n1.y) + b2 * n2.y, (b0 * n0.z + b1 * n1.z) + b2 * n2.z};
            if (has_tangent) { const Vec4& t0 = mesh.tangents[i0]; const Vec4& t1 = mesh.tangents[i1]; const Vec4& t2 = mesh.tangents[i2]; in.tangent = Vec4{(b0 * t0.x + b1 * t1.x) + b2 * t2.x, (b0 * t0.y + b1 * t1.y) + b2 * t2.y, (b0 * t0.z + b1 * t1.z) + b2 * t2.z, t0.w}; }
            else in.tangent = Vec4{1, 0, 0, 1};
            in.local_y = (b0 * mesh.positions[i0].y + b1 * mesh.positions[i1].y) + b2 * mesh.positions[i2].y;
            SampleValue sv{};
            if (!shade_sample(pp, in, dir, sv)) continue;
            SurfaceSample s;
            s.triangle = static_cast<std::uint32_t>(t);
            s.barycentric[0] = b0; s.barycentric[1] = b1; s.barycentric[2] = b2;
            s.area = area / pieces;
            for (int c = 0; c < 3; ++c) { s.albedo[c] = sv.albedo[c]; s.emission[c] = sv.emission[c]; }
            s.normal = sv.normal;
            s.metallic = sv.metallic; s.smoothness = sv.smoothness; s.occlusion = sv.occlusion;
            out.push_back(s);
        }
    }
}

std::uint8_t linear_to_srgb8(float linear) noexcept { return srgb8(linear); }

namespace {
void put_header(std::vector<std::uint8_t>& out, const ImpostorHeader& h) {
    put_u32(out, static_cast<std::uint32_t>(h.settings.layout));
    put_u32(out, h.settings.frames);
    put_u32(out, h.settings.frame_size);
    put_u32(out, h.settings.supersample);
    put(out, h.center, 12);
    put(out, &h.radius, 4);
    put_u32(out, h.frame_width);
    put_u32(out, h.frame_height);
    put_u32(out, h.atlas_width);
    put_u32(out, h.atlas_height);
    put_u32(out, h.covered_texels);
    put(out, &h.emission_scale, 4);
    put(out, h.transmission_tint, 12);
    put(out, &h.transmission_scale, 4);
    put(out, h.translucency, 20);
    put(out, h.terrain_blend, 16);
    put(out, h.sky_share, 16);
    put(out, h.wind, 12);
    put(out, &h.away, 4);
    put(out, &h.cutoff, 4);
    put(out, h.specular_f0, 12);
    put(out, h.tree_wind, 32);
}
bool get_header(std::span<const std::uint8_t> bytes, std::size_t& pos, ImpostorHeader& h, std::string& err) {
    std::uint32_t layout = 0;
    if (!get(bytes, pos, &layout, 4) || !get(bytes, pos, &h.settings.frames, 4) || !get(bytes, pos, &h.settings.frame_size, 4) ||
        !get(bytes, pos, &h.settings.supersample, 4)) { err = "truncated settings"; return false; }
    if (layout > 1) { err = "invalid layout " + std::to_string(layout); return false; }
    h.settings.layout = static_cast<ImpostorLayout>(layout);
    if (!get(bytes, pos, h.center, 12) || !get(bytes, pos, &h.radius, 4) || !get(bytes, pos, &h.frame_width, 4) ||
        !get(bytes, pos, &h.frame_height, 4) || !get(bytes, pos, &h.atlas_width, 4) || !get(bytes, pos, &h.atlas_height, 4) ||
        !get(bytes, pos, &h.covered_texels, 4) || !get(bytes, pos, &h.emission_scale, 4) ||
        !get(bytes, pos, h.transmission_tint, 12) || !get(bytes, pos, &h.transmission_scale, 4) ||
        !get(bytes, pos, h.translucency, 20) || !get(bytes, pos, h.terrain_blend, 16) || !get(bytes, pos, h.sky_share, 16) ||
        !get(bytes, pos, h.wind, 12) || !get(bytes, pos, &h.away, 4) || !get(bytes, pos, &h.cutoff, 4) ||
        !get(bytes, pos, h.specular_f0, 12) || !get(bytes, pos, h.tree_wind, 32)) { err = "truncated header"; return false; }
    if (!valid_impostor_settings(h.settings, err)) return false;
    if (!valid_impostor_frame_dims(h.settings, h.frame_width, h.frame_height)) { err = "invalid frame dimensions"; return false; }
    if (h.atlas_width != h.settings.frames * h.frame_width || h.atlas_height != h.settings.frames * h.frame_height) { err = "atlas dimensions mismatch"; return false; }
    h.atlas_size = std::max(h.atlas_width, h.atlas_height);
    auto finite_all = [](const float* a, std::size_t n) { for (std::size_t i = 0; i < n; ++i) if (!std::isfinite(a[i])) return false; return true; };
    if (!finite_all(h.center, 3) || !std::isfinite(h.radius) || h.radius < 0.0f || !std::isfinite(h.emission_scale) || h.emission_scale < 0.0f ||
        !finite_all(h.transmission_tint, 3) || !std::isfinite(h.transmission_scale) || h.transmission_scale < 0.0f ||
        !finite_all(h.translucency, 5) || !finite_all(h.terrain_blend, 4) || !finite_all(h.sky_share, 4) || !finite_all(h.wind, 3) || !std::isfinite(h.away) || h.away < 0.0f || !(h.cutoff > 0.0f && h.cutoff < 1.0f) ||
        !finite_all(h.specular_f0, 3) || !finite_all(h.tree_wind, 8)) {
        err = "non-finite or negative header fields";
        return false;
    }
    return true;
}
}  // namespace

std::vector<std::uint8_t> serialize_impostor(const ImpostorBlob& b) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEIMP4"), reinterpret_cast<const std::uint8_t*>("JAGEIMP4") + 8);
    put_header(out, impostor_header(b));
    put_bytes(out, b.albedo);
    put_bytes(out, b.normal);
    put_bytes(out, b.depth);
    put_bytes(out, b.surface);
    put_bytes(out, b.emission);
    return out;
}

bool impostor_atlases_valid(const ImpostorBlob& b) noexcept {
    if (!valid_impostor_frame_dims(b.settings, b.frame_width, b.frame_height)) return false;
    if (b.atlas_width != b.settings.frames * b.frame_width || b.atlas_height != b.settings.frames * b.frame_height) return false;
    const std::size_t full_px = static_cast<std::size_t>(b.atlas_width) * b.atlas_height;
    const std::size_t half_px = static_cast<std::size_t>(b.atlas_width / 2) * (b.atlas_height / 2);
    return b.albedo.size() == full_px * 4 && b.normal.size() == full_px * 4 && b.depth.size() == full_px &&
           b.surface.size() == half_px * 4 && (b.emission.empty() || b.emission.size() == full_px * 4);
}

bool deserialize_impostor(std::span<const std::uint8_t> bytes, ImpostorBlob& out) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), "JAGEIMP4", 8) != 0) return false;
    std::size_t p = 8;
    ImpostorHeader h;
    std::string err;
    if (!get_header(bytes, p, h, err)) return false;
    ImpostorBlob b = impostor_blob_from_header(h);
    if (!get_bytes(bytes, p, b.albedo) || !get_bytes(bytes, p, b.normal) || !get_bytes(bytes, p, b.depth) ||
        !get_bytes(bytes, p, b.surface) || !get_bytes(bytes, p, b.emission)) return false;
    if (p != bytes.size() || !impostor_atlases_valid(b)) return false;
    out = std::move(b);
    return true;
}

void impostor_images(const ImpostorBlob& blob, Image& albedo, Image& normal, Image& depth, Image& surface, Image& emission) {
    for (Image* img : {&albedo, &normal, &depth, &emission}) { img->width = blob.atlas_width; img->height = blob.atlas_height; img->format = PixelFormat::RGBA8; }
    surface.width = blob.atlas_width / 2; surface.height = blob.atlas_height / 2; surface.format = PixelFormat::RGBA8;
    albedo.srgb = true; normal.srgb = false; depth.srgb = false; surface.srgb = false; emission.srgb = true;
    albedo.pixels = blob.albedo; normal.pixels = blob.normal; surface.pixels = blob.surface; emission.pixels = blob.emission;
    depth.pixels.resize(blob.depth.size() * 4);
    for (std::size_t i = 0; i < blob.depth.size(); ++i) {
        const std::uint8_t d = blob.depth[i];
        depth.pixels[i * 4] = d; depth.pixels[i * 4 + 1] = d; depth.pixels[i * 4 + 2] = d; depth.pixels[i * 4 + 3] = 255;
    }
    if (blob.emission.empty()) emission.width = emission.height = 0;
}

core::Sha256 impostor_derivation_key(const core::Sha256& sources_hash, const ImpostorSettings& s) {
    DerivationKey k;
    k.input("sources", sources_hash);
    k.input("encoder", "jage-impostor");
    k.input("version", static_cast<std::uint64_t>(kImpostorEncoderVersion));
    k.input("layout", static_cast<std::uint64_t>(s.layout));
    k.input("frames", static_cast<std::uint64_t>(s.frames));
    k.input("frame_size", static_cast<std::uint64_t>(s.frame_size));
    k.input("supersample", static_cast<std::uint64_t>(s.supersample));
    return k.finish();
}

bool derive_impostor(DerivationCache& cache, std::span<const ImpostorPart> parts, const core::Sha256& sources_hash, const ImpostorSettings& settings, ImpostorBlob& out, std::string& error, bool* produced, std::vector<std::string>* issues) {
    return derive_impostor(cache, parts, sources_hash, settings, {}, out, error, produced, issues);
}

bool derive_impostor(DerivationCache& cache, std::span<const ImpostorPart> parts, const core::Sha256& sources_hash, const ImpostorSettings& settings, const std::function<bool(std::string&)>& prepare, ImpostorBlob& out, std::string& error, bool* produced, std::vector<std::string>* issues) {
    std::vector<std::uint8_t> bytes;
    bool baked = false;
    const core::Sha256 key = impostor_derivation_key(sources_hash, settings);
    const auto produce = [&](std::vector<std::uint8_t>& result) {
        if (prepare && !prepare(error)) return false;
        ImpostorBlob blob;
        if (!bake_impostor(parts, settings, blob, error, issues)) return false;
        result = serialize_impostor(blob);
        baked = true;
        return true;
    };
    bool ok = cache.derive(key, produce, bytes);
    if (ok && !baked && !deserialize_impostor(bytes, out)) {
        bytes.clear();
        ok = produce(bytes);
        if (ok) (void)cache.write(key, bytes);
    }
    if (produced != nullptr) *produced = baked;
    if (!ok) { if (error.empty()) error = "impostor derivation failed"; return false; }
    if (!deserialize_impostor(bytes, out)) { error = "impostor derivation: corrupt cache entry"; return false; }
    return true;
}

// ---- the GPU encoding ----------------------------------------------------------------

namespace {
// Frame-local box mips; cropped atlases stop while quarter >= 4 texels (whole 4x4 blocks a frame), square atlases stop at 4x4.
std::vector<Image> atlas_mips(const Image& base, std::uint32_t crop_quarter) {
    std::vector<Image> mips{base};
    const SrgbTables& tables = srgb_tables();
    std::uint32_t q = crop_quarter;
    while (mips.back().width / 2 >= 4 && mips.back().height / 2 >= 4 && (mips.back().width / 2) % 4 == 0 && (mips.back().height / 2) % 4 == 0) {
        if (crop_quarter > 0 && q / 2 < 4) break;
        if (crop_quarter > 0) q /= 2;
        const Image& src = mips.back();
        Image dst;
        dst.width = src.width / 2; dst.height = src.height / 2; dst.format = PixelFormat::RGBA8; dst.srgb = src.srgb;
        dst.pixels.resize(static_cast<std::size_t>(dst.width) * dst.height * 4);
        for (std::uint32_t y = 0; y < dst.height; ++y) for (std::uint32_t x = 0; x < dst.width; ++x) for (std::size_t c = 0; c < 4; ++c) {
            const std::size_t a = (static_cast<std::size_t>(2 * y) * src.width + 2 * x) * 4 + c, b = a + 4, d = a + static_cast<std::size_t>(src.width) * 4, e = d + 4;
            std::uint8_t v;
            if (src.srgb && c < 3) v = srgb8(((tables.to_linear[src.pixels[a]] + tables.to_linear[src.pixels[b]]) + (tables.to_linear[src.pixels[d]] + tables.to_linear[src.pixels[e]])) * 0.25f);
            else v = static_cast<std::uint8_t>((static_cast<std::uint32_t>(src.pixels[a]) + src.pixels[b] + src.pixels[d] + src.pixels[e] + 2u) / 4u);
            dst.pixels[(static_cast<std::size_t>(y) * dst.width + x) * 4 + c] = v;
        }
        mips.push_back(std::move(dst));
    }
    return mips;
}

// Sentinel depth mips: 0 only where every source texel under it is 0, else the mean of the covered ones.
std::vector<Image> depth_mips(const Image& base, std::uint32_t crop_quarter) {
    std::vector<Image> mips{base};
    std::uint32_t q = crop_quarter;
    while (mips.back().width / 2 >= 4 && mips.back().height / 2 >= 4 && (mips.back().width / 2) % 4 == 0 && (mips.back().height / 2) % 4 == 0) {
        if (crop_quarter > 0 && q / 2 < 4) break;
        if (crop_quarter > 0) q /= 2;
        const Image& src = mips.back();
        Image dst;
        dst.width = src.width / 2; dst.height = src.height / 2; dst.format = PixelFormat::RGBA8; dst.srgb = false;
        dst.pixels.resize(static_cast<std::size_t>(dst.width) * dst.height * 4);
        for (std::uint32_t y = 0; y < dst.height; ++y) for (std::uint32_t x = 0; x < dst.width; ++x) {
            const std::size_t a = (static_cast<std::size_t>(2 * y) * src.width + 2 * x) * 4;
            const std::size_t b = a + 4, d = a + static_cast<std::size_t>(src.width) * 4, e = d + 4;
            std::uint32_t sum = 0, nz = 0;
            for (const std::size_t p : {a, b, d, e}) {
                const std::uint8_t v = src.pixels[p];
                if (v != 0) { sum += v; ++nz; }
            }
            const std::uint8_t out_v = nz == 0 ? 0u : static_cast<std::uint8_t>((sum + nz / 2u) / nz);
            const std::size_t dst_o = (static_cast<std::size_t>(y) * dst.width + x) * 4;
            dst.pixels[dst_o] = out_v; dst.pixels[dst_o + 1] = out_v; dst.pixels[dst_o + 2] = out_v; dst.pixels[dst_o + 3] = 255;
        }
        mips.push_back(std::move(dst));
    }
    return mips;
}
}  // namespace

bool encode_impostor_textures(const ImpostorBlob& blob, std::string_view profile, ImpostorTextures& out, std::string& error) {
    JAGE_PROFILE_ZONE("impostor-encode", "assets");
    // albedo Color, normal Mask, depth Height (BC4 sentinel / ASTC 5x5 / EAC R11), surface Mask (half-size), emission Color (albedo layer 1)
    const TextureRole roles[5] = {TextureRole::Color, TextureRole::Mask, TextureRole::Height, TextureRole::Mask, TextureRole::Color};
    TextureTarget targets[5];
    const std::uint32_t max_dim = std::max({blob.atlas_size, blob.atlas_width, blob.atlas_height});
    for (int i = 0; i < 5; ++i) {
        targets[i] = default_target(roles[i], PixelFormat::RGBA8, profile);
        if (targets[i].max_size != 0 && max_dim > targets[i].max_size) { error = "the impostor atlas (" + std::to_string(max_dim) + " texels) exceeds the profile's texture size " + std::to_string(targets[i].max_size); return false; }
    }
    if (!impostor_atlases_valid(blob)) { error = "impostor encoding: invalid atlas buffers"; return false; }
    Image images[5];
    impostor_images(blob, images[0], images[1], images[2], images[3], images[4]);
    TextureBlob* blobs[5] = {&out.albedo, &out.normal, &out.depth, &out.surface, &out.emission};
    const bool cropped = blob.frame_width != blob.settings.frame_size || blob.frame_height != blob.settings.frame_size;
    const std::uint32_t full_q = cropped ? blob.settings.frame_size / 4 : 0;
    const std::uint32_t half_q = cropped ? blob.settings.frame_size / 8 : 0;
    std::vector<Image> chains[5];
    for (int i = 0; i < 5; ++i) {
        *blobs[i] = TextureBlob{};
        if (images[i].width == 0) continue;
        if (i == 2) chains[i] = depth_mips(images[i], full_q);
        else if (i == 3) chains[i] = atlas_mips(images[i], half_q);
        else chains[i] = atlas_mips(images[i], full_q);
        blobs[i]->format = targets[i].format;
        blobs[i]->width = images[i].width; blobs[i]->height = images[i].height;
        blobs[i]->srgb = images[i].srgb;
        blobs[i]->mips.resize(chains[i].size());
    }
    struct Job { int atlas; std::size_t mip; };
    std::vector<Job> jobs_list;
    for (int i = 0; i < 5; ++i) for (std::size_t m = 0; m < chains[i].size(); ++m) jobs_list.push_back(Job{i, m});
    std::vector<std::string> errors(jobs_list.size());
    jobs::Counter done;
    jobs::ParallelForDesc pf;
    pf.name = "impostor-encode";
    pf.subsystem = "assets";
    pf.count = jobs_list.size();
    pf.batch = 1;
    pf.signal = &done;
    pf.fn = [&](std::size_t begin, std::size_t end) {
        for (std::size_t j = begin; j < end; ++j) {
            const Job& job = jobs_list[j];
            const Image& img = chains[job.atlas][job.mip];
            TextureMip& mip = blobs[job.atlas]->mips[job.mip];
            mip.width = img.width; mip.height = img.height;
            if (job.atlas == 2 && targets[2].format == rhi::Format::BC4Unorm) {
                (void)encode_bc4_sentinel(img, mip.bytes, errors[j]);
            } else {
                (void)encode_texture(img, roles[job.atlas], targets[job.atlas].format, targets[job.atlas].quality, mip.bytes, errors[j]);
            }
        }
    };
    jobs::parallel_for(std::move(pf));
    jobs::wait(done);
    for (const std::string& e : errors) if (!e.empty()) { error = "impostor encoding: " + e; return false; }
    return true;
}

std::vector<std::uint8_t> serialize_impostor_textures(const ImpostorTextures& t) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEIMT1"), reinterpret_cast<const std::uint8_t*>("JAGEIMT1") + 8);
    for (const TextureBlob* b : {&t.albedo, &t.normal, &t.depth, &t.surface, &t.emission}) put_bytes(out, b->mips.empty() ? std::vector<std::uint8_t>{} : serialize_texture(*b));
    return out;
}

bool impostor_textures_complete(const ImpostorTextures& t) noexcept { return !t.albedo.mips.empty() && !t.normal.mips.empty() && !t.depth.mips.empty() && !t.surface.mips.empty(); }

bool deserialize_impostor_textures(std::span<const std::uint8_t> bytes, ImpostorTextures& out) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), "JAGEIMT1", 8) != 0) return false;
    std::size_t p = 8;
    ImpostorTextures t;
    for (TextureBlob* b : {&t.albedo, &t.normal, &t.depth, &t.surface, &t.emission}) {
        std::vector<std::uint8_t> one;
        if (!get_bytes(bytes, p, one)) return false;
        if (!one.empty() && !deserialize_texture(one, *b)) return false;
    }
    if (p != bytes.size() || !impostor_textures_complete(t)) return false;
    out = std::move(t);
    return true;
}

std::uint64_t impostor_texture_bytes(const ImpostorTextures& t) noexcept {
    std::uint64_t n = 0;
    for (const TextureBlob* b : {&t.albedo, &t.normal, &t.depth, &t.surface, &t.emission}) for (const TextureMip& m : b->mips) n += m.bytes.size();
    return n;
}

core::Sha256 impostor_texture_key(const core::Sha256& bake_key, std::string_view profile) {
    DerivationKey k;
    k.input("bake_key", bake_key);
    k.input("encoder", "jage-impostor-textures");
    k.input("version", static_cast<std::uint64_t>(kImpostorTextureVersion));
    for (const TextureRole r : {TextureRole::Color, TextureRole::Mask, TextureRole::Height, TextureRole::Emissive}) {
        const TextureTarget t = default_target(r, PixelFormat::RGBA8, profile);
        k.input("format", static_cast<std::uint64_t>(t.format));
        k.input("max_size", static_cast<std::uint64_t>(t.max_size));
        k.input("quality", static_cast<std::uint64_t>(t.quality));
        if (rhi::format_is_astc(t.format)) {
            k.input("astc_encoder", "astcenc " + std::string(kAstcEncoderRelease) + " invariant");
            k.input("astc_version", static_cast<std::uint64_t>(kAstcEncoderVersion));
        }
    }
    return k.finish();
}

ImpostorHeader impostor_header(const ImpostorBlob& b) noexcept {
    ImpostorHeader h;
    h.settings = b.settings;
    for (int i = 0; i < 3; ++i) h.center[i] = b.center[i];
    h.radius = b.radius;
    h.frame_width = b.frame_width; h.frame_height = b.frame_height;
    h.atlas_width = b.atlas_width; h.atlas_height = b.atlas_height;
    h.atlas_size = b.atlas_size;
    h.covered_texels = b.covered_texels;
    h.emission_scale = b.emission_scale;
    for (int i = 0; i < 3; ++i) h.transmission_tint[i] = b.transmission_tint[i];
    h.transmission_scale = b.transmission_scale;
    for (int i = 0; i < 5; ++i) h.translucency[i] = b.translucency[i];
    for (int i = 0; i < 4; ++i) { h.terrain_blend[i] = b.terrain_blend[i]; h.sky_share[i] = b.sky_share[i]; }
    for (int i = 0; i < 3; ++i) h.wind[i] = b.wind[i];
    h.away = b.away; h.cutoff = b.cutoff;
    for (int i = 0; i < 3; ++i) h.specular_f0[i] = b.specular_f0[i];
    for (int i = 0; i < 8; ++i) h.tree_wind[i] = b.tree_wind[i];
    return h;
}

ImpostorBlob impostor_blob_from_header(const ImpostorHeader& h) noexcept {
    ImpostorBlob b;
    b.settings = h.settings;
    for (int i = 0; i < 3; ++i) b.center[i] = h.center[i];
    b.radius = h.radius;
    b.frame_width = h.frame_width; b.frame_height = h.frame_height;
    b.atlas_width = h.atlas_width; b.atlas_height = h.atlas_height;
    b.atlas_size = h.atlas_size;
    b.covered_texels = h.covered_texels;
    b.emission_scale = h.emission_scale;
    for (int i = 0; i < 3; ++i) b.transmission_tint[i] = h.transmission_tint[i];
    b.transmission_scale = h.transmission_scale;
    for (int i = 0; i < 5; ++i) b.translucency[i] = h.translucency[i];
    for (int i = 0; i < 4; ++i) { b.terrain_blend[i] = h.terrain_blend[i]; b.sky_share[i] = h.sky_share[i]; }
    for (int i = 0; i < 3; ++i) b.wind[i] = h.wind[i];
    b.away = h.away; b.cutoff = h.cutoff;
    for (int i = 0; i < 3; ++i) b.specular_f0[i] = h.specular_f0[i];
    for (int i = 0; i < 8; ++i) b.tree_wind[i] = h.tree_wind[i];
    return b;
}

std::vector<std::uint8_t> serialize_packed_impostor(const PackedImpostor& p) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEIMT4"), reinterpret_cast<const std::uint8_t*>("JAGEIMT4") + 8);
    put_header(out, p.header);
    for (const TextureBlob* b : {&p.textures.albedo, &p.textures.normal, &p.textures.depth, &p.textures.surface, &p.textures.emission})
        put_bytes(out, b->mips.empty() ? std::vector<std::uint8_t>{} : serialize_texture(*b));
    return out;
}

bool deserialize_packed_impostor(std::span<const std::uint8_t> bytes, PackedImpostor& out, std::string* error) {
    auto fail = [&](std::string msg) {
        if (error != nullptr) *error = std::move(msg);
        return false;
    };
    if (bytes.size() < 8) return fail("packed impostor: truncated header (" + std::to_string(bytes.size()) + " bytes, expected \"JAGEIMT4\")");
    if (std::memcmp(bytes.data(), "JAGEIMT4", 8) != 0) {
        std::string found;
        found.reserve(8);
        bool printable = true;
        for (std::size_t i = 0; i < 8; ++i) {
            const unsigned char ch = bytes[i];
            if (ch < 0x20 || ch > 0x7e) { printable = false; break; }
            found.push_back(static_cast<char>(ch));
        }
        if (printable) return fail("packed impostor: unsupported format \"" + found + "\", expected \"JAGEIMT4\"");
        return fail("packed impostor: unknown magic, expected \"JAGEIMT4\"");
    }
    std::size_t pos = 8;
    PackedImpostor res;
    std::string err;
    if (!get_header(bytes, pos, res.header, err)) return fail("packed impostor: JAGEIMT4 " + err);
    TextureBlob* targets[5] = {&res.textures.albedo, &res.textures.normal, &res.textures.depth, &res.textures.surface, &res.textures.emission};
    for (int i = 0; i < 5; ++i) {
        std::vector<std::uint8_t> one;
        if (!get_bytes(bytes, pos, one)) return fail("packed impostor: truncated JAGEIMT4 texture payload");
        if (!one.empty()) {
            if (!deserialize_texture(one, *targets[i])) return fail("packed impostor: corrupt JAGEIMT4 texture blob");
            const std::uint32_t ew = i == 3 ? res.header.atlas_width / 2 : res.header.atlas_width;
            const std::uint32_t eh = i == 3 ? res.header.atlas_height / 2 : res.header.atlas_height;
            if (targets[i]->width != ew || targets[i]->height != eh) return fail("packed impostor: JAGEIMT4 texture dimensions mismatch");
        }
    }
    if (pos != bytes.size()) return fail("packed impostor: trailing bytes after JAGEIMT4 payload");
    if (!impostor_textures_complete(res.textures)) return fail("packed impostor: incomplete JAGEIMT4 atlas set");
    if (!res.textures.emission.mips.empty() && (res.textures.emission.format != res.textures.albedo.format || res.textures.emission.mips.size() != res.textures.albedo.mips.size()))
        return fail("packed impostor: JAGEIMT4 emission layer mismatch");
    out = std::move(res);
    return true;
}

core::Sha256 impostor_packed_key(const core::Sha256& bake_key, std::string_view profile, std::uint32_t encoder_version, std::uint32_t texture_version) {
    DerivationKey k;
    k.input("bake_key", bake_key);
    k.input("encoder", "jage-impostor-packed");
    k.input("bake_version", static_cast<std::uint64_t>(encoder_version));
    k.input("texture_version", static_cast<std::uint64_t>(texture_version));
    for (const TextureRole r : {TextureRole::Color, TextureRole::Mask, TextureRole::Height, TextureRole::Emissive}) {
        const TextureTarget t = default_target(r, PixelFormat::RGBA8, profile);
        k.input("format", static_cast<std::uint64_t>(t.format));
        k.input("max_size", static_cast<std::uint64_t>(t.max_size));
        k.input("quality", static_cast<std::uint64_t>(t.quality));
        if (rhi::format_is_astc(t.format)) {
            k.input("astc_encoder", "astcenc " + std::string(kAstcEncoderRelease) + " invariant");
            k.input("astc_version", static_cast<std::uint64_t>(kAstcEncoderVersion));
        }
    }
    return k.finish();
}

bool derive_packed_impostor(DerivationCache& cache, const core::Sha256& packed_key, const std::function<bool(PackedImpostor&, std::string&)>& produce, PackedImpostor& out, std::string& error, bool* produced) {
    std::vector<std::uint8_t> bytes;
    bool made = false;
    const auto make_bytes = [&](std::vector<std::uint8_t>& result) {
        PackedImpostor p;
        if (!produce(p, error)) return false;
        result = serialize_packed_impostor(p);
        made = true;
        return true;
    };
    bool ok = cache.derive(packed_key, make_bytes, bytes);
    std::string read_error;
    if (ok && !made && !deserialize_packed_impostor(bytes, out, &read_error)) {
        if (cache.read_only()) {
            if (produced != nullptr) *produced = false;
            error = read_error.empty() ? "packed impostor derivation: corrupt cache entry" : read_error;
            return false;
        }
        core::emit(core::Severity::Warning, "assets", read_error + "; re-deriving packed impostor");
        bytes.clear();
        ok = make_bytes(bytes);
        if (ok) (void)cache.write(packed_key, bytes);
    }
    if (produced != nullptr) *produced = made;
    if (!ok) { if (error.empty()) error = "packed impostor derivation failed"; return false; }
    if (!made) return true;
    if (!deserialize_packed_impostor(bytes, out, &read_error)) { error = read_error.empty() ? "packed impostor derivation: corrupt cache entry" : read_error; return false; }
    return true;
}

bool derive_impostor_textures(DerivationCache& cache, const ImpostorBlob& blob, const core::Sha256& bake_key, std::string_view profile, ImpostorTextures& out, std::string& error, bool* produced) {
    std::vector<std::uint8_t> bytes;
    bool encoded = false;
    const bool ok = cache.derive(impostor_texture_key(bake_key, profile), [&](std::vector<std::uint8_t>& result) {
        ImpostorTextures t;
        if (!encode_impostor_textures(blob, profile, t, error)) return false;
        result = serialize_impostor_textures(t);
        encoded = true;
        return true;
    }, bytes);
    if (produced != nullptr) *produced = encoded;
    if (!ok) { if (error.empty()) error = "impostor texture derivation failed"; return false; }
    if (!deserialize_impostor_textures(bytes, out)) { error = "impostor texture derivation: corrupt cache entry"; return false; }
    return true;
}


core::Sha256 impostor_capture_key(const core::Sha256& raw_sources_hash, const ImpostorSettings& s) {
    return impostor_derivation_key(raw_sources_hash, s);
}

std::string impostor_capture_relative_path(const core::Sha256& capture_key) {
    return "impostors/" + capture_key.hex() + ".impcap";
}

std::vector<std::uint8_t> serialize_impostor_capture(const ImpostorCapture& capture) {
    const std::vector<std::uint8_t> raw = serialize_impostor(capture.blob);
    const std::vector<std::uint8_t> zipped = zlib_deflate(raw);
    std::vector<std::uint8_t> out;
    out.reserve(8 + 32 + 4 + zipped.size());
    put(out, "JAGEIMC1", 8);
    put(out, capture.sources_hash.bytes.data(), 32);
    put_u32(out, static_cast<std::uint32_t>(raw.size()));
    out.insert(out.end(), zipped.begin(), zipped.end());
    return out;
}

bool deserialize_impostor_capture(std::span<const std::uint8_t> bytes, ImpostorCapture& out, std::string* error) {
    auto fail = [&](std::string msg) {
        if (error != nullptr) *error = std::move(msg);
        return false;
    };
    if (bytes.size() < 44) return fail("impostor capture: truncated header (" + std::to_string(bytes.size()) + " bytes, expected \"JAGEIMC1\")");
    if (std::memcmp(bytes.data(), "JAGEIMC1", 8) != 0) {
        std::string found;
        found.reserve(8);
        bool printable = true;
        for (std::size_t i = 0; i < 8; ++i) {
            const unsigned char ch = bytes[i];
            if (ch < 0x20 || ch > 0x7e) { printable = false; break; }
            found.push_back(static_cast<char>(ch));
        }
        if (printable) return fail("impostor capture: unsupported format \"" + found + "\", expected \"JAGEIMC1\"");
        return fail("impostor capture: unknown magic, expected \"JAGEIMC1\"");
    }
    ImpostorCapture res;
    std::size_t pos = 8;
    if (!get(bytes, pos, res.sources_hash.bytes.data(), 32)) return fail("impostor capture: truncated sources hash");
    std::uint32_t raw_size = 0;
    if (!get(bytes, pos, &raw_size, 4)) return fail("impostor capture: truncated size");
    constexpr std::uint32_t kMaxRawBytes = 512u * 1024u * 1024u;
    if (raw_size == 0 || raw_size > kMaxRawBytes) return fail("impostor capture: invalid payload size");
    std::vector<std::uint8_t> raw;
    std::string zerr;
    if (!zlib_decompress(bytes.subspan(pos), raw, zerr, raw_size)) return fail("impostor capture: inflate failed: " + zerr);
    if (raw.size() != raw_size) return fail("impostor capture: inflated size mismatch");
    if (!deserialize_impostor(raw, res.blob)) return fail("impostor capture: corrupt JAGEIMP4 payload");
    out = std::move(res);
    return true;
}

bool impostor_bounding_sphere(std::span<const ImpostorPart> parts, float center[3], float& radius) noexcept {
    Vec3 lo{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    Vec3 hi{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    std::size_t vertices = 0;
    for (const ImpostorPart& p : parts) for (std::size_t i = 0; i < p.mesh.positions.size(); ++i) {
        const Vec3 v = p.mesh.positions[i];
        lo.x = std::min(lo.x, v.x); lo.y = std::min(lo.y, v.y); lo.z = std::min(lo.z, v.z);
        hi.x = std::max(hi.x, v.x); hi.y = std::max(hi.y, v.y); hi.z = std::max(hi.z, v.z);
        ++vertices;
    }
    if (vertices == 0) return false;
    const Vec3 c{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    float r = 0.0f;
    for (const ImpostorPart& p : parts) for (std::size_t i = 0; i < p.mesh.positions.size(); ++i) {
        const Vec3 d = sub(p.mesh.positions[i], c);
        r = std::max(r, std::sqrt(dot3(d, d)));
    }
    if (!(r > 0.0f)) return false;
    center[0] = c.x; center[1] = c.y; center[2] = c.z;
    radius = r;
    return true;
}

}  // namespace jage::assets
