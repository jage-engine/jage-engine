// The terrain material's CPU side (manual 42, "Material"): the layer arrays encoded per tier, the layers' mean colours, the colour map.
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>
#include <string>

#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/terrain/render.hpp"
#include "jage/core/detmath.hpp"
#include "detail.hpp"
#include "render_internal.hpp"

static_assert(jage::core::format_version("jage-terrain-layers") == jage::terrain::kTerrainLayersFormat, "core/file_format.hpp names the version this file reads and writes");

namespace jage::terrain {

namespace {

float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : core::detmath::powf((c + 0.055f) / 1.055f, 2.4f); }
float linear_to_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * core::detmath::powf(c, 1.0f / 2.4f) - 0.055f; }

assets::Image resample(const assets::Image& img, std::uint32_t w, std::uint32_t h) {
    assets::Image out;
    out.width = w; out.height = h; out.srgb = img.srgb; out.format = assets::PixelFormat::RGBA8;
    out.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(img.width) / static_cast<float>(w) - 0.5f;
            const float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(img.height) / static_cast<float>(h) - 0.5f;
            const auto wrap = [](int v, std::uint32_t n) { const int m = static_cast<int>(n); return ((v % m) + m) % m; };
            const int x0 = jage::core::saturate_cast<int>(std::floor(fx)), y0 = jage::core::saturate_cast<int>(std::floor(fy));
            const float tx = fx - std::floor(fx), ty = fy - std::floor(fy);
            for (std::size_t c = 0; c < 4; ++c) {
                const auto px = [&](int xx, int yy) { return static_cast<float>(img.pixels[(static_cast<std::size_t>(wrap(yy, img.height)) * img.width + static_cast<std::size_t>(wrap(xx, img.width))) * 4 + c]); };
                const float v = (px(x0, y0) * (1 - tx) + px(x0 + 1, y0) * tx) * (1 - ty) + (px(x0, y0 + 1) * (1 - tx) + px(x0 + 1, y0 + 1) * tx) * ty;
                out.pixels[(static_cast<std::size_t>(y) * w + x) * 4 + c] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
            }
        }
    return out;
}

bool rgba8(const assets::Image& img) { return img.width != 0 && img.height != 0 && img.format == assets::PixelFormat::RGBA8 && img.pixels.size() == static_cast<std::size_t>(img.width) * img.height * 4; }
bool present(const TerrainLayer& l) { return rgba8(l.albedo) || (!l.albedo_file.empty() && l.albedo_size != 0); }
bool has_mask(const TerrainLayer& l) { return rgba8(l.mask) || !l.mask_file.empty(); }
// a layer image in memory, or decoded from its file into `scratch`
const assets::Image* layer_image(const assets::Image& image, const std::string& file, assets::Image& scratch, std::string& error) {
    if (rgba8(image)) return &image;
    if (file.empty()) return nullptr;
    std::vector<std::uint8_t> data;
    if (!platform::read_file(file, data) || !assets::decode_image(data, scratch, error) || scratch.format != assets::PixelFormat::RGBA8) { if (error.empty()) error = file + " is not an 8-bit image"; return nullptr; }
    return &scratch;
}

// The image at the array's size: resampled with wrap-around (a layer repeats), then the chain's levels from `top_mip` on, encoded
bool encode_layer(const assets::Image& src, assets::TextureRole role, rhi::Format format, std::uint32_t size, std::uint32_t top_mip, assets::TextureBlob& out, std::string& error) {
    assets::Image top = src.width == size << top_mip && src.height == size << top_mip ? src : resample(src, size << top_mip, size << top_mip);
    top.srgb = role == assets::TextureRole::Color;
    assets::MipSettings ms;
    const std::vector<assets::Image> chain = [&] { const assets::MipBuildScope scope(assets::MipBuildCause::Terrain); return assets::build_mips(top, role, 0, ms); }();
    out = assets::TextureBlob{};
    out.format = format; out.width = size; out.height = size; out.srgb = top.srgb;
    const bool blocks = rhi::format_is_compressed(format);
    for (std::size_t m = top_mip; m < chain.size(); ++m) {
        if (blocks && (chain[m].width % 4 != 0 || chain[m].height % 4 != 0)) break;  // the levels with whole blocks the upload keeps
        assets::TextureMip tm;
        tm.width = chain[m].width; tm.height = chain[m].height;
        if (!assets::encode_texture(chain[m], role, format, 1, tm.bytes, error)) return false;
        out.mips.push_back(std::move(tm));
    }
    return true;
}

// The layer's stochastic word: the lean is the direction its normal map's last level holds
float layer_cells_word(const assets::TextureBlob* normal, float normal_scale) {
    float mean[4] = {renderer::kStochasticFlatNormal[0], renderer::kStochasticFlatNormal[1], renderer::kStochasticFlatNormal[2], 1};
    if (normal != nullptr && !normal->mips.empty()) {
        const assets::TextureMip& last = normal->mips.back();
        assets::Image level;
        std::string error;
        if (assets::decode_texture(normal->format, last.width, last.height, last.bytes, level, error) && rgba8(level)) assets::texture_mean_rgba8(level.pixels, false, mean);
    }
    return renderer::stochastic_layer_word(mean, normal_scale);
}

std::string_view compression_name(LayerCompression c) noexcept {
    switch (c) {
        case LayerCompression::BC7: return "bc7";
        case LayerCompression::BC1: return "bc1";
        case LayerCompression::None: return "none";
    }
    return "bc7";
}

bool parse_compression_name(std::string_view s, LayerCompression& out) noexcept {
    if (s == "bc7") { out = LayerCompression::BC7; return true; }
    if (s == "bc1") { out = LayerCompression::BC1; return true; }
    if (s == "none") { out = LayerCompression::None; return true; }
    return false;
}

bool resolve_albedo_format(LayerCompression compression, bool albedo_srgb, rhi::Format& out, std::string& error) {
    if (albedo_srgb) {
        out = compression == LayerCompression::BC1 ? rhi::Format::BC1Srgb : compression == LayerCompression::BC7 ? rhi::Format::BC7Srgb : rhi::Format::RGBA8Srgb;
        return true;
    }
    if (compression == LayerCompression::BC1) {
        error = "BC1 compression does not support non-sRGB (srgb: false) terrain layers; use compression \"none\" or \"bc7\"";
        return false;
    }
    out = compression == LayerCompression::BC7 ? rhi::Format::BC7Unorm : rhi::Format::RGBA8Unorm;
    return true;
}
}  // namespace

std::vector<TerrainLayer> synthetic_layers(std::uint32_t count, std::uint32_t size) {
    std::vector<TerrainLayer> out(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        TerrainLayer& l = out[i];
        // a hue per layer around the circle, two tones in a checker of 8 cells, bumps in the normal map
        const float hue = std::fmod(static_cast<float>(i) * 0.618034f, 1.0f) * 6.0f, sat = 0.55f + 0.35f * static_cast<float>(i % 3) / 2.0f, val = 0.35f + 0.5f * static_cast<float>((i / 3) % 4) / 3.0f;
        const auto chan = [&](float k) { const float x = std::fmod(k + hue, 6.0f); return val * (1.0f - sat * std::clamp(std::min(x, 4.0f - x), 0.0f, 1.0f)); };
        const float rgb[3] = {chan(5.0f), chan(3.0f), chan(1.0f)};
        l.albedo.width = l.albedo.height = size; l.albedo.srgb = true;
        l.normal.width = l.normal.height = size; l.normal.srgb = false;
        l.albedo.pixels.resize(static_cast<std::size_t>(size) * size * 4);
        l.normal.pixels.resize(l.albedo.pixels.size());
        const float two_pi = 6.2831853f;
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x) {
                const std::size_t p = (static_cast<std::size_t>(y) * size + x) * 4;
                const float tone = ((x * 8 / size) + (y * 8 / size)) % 2 == 0 ? 1.0f : 0.8f;
                for (std::size_t c = 0; c < 3; ++c) l.albedo.pixels[p + c] = static_cast<std::uint8_t>(std::clamp(rgb[c] * tone * 255.0f + 0.5f, 0.0f, 255.0f));
                l.albedo.pixels[p + 3] = 255;
                const float u = static_cast<float>(x) / static_cast<float>(size), v = static_cast<float>(y) / static_cast<float>(size);
                const float nx = 0.35f * core::detmath::cosf(u * two_pi * 4.0f) * core::detmath::sinf(v * two_pi * 4.0f), ny = 0.35f * core::detmath::sinf(u * two_pi * 4.0f) * core::detmath::cosf(v * two_pi * 4.0f);
                const float nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
                l.normal.pixels[p] = static_cast<std::uint8_t>((nx * 0.5f + 0.5f) * 255.0f + 0.5f);
                l.normal.pixels[p + 1] = static_cast<std::uint8_t>((ny * 0.5f + 0.5f) * 255.0f + 0.5f);
                l.normal.pixels[p + 2] = static_cast<std::uint8_t>((nz * 0.5f + 0.5f) * 255.0f + 0.5f);
                l.normal.pixels[p + 3] = 255;
            }
        l.smoothness = 0.05f + 0.3f * static_cast<float>(i % 5) / 4.0f;
    }
    return out;
}

std::vector<TerrainLayer> starting_layers(std::uint32_t count) {
    auto layers = synthetic_layers(count, 64);
    constexpr int colours[2][3] = {{141, 171, 83}, {175, 169, 157}};
    for (std::uint32_t i = 0; i < std::min(count, 2u); ++i) {
        auto& layer = layers[i];
        auto& pixels = layer.albedo.pixels;
        layer.normal_scale = i == 0 ? 0.12f : 0.35f;
        layer.tile_x = layer.tile_z = i == 0 ? 3.0f : 5.0f;
        std::uint32_t seed = i + 1;
        for (std::size_t p = 0; p < pixels.size(); p += 4) {
            seed = 1664525u * seed + 1013904223u;
            const int grain = static_cast<int>(seed >> 27) - 16;
            for (std::size_t c = 0; c < 3; ++c) pixels[p + c] = static_cast<std::uint8_t>(colours[i][c] + grain);
        }
    }
    return layers;
}

void synthetic_masks(std::vector<TerrainLayer>& layers, std::uint32_t size) {
    for (std::size_t i = 0; i < layers.size(); ++i) {
        TerrainLayer& l = layers[i];
        assets::Image& m = l.mask;
        m.width = m.height = size; m.srgb = false; m.format = assets::PixelFormat::RGBA8;
        m.pixels.assign(static_cast<std::size_t>(size) * size * 4, 0);
        const std::uint8_t smooth = static_cast<std::uint8_t>(std::clamp(l.smoothness * 255.0f + 0.5f, 0.0f, 255.0f));
        const bool stones = i % 2 == 0;
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x) {
                const std::size_t p = (static_cast<std::size_t>(y) * size + x) * 4;
                float h = 0;
                if (stones) {
                    // four stones a side, each a dome a little off its cell's centre
                    const float u = static_cast<float>(x) / static_cast<float>(size) * 4.0f, v = static_cast<float>(y) / static_cast<float>(size) * 4.0f;
                    const float cu = std::floor(u), cv = std::floor(v);
                    const std::uint32_t hash = (static_cast<std::uint32_t>(cu) * 73856093u) ^ (static_cast<std::uint32_t>(cv) * 19349663u);
                    const float ox = 0.5f + 0.12f * (static_cast<float>(hash & 0xFFu) / 255.0f - 0.5f), oy = 0.5f + 0.12f * (static_cast<float>((hash >> 8) & 0xFFu) / 255.0f - 0.5f);
                    const float dx = u - cu - ox, dy = v - cv - oy, r = 0.42f, d2 = (dx * dx + dy * dy) / (r * r);
                    h = d2 < 1.0f ? 0.2f + 0.8f * std::sqrt(1.0f - d2) : 0.1f;
                } else {
                    const float u = static_cast<float>(x) / static_cast<float>(size), v = static_cast<float>(y) / static_cast<float>(size);
                    h = 0.3f + 0.04f * core::detmath::sinf(u * 6.2831853f * 8.0f + v * 6.2831853f * 2.0f);
                }
                m.pixels[p] = 0;
                m.pixels[p + 1] = static_cast<std::uint8_t>(std::clamp((stones ? 0.45f + 0.55f * h : 1.0f) * 255.0f + 0.5f, 0.0f, 255.0f));
                m.pixels[p + 2] = static_cast<std::uint8_t>(std::clamp(h * 255.0f + 0.5f, 0.0f, 255.0f));
                m.pixels[p + 3] = smooth;
            }
        l.mask_mean = mask_mean(m);
        l.has_mask_mean = true;
    }
}

std::array<float, 4> mask_mean(const assets::Image& mask) {
    std::array<float, 4> out{0, 1, 0.5f, 0};
    if (!rgba8(mask)) return out;
    const std::size_t n = static_cast<std::size_t>(mask.width) * mask.height;
    std::array<std::uint64_t, 4> acc{};
    for (std::size_t i = 0; i < n; ++i) for (std::size_t c = 0; c < 4; ++c) acc[c] += mask.pixels[i * 4 + c];
    for (std::size_t c = 0; c < 4; ++c) out[c] = static_cast<float>(static_cast<double>(acc[c]) / (static_cast<double>(n) * 255.0));
    return out;
}

namespace {
std::array<float, 4> layer_mask_mean(const TerrainLayer& l) { return l.has_mask_mean ? l.mask_mean : mask_mean(l.mask); }
void compute_layer_size_and_top(std::uint32_t first_size, std::uint32_t max_size, LayerCompression compression, std::uint32_t& size_out, std::uint32_t& top_out) noexcept {
    std::uint32_t size = first_size, top = 0;
    while (max_size != 0 && size > max_size && size > 4) { size >>= 1; ++top; }
    if (compression != LayerCompression::None && size % 4 != 0) size = (size + 3u) & ~3u;
    size_out = size;
    top_out = top;
}
// Whether the relief takes a layer's mask
bool gives_heights(const TerrainLayer& l) { return l.depth > 0 && has_mask(l); }
bool masks_layer(const TerrainMaterial& m, const TerrainLayer& l) { return m.heights_only ? gives_heights(l) : has_mask(l); }
// The mask arrays' texels at most: a tier that shrinks its layers keeps the stones in the heights its relief reads
constexpr std::uint32_t kHeightTexels = 1024;
std::uint32_t mask_limit(std::uint32_t layer_size, bool heights) noexcept { return layer_size == 0 || !heights ? layer_size : std::max(layer_size, kHeightTexels); }

// Whether a layer without a normal image takes one from its heights
bool tilts_by_heights(const TerrainLayer& l, bool masks) { return masks && l.depth > 0 && l.normal_file.empty() && !rgba8(l.normal) && has_mask(l); }
// The normal image of a layer that brings none: its mask's heights in metres over the repeat, flat without a depth
bool missing_normal(const TerrainLayer& l, bool masks, std::uint32_t full, assets::Image& out, std::string& error) {
    out.width = out.height = full; out.srgb = false;
    out.pixels.assign(static_cast<std::size_t>(full) * full * 4, 255);
    assets::Image scratch;
    const assets::Image* heights = tilts_by_heights(l, masks) ? layer_image(l.mask, l.mask_file, scratch, error) : nullptr;
    if (!error.empty()) return false;
    if (heights == nullptr) {
        for (std::size_t p = 0; p < out.pixels.size(); p += 4) out.pixels[p] = out.pixels[p + 1] = 128;
        return true;
    }
    const std::uint32_t w = heights->width, h = heights->height;
    out.width = w; out.height = h;
    out.pixels.assign(static_cast<std::size_t>(w) * h * 4, 255);
    const auto at = [&](std::uint32_t x, std::uint32_t y) { return static_cast<float>(heights->pixels[(static_cast<std::size_t>(y % h) * w + x % w) * 4 + 2]) * (l.depth / 255.0f); };
    const float rx = static_cast<float>(w) / (2.0f * std::max(std::fabs(l.tile_x), 0.01f)), rz = static_cast<float>(h) / (2.0f * std::max(std::fabs(l.tile_z), 0.01f));
    const auto byte = [](float v) { return static_cast<std::uint8_t>(std::clamp((v * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f)); };
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            // x along +u, y towards the image's top row
            const float dx = (at(x + w - 1, y) - at(x + 1, y)) * rx, dy = (at(x, y + 1) - at(x, y + h - 1)) * rz, inv = 1.0f / std::sqrt(dx * dx + dy * dy + 1.0f);
            const std::size_t p = (static_cast<std::size_t>(y) * w + x) * 4;
            out.pixels[p] = byte(dx * inv); out.pixels[p + 1] = byte(dy * inv); out.pixels[p + 2] = byte(inv);
        }
    return true;
}
}  // namespace

void take_masks(TerrainMaterial& m, const renderer::RenderSettings& s, bool depths) noexcept {
    m.heights_only = !s.terrain_mask_maps;
    m.mask_maps = s.terrain_mask_maps || (depths && (s.terrain_relief || s.terrain_relief_detail != 0));
}

namespace detail {

void set_mask_record(renderer::GpuTerrainLayer& r, std::uint32_t slice, const std::array<float, 4>& mean, float depth, float level, float span) noexcept {
    r.stochastic_mask_mean = level < 0 ? mean[2] : level;  // terrain_surface_core.slang's `level`
    r.has_mask = renderer::mask_word(span);
    r.mask_remap_offset[3] = depth;
    r.mask_remap_offset[2] = static_cast<float>(slice);
    for (std::size_t c = 0; c < 4; ++c) r.mask_remap_scale[c] = mean[c];
}

std::array<float, 4> layer_mean(const TerrainLayer& l, bool albedo_srgb, float* mean_alpha_out) {
    std::array<float, 4> sum{0, 0, 0, l.smoothness};
    if (l.has_mean) {
        if (mean_alpha_out != nullptr) *mean_alpha_out = l.mean_alpha;
        return l.mean;
    }
    if (!rgba8(l.albedo)) {
        if (mean_alpha_out != nullptr) *mean_alpha_out = l.mean_alpha;
        return sum;
    }
    const std::size_t n = static_cast<std::size_t>(l.albedo.width) * l.albedo.height;
    std::array<float, 256> lut{};
    for (std::size_t v = 0; v < lut.size(); ++v) {
        const float f = static_cast<float>(v) / 255.0f;
        lut[v] = albedo_srgb ? srgb_to_linear(f) : f;
    }
    double acc[3] = {0, 0, 0};
    double acc_a = 0;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t c = 0; c < 3; ++c) acc[c] += static_cast<double>(lut[l.albedo.pixels[i * 4 + c]]);
        acc_a += static_cast<double>(l.albedo.pixels[i * 4 + 3]) / 255.0;
    }
    for (std::size_t c = 0; c < 3; ++c) sum[c] = static_cast<float>(acc[c] / static_cast<double>(n));
    if (mean_alpha_out != nullptr) *mean_alpha_out = static_cast<float>(acc_a / static_cast<double>(n));
    return sum;
}

bool build_layer_arrays(const TerrainMaterial& m, std::uint32_t max_size, bool normals, LayerArrays& out, std::string& error, bool masks) {
    out = LayerArrays{};
    rhi::Format albedo_format = rhi::Format::BC7Srgb;
    if (!resolve_albedo_format(m.compression, m.albedo_srgb, albedo_format, error)) return false;
    const std::int64_t t0 = platform::monotonic_ns();
    out.remap.assign(256, 0);
    out.layer_present.fill(0);
    std::vector<std::uint32_t> used;
    for (std::uint32_t i = 0; i < m.layers.size() && i < kCutQuad; ++i) if (present(m.layers[i])) { out.remap[i] = static_cast<std::uint8_t>(used.size()); out.layer_present[i] = 1; used.push_back(i); }
    out.remap[kCutQuad] = kCutQuad;
    if (used.empty()) return true;
    // the arrays' size: the first layer's, halved until it fits the tier's limit; every layer keeps the whole chain below it
    const TerrainLayer& first = m.layers[used[0]];
    const std::uint32_t first_size = rgba8(first.albedo) ? std::max(first.albedo.width, first.albedo.height) : first.albedo_size;
    std::uint32_t size = 0, top_mip = 0, mask_size = 0, mask_top = 0;
    compute_layer_size_and_top(first_size, max_size, m.compression, size, top_mip);
    out.size = size;
    const assets::TextureRole albedo_role = m.albedo_srgb ? assets::TextureRole::Color : assets::TextureRole::Data;
    const rhi::Format normal_format = m.compression == LayerCompression::None ? rhi::Format::RGBA8Unorm : rhi::Format::BC5Unorm;
    out.albedo.resize(used.size());
    if (normals) out.normal.resize(used.size());
    // the layers with a mask map take a slice each, in layer order; the others read their constants
    std::vector<std::size_t> masked;
    if (masks && m.mask_maps) for (std::size_t li = 0; li < used.size(); ++li) if (masks_layer(m, m.layers[used[li]])) masked.push_back(li);
    compute_layer_size_and_top(first_size, mask_limit(max_size, std::ranges::any_of(masked, [&](std::size_t li) { return gives_heights(m.layers[used[li]]); })), m.compression, mask_size, mask_top);
    out.mask.resize(masked.size());
    const std::size_t plain = used.size() * (normals ? 2u : 1u);
    std::vector<std::string> errors(plain + masked.size());
    const std::uint32_t full = size << top_mip;
    (void)detail::parallel_for(plain + masked.size(), m.workers, [&](std::size_t k) {
        if (k >= plain) {
            const std::size_t mi = k - plain;
            const TerrainLayer& l = m.layers[used[masked[mi]]];
            assets::Image scratch;
            const assets::Image* src = layer_image(l.mask, l.mask_file, scratch, errors[k]);
            if (src == nullptr) { if (errors[k].empty()) errors[k] = "a mask map is not an 8-bit image"; return; }
            (void)encode_layer(*src, assets::TextureRole::Data, mask_format(m.compression), mask_size, mask_top, out.mask[mi], errors[k]);
            return;
        }
        const std::size_t li = k % used.size();
        const TerrainLayer& l = m.layers[used[li]];
        assets::Image scratch;
        if (k < used.size()) {
            const assets::Image* src = layer_image(l.albedo, l.albedo_file, scratch, errors[k]);
            if (src == nullptr || !encode_layer(*src, albedo_role, albedo_format, size, top_mip, out.albedo[li], errors[k])) return;
        } else {
            assets::Image flat;
            const assets::Image* src = layer_image(l.normal, l.normal_file, scratch, errors[k]);
            if (!errors[k].empty()) return;
            if (src == nullptr) {
                if (!missing_normal(l, m.mask_maps, full, flat, errors[k])) return;
                src = &flat;
            }
            if (!encode_layer(*src, assets::TextureRole::Normal, normal_format, size, top_mip, out.normal[li], errors[k])) return;
        }
    });
    for (const std::string& e : errors) if (!e.empty()) { error = "terrain layer: " + e; return false; }
    for (const std::uint32_t i : used) {
        const TerrainLayer& l = m.layers[i];
        out.records.emplace_back();
        renderer::GpuTerrainLayer& r = out.records.back();
        const auto inverse = [](float tile) {
            // a whole number of repeats in kLayerWrap, so the pattern stays where it is when the render origin moves
            const float a = std::max(std::fabs(tile), 0.01f), repeats = std::max(1.0f, std::round(kLayerWrap / a));
            return (tile < 0 ? -1.0f : 1.0f) * repeats / kLayerWrap;
        };
        r.splat_st[0] = inverse(l.tile_x); r.splat_st[1] = inverse(l.tile_z); r.splat_st[2] = 0; r.splat_st[3] = 0;
        r.smoothness = l.smoothness; r.metallic = l.metallic; r.normal_scale = l.normal_scale;
        r.specular_off = (l.specular_off || m.specular_off) ? 1.0f : 0.0f;
        r.stochastic = l.stochastic ? layer_cells_word(normals ? &out.normal[out.records.size() - 1] : nullptr, l.normal_scale) : 0.0f;
        // the shader's fade past the last level: the layer's mean colour, mean alpha, its texels and its last level
        float mean_alpha = 1.0f;
        const std::array<float, 4> mean = layer_mean(l, m.albedo_srgb, &mean_alpha);
        r.diffuse_remap_scale[0] = mean[0]; r.diffuse_remap_scale[1] = mean[1]; r.diffuse_remap_scale[2] = mean[2]; r.diffuse_remap_scale[3] = mean_alpha;
        r.mask_remap_offset[0] = static_cast<float>(size);
        r.mask_remap_offset[1] = static_cast<float>(out.albedo[out.records.size() - 1].mips.size() - 1);
        for (const assets::TextureMip& mip : out.albedo[out.records.size() - 1].mips) out.bytes += mip.bytes.size();
        if (normals) for (const assets::TextureMip& mip : out.normal[out.records.size() - 1].mips) out.bytes += mip.bytes.size();
    }
    for (std::size_t mi = 0; mi < masked.size(); ++mi) {
        const TerrainLayer& l = m.layers[used[masked[mi]]];
        set_mask_record(out.records[masked[mi]], static_cast<std::uint32_t>(mi), layer_mask_mean(l), l.depth, l.level, assets::channel_span(out.mask[mi], 2));
        for (const assets::TextureMip& mip : out.mask[mi].mips) out.mask_bytes += mip.bytes.size();
    }
    out.bytes += out.mask_bytes;
    out.ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    return true;
}

void build_prebaked_layer_arrays(const PrebakedTerrainLayers& pre, LayerArrays& out, bool material_specular_off) {
    out = LayerArrays{};
    out.remap = pre.remap;
    out.layer_present = pre.layer_present;
    out.size = pre.size;
    const auto inverse = [](float tile) {
        const float a = std::max(std::fabs(tile), 0.01f), repeats = std::max(1.0f, std::round(kLayerWrap / a));
        return (tile < 0 ? -1.0f : 1.0f) * repeats / kLayerWrap;
    };
    std::uint32_t slice = 0;
    for (std::size_t li = 0; li < pre.layers.size(); ++li) {
        const PrebakedTerrainLayerMeta& lm = pre.layers[li];
        out.records.emplace_back();
        renderer::GpuTerrainLayer& r = out.records.back();
        r.splat_st[0] = inverse(lm.tile_x); r.splat_st[1] = inverse(lm.tile_z); r.splat_st[2] = 0; r.splat_st[3] = 0;
        r.smoothness = lm.smoothness; r.metallic = lm.metallic; r.normal_scale = lm.normal_scale;
        r.specular_off = (lm.specular_off || material_specular_off) ? 1.0f : 0.0f;
        r.stochastic = lm.stochastic ? layer_cells_word(li < pre.normal.size() ? &pre.normal[li] : nullptr, lm.normal_scale) : 0.0f;
        r.diffuse_remap_scale[0] = lm.mean[0]; r.diffuse_remap_scale[1] = lm.mean[1]; r.diffuse_remap_scale[2] = lm.mean[2]; r.diffuse_remap_scale[3] = lm.mean_alpha;
        r.mask_remap_offset[0] = static_cast<float>(out.size);
        r.mask_remap_offset[1] = static_cast<float>(pre.albedo[li].mips.size() - 1);
        for (const assets::TextureMip& mip : pre.albedo[li].mips) out.bytes += mip.bytes.size();
        if (li < pre.normal.size()) for (const assets::TextureMip& mip : pre.normal[li].mips) out.bytes += mip.bytes.size();
        if (lm.has_mask && slice < pre.mask.size()) {
            set_mask_record(r, slice, lm.mask_mean, lm.depth, lm.level, assets::channel_span(pre.mask[slice], 2));
            ++slice;
        }
    }
    for (const assets::TextureBlob& b : pre.mask) for (const assets::TextureMip& mip : b.mips) out.mask_bytes += mip.bytes.size();
    out.bytes += out.mask_bytes;
}

TerrainStagePlan terrain_stage_plan(renderer::Renderer& r) {
    return TerrainStagePlan{r.device().capabilities().binding == rhi::BindingModel::TextureSlots, r.low_profile(), r.textures().mip_limit()};
}

std::uint32_t TerrainPool::slot_count(std::uint32_t asked) noexcept { return std::clamp(asked, 1u, 2048u); }

TerrainPool::TerrainPool(rhi::Device& d, bool slot_device, std::uint32_t tile_samples, std::uint32_t asked_slots) : device(d), samples(tile_samples), slots(slot_count(asked_slots)) {
    JAGE_PROFILE_ZONE("terrain.pool", "terrain");
    rhi::TextureDesc td;
    td.type = rhi::TextureType::Texture2DArray;
    td.format = rhi::Format::RG8Unorm;
    td.width = td.height = samples + 2;
    td.layers = slots;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    // a texture slots draw reaches the arrays through the window of its material alone (make_materials)
    td.residency = slot_device ? rhi::BindlessResidency::Window : rhi::BindlessResidency::Global;
    td.name = "terrain-slots";
    heights = device.create_texture(td);
    if (!heights.valid()) return;
    td.format = rhi::Format::R8Unorm;
    td.width = td.height = samples + 1;
    td.name = "terrain-surface";
    surface = device.create_texture(td);
}

TerrainPool::~TerrainPool() {
    if (heights.valid()) device.destroy(heights);
    if (surface.valid()) device.destroy(surface);
}

namespace {
bool stage_surface(const TerrainMaterial& m, const std::map<std::string, int, std::less<>>& keywords, StagedTerrainMaterial& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.stage-surface", "terrain");
    const std::string path = platform::is_absolute(m.surface_material) ? m.surface_material : platform::join(m.assets_dir, m.surface_material);
    out.surface_assets_dir = !m.assets_dir.empty() ? m.assets_dir : std::string(platform::parent_path(path));
    std::string text;
    core::json::ParseError pe;
    if (!platform::read_text(path, text) || !core::json::parse(text, out.surface, pe) || out.surface.type() != core::json::Type::Object) {
        error = "terrain surface material " + path + " did not read";
        return false;
    }
    const auto guids = renderer::project_graph_guids(out.surface_assets_dir);
    auto graphs = std::make_shared<std::array<renderer::PreparedTerrainGraph, 2>>();
    if (!renderer::prepare_terrain_graph(out.surface, out.surface_assets_dir, shadergraph::ShaderDomain::Terrain, keywords, guids, (*graphs)[0], error) ||
        !renderer::prepare_terrain_graph(out.surface, out.surface_assets_dir, shadergraph::ShaderDomain::TerrainHoles, keywords, guids, (*graphs)[1], error)) return false;
    out.graphs = std::move(graphs);
    out.has_graph = true;
    return true;
}
}  // namespace

bool stage_terrain_material(const TerrainMaterial& m, const TerrainStagePlan& plan, const std::map<std::string, int, std::less<>>& keywords, const renderer::TextureStore& textures, StagedTerrainMaterial& out,
                            std::string& error) {
    JAGE_PROFILE_ZONE("terrain.stage-material", "terrain");
    out.plan = plan;
    if (!m.surface_material.empty() && !stage_surface(m, keywords, out, error)) return false;
    // the low and slots profiles read no mask and no layer normal; the slots profile's record mask entry holds the heights' array (make_materials)
    const bool reads_normal = !plan.slot_device && !plan.low_profile, reads_mask = reads_normal && m.mask_maps;
    LayerArrays built;
    LayerArrays& la = out.layers;
    std::span<const assets::TextureBlob> albedo, normal, mask;
    if (m.prebaked.valid) {
        build_prebaked_layer_arrays(m.prebaked, la, m.specular_off);
        albedo = m.prebaked.albedo; normal = m.prebaked.normal; mask = m.prebaked.mask;
    } else {
        if (m.encoded == nullptr && !build_layer_arrays(m, m.layer_size, m.normal_maps && reads_normal, built, error, reads_mask)) return false;
        const LayerArrays& from = m.encoded != nullptr ? m.encoded->layers : built;
        la.remap = from.remap; la.layer_present = from.layer_present; la.records = from.records; la.size = from.size;
        la.bytes = from.bytes; la.mask_bytes = from.mask_bytes; la.ms = from.ms;
        albedo = from.albedo; normal = from.normal; mask = from.mask;
    }
    if (!reads_mask) {
        la.bytes -= la.mask_bytes;
        la.mask_bytes = 0;
        mask = {};
        for (renderer::GpuTerrainLayer& r : la.records) r.has_mask = 0;
    }
    if (!reads_normal) {
        for (const assets::TextureBlob& b : normal) for (const assets::TextureMip& mip : b.mips) la.bytes -= mip.bytes.size();
        normal = {};
    }
    if (la.records.empty()) return true;
    out.has_normal = !normal.empty();
    out.mask_layers = static_cast<std::uint32_t>(mask.size());
    out.albedo = textures.stage_encoded_array(albedo, plan.mip_limit);
    if (out.has_normal) out.normal = textures.stage_encoded_array(normal, plan.mip_limit);
    if (out.mask_layers != 0) out.mask = textures.stage_encoded_array(mask, m.heights_only ? 0 : plan.mip_limit);
    if (out.albedo == nullptr || (out.has_normal && out.normal == nullptr) || (out.mask_layers != 0 && out.mask == nullptr)) { error = "the terrain's layer arrays were not made"; return false; }
    const std::string file = m.colour_map_file.empty() ? std::string() : m.colour_map_file + ": ";
    assets::Image image;
    assets::TextureBlob blob;
    const assets::TextureBlob* colour = nullptr;
    if (m.prebaked.valid && m.prebaked.has_colour_map) {
        colour = &m.prebaked.colour_map;
    } else {
        const assets::Image* source = nullptr;
        if (m.colour_map.width != 0 && m.colour_map.pixels.size() == static_cast<std::size_t>(m.colour_map.width) * m.colour_map.height * 4) {
            source = &m.colour_map;
        } else if (!m.colour_map_file.empty()) {
            if (!load_colour_map_image(m.colour_map_file, m.colour_map_smoothness, image, error)) return false;
            source = &image;
        }
        if (source == &m.colour_map && m.encoded != nullptr) {
            colour = &m.encoded->colour;
        } else if (source != nullptr) {
            if (!encode_colour_map_blob(*source, assets::MipBuildCause::Terrain, blob, error, m.colour_map_srgb)) { error = file + error; return false; }
            colour = &blob;
        }
    }
    if (colour == nullptr) return true;
    out.has_colour = true;
    out.clipmap_colour = clipmap_colour_blob(*colour);
    out.clipmap_colour_srgb = colour == &m.prebaked.colour_map ? m.prebaked.colour_map_srgb : m.colour_map_srgb;
    for (const assets::TextureMip& mip : colour->mips) out.colour_bytes += mip.bytes.size();
    out.colour = textures.stage_encoded_array(std::span<const assets::TextureBlob>(colour, 1), plan.mip_limit);
    if (out.colour == nullptr) { error = file + "the terrain's colour map texture was not made"; return false; }
    return true;
}

namespace {
struct FarSource {
    const streaming::FarTerrain* far = nullptr;
    scene::WorldTerrain terrain;
    std::uint32_t quads = 0;
};
float far_height(std::int64_t sx, std::int64_t sz, const void* user) {
    const FarSource& s = *static_cast<const FarSource*>(user);
    const std::uint32_t q = s.quads, side = q + 3;
    const std::uint32_t cx = static_cast<std::uint32_t>(std::min<std::int64_t>(sx / q, s.far->head.count_x - 1));
    const std::uint32_t cz = static_cast<std::uint32_t>(std::min<std::int64_t>(sz / q, s.far->head.count_z - 1));
    const std::size_t x = static_cast<std::size_t>(sx - static_cast<std::int64_t>(cx) * q) + 1;
    const std::size_t z = static_cast<std::size_t>(sz - static_cast<std::int64_t>(cz) * q) + 1;
    return code_height(s.terrain, s.far->codes[cz * s.far->head.count_x + cx][z * side + x]);
}
std::uint8_t far_quad(std::int64_t qx, std::int64_t qz, const void* user) {
    const FarSource& s = *static_cast<const FarSource*>(user);
    const std::uint32_t q = s.quads, side = q + 2;
    const std::uint32_t cx = static_cast<std::uint32_t>(qx / q), cz = static_cast<std::uint32_t>(qz / q);
    if (cx >= s.far->head.count_x || cz >= s.far->head.count_z) return 0;
    const std::size_t x = static_cast<std::size_t>(qx - static_cast<std::int64_t>(cx) * q) + 1;
    const std::size_t z = static_cast<std::size_t>(qz - static_cast<std::int64_t>(cz) * q) + 1;
    return s.far->quads[cz * s.far->head.count_x + cx][z * side + x];
}
}  // namespace

void init_far_geometry(const streaming::FarTerrainHead& h, scene::WorldTerrain& near_t, scene::WorldTerrain& far_t, scene::WorldGrid& far_grid) {
    near_t = scene::WorldTerrain{};
    near_t.set = true;
    near_t.samples = h.tile_samples;
    near_t.base = h.base;
    near_t.quantum = h.quantum;
    for (std::uint32_t i = 0; i < h.layers; ++i) near_t.layers.push_back("layer_" + std::to_string(i));
    far_t = near_t;
    far_t.samples = h.samples;
    far_grid = scene::WorldGrid{};
    far_grid.cell = h.cell;
    far_grid.origin_x = h.origin_x;
    far_grid.origin_z = h.origin_z;
    far_grid.count_x = h.count_x;
    far_grid.count_z = h.count_z;
}

bool bake_far_colour_map_image(const streaming::FarTerrain& far, const scene::WorldTerrain& far_t, const scene::WorldGrid& far_grid, const TerrainMaterial& m,
                               std::uint32_t colour_texels, assets::Image& out, std::string& error) {
    FarSource src{&far, far_t, far.head.samples - 1};
    WorldTiles far_tiles;
    if (!far_tiles.open_function(far_t, far_grid, &far_height, &src, error)) return false;
    far_tiles.set_quads(&far_quad, &src);
    return bake_colour_map(far_tiles, m, colour_texels, out, error);
}

bool load_colour_map_image(std::string_view path, float smoothness_fill, assets::Image& out, std::string& error) {
    out = assets::Image{};
    std::vector<std::uint8_t> data;
    if (!platform::read_file(path, data)) {
        error = "cannot read terrain colour map " + std::string(path);
        return false;
    }
    if (!assets::decode_image(data, out, error) || !rgba8(out)) {
        if (error.empty()) error = std::string(path) + " is not an 8-bit image";
        else error = std::string(path) + ": " + error;
        return false;
    }
    if (out.channels == 1 || out.channels == 3) {
        const auto alpha = static_cast<std::uint8_t>(std::clamp(smoothness_fill, 0.0f, 1.0f) * 255.0f + 0.5f);
        for (std::size_t p = 3; p < out.pixels.size(); p += 4) out.pixels[p] = alpha;
    }
    return true;
}

bool encode_colour_map_blob(const assets::Image& cmap, assets::MipBuildCause cause, assets::TextureBlob& out, std::string& error, bool srgb) {
    assets::Image top = cmap;
    top.srgb = srgb;
    const assets::TextureRole role = srgb ? assets::TextureRole::Color : assets::TextureRole::Data;
    const rhi::Format format = srgb ? rhi::Format::BC3Srgb : rhi::Format::RGBA8Unorm;
    const bool blocks = rhi::format_is_compressed(format);
    if (top.width == 0 || top.height == 0) {
        error = "terrain colour map is empty";
        return false;
    }
    if (blocks && (top.width % 4 != 0 || top.height % 4 != 0)) {
        error = "BC3 terrain colour map requires dimensions divisible by 4 (got " + std::to_string(top.width) + "x" + std::to_string(top.height) + ")";
        return false;
    }
    assets::MipSettings ms;
    ms.edge_u = ms.edge_v = assets::TextureWrap::Clamp;
    out = assets::TextureBlob{};
    out.format = format;
    out.width = top.width;
    out.height = top.height;
    out.srgb = srgb;
    const assets::MipBuildScope mip_scope(cause);
    for (const assets::Image& level : assets::build_mips(top, role, 0, ms)) {
        if (blocks && (level.width % 4 != 0 || level.height % 4 != 0)) break;
        assets::TextureMip tm;
        tm.width = level.width;
        tm.height = level.height;
        if (!assets::encode_texture(level, role, format, 1, tm.bytes, error)) return false;
        out.mips.push_back(std::move(tm));
    }
    if (out.mips.empty()) {
        error = "terrain colour map produced no mip levels";
        return false;
    }
    return true;
}

}  // namespace detail

bool bake_colour_map(WorldTiles& tiles, const TerrainMaterial& m, std::uint32_t texels, assets::Image& out, std::string& error) {
    const scene::WorldGrid& g = tiles.grid();
    const std::uint32_t q = tiles.terrain().samples - 1;
    if (texels == 0 || q % texels != 0) { error = "the colour map's texels per chunk divide its " + std::to_string(q) + " quads"; return false; }
    std::vector<std::array<float, 4>> means(256, std::array<float, 4>{0.18f, 0.18f, 0.18f, 0.1f});
    for (std::uint32_t i = 0; i < m.layers.size() && i < kCutQuad; ++i) if (present(m.layers[i])) means[i] = detail::layer_mean(m.layers[i], m.albedo_srgb);
    out = assets::Image{};
    out.width = g.count_x * texels; out.height = g.count_z * texels; out.srgb = m.colour_map_srgb;
    out.pixels.assign(static_cast<std::size_t>(out.width) * out.height * 4, 0);
    const std::uint32_t per = q / texels;
    for (std::uint32_t cz = 0; cz < g.count_z; ++cz)
        for (std::uint32_t cx = 0; cx < g.count_x; ++cx) {
            const std::vector<std::uint8_t>* quads = tiles.quads(cx, cz);
            for (std::uint32_t tz = 0; tz < texels; ++tz)
                for (std::uint32_t tx = 0; tx < texels; ++tx) {
                    double acc[4] = {0, 0, 0, 0};
                    std::uint32_t n = 0;
                    for (std::uint32_t z = tz * per; z < (tz + 1) * per; ++z)
                        for (std::uint32_t x = tx * per; x < (tx + 1) * per; ++x) {
                            const std::uint8_t v = quads != nullptr ? (*quads)[static_cast<std::size_t>(z) * q + x] : 0;
                            if (v == kCutQuad) continue;
                            for (std::size_t c = 0; c < 4; ++c) acc[c] += static_cast<double>(means[v][c]);
                            ++n;
                        }
                    const std::size_t p = ((static_cast<std::size_t>(cz) * texels + tz) * out.width + static_cast<std::size_t>(cx) * texels + tx) * 4;
                    for (std::size_t c = 0; c < 3; ++c) {
                        const float val = n != 0 ? static_cast<float>(acc[c] / n) : 0.18f;
                        const float enc = m.colour_map_srgb ? linear_to_srgb(val) : val;
                        out.pixels[p + c] = static_cast<std::uint8_t>(std::clamp(enc * 255.0f + 0.5f, 0.0f, 255.0f));
                    }
                    out.pixels[p + 3] = static_cast<std::uint8_t>(std::clamp((n != 0 ? static_cast<float>(acc[3] / n) : 0.1f) * 255.0f + 0.5f, 0.0f, 255.0f));
                }
        }
    return true;
}

namespace {
// A file a layer table names, below the table's own folder: checked there with inside(), empty and `error` set when it leaves.
std::string layer_file(const std::string& dir, std::string_view value, std::string& error) {
    const platform::ResolvedRoot folder(dir.empty() ? std::string(".") : dir);
    std::string full, why;
    if (folder.inside(value, full, why)) return full;
    error = "the layer table names " + std::string(value) + ", no file below its folder: " + why;
    return {};
}
}  // namespace

namespace {
// The "stochastic" object of a layer table or of terrain.layers.json: enabled, rotation (free, quarter, none), band, jitter, scale
bool parse_stochastic(const core::json::Value& v, renderer::StochasticSettings& out, std::string& error) {
    out = renderer::StochasticSettings{};
    if (v.type() != core::json::Type::Object) { error = "'stochastic' must be an object"; return false; }
    for (const auto& [key, value] : v.as_object()) {
        if (key == "enabled" && value.type() == core::json::Type::Bool) out.enabled = value.as_bool();
        else if (key == "rotation" && value.type() == core::json::Type::String && (value.as_string() == "free" || value.as_string() == "quarter" || value.as_string() == "none"))
            out.rotation = value.as_string() == "free" ? renderer::StochasticRotation::Free : value.as_string() == "quarter" ? renderer::StochasticRotation::Quarter : renderer::StochasticRotation::None;
        else if ((key == "band" || key == "jitter") && value.is_number()) (key == "band" ? out.band : out.jitter) = std::clamp(static_cast<float>(value.as_double()), 0.0f, key == "band" ? 1.0f : renderer::kStochasticMaxJitter);
        else if (key == "scale" && value.is_number()) out.scale = std::clamp(static_cast<float>(value.as_double()), 0.0625f, 15.9375f);
        else { error = "'stochastic' has an unknown key or a wrong value: " + key; return false; }
    }
    return true;
}
core::json::Value stochastic_json(const renderer::StochasticSettings& s) {
    core::json::Object o;
    o.emplace_back("band", core::json::Value(static_cast<double>(s.band)));
    o.emplace_back("enabled", core::json::Value(s.enabled));
    o.emplace_back("jitter", core::json::Value(static_cast<double>(s.jitter)));
    o.emplace_back("rotation", core::json::Value(std::string(s.rotation == renderer::StochasticRotation::Free ? "free" : s.rotation == renderer::StochasticRotation::Quarter ? "quarter" : "none")));
    o.emplace_back("scale", core::json::Value(static_cast<double>(s.scale)));
    return core::json::Value(std::move(o));
}
}  // namespace

bool read_layer_table_options(std::string_view path, TerrainLayerTableOptions& out, std::string& error) {
    out = TerrainLayerTableOptions{};
    const std::string layers(path);
    std::vector<std::uint8_t> bytes;
    core::json::Value doc;
    core::json::ParseError pe;
    if (!platform::read_file(layers, bytes) || !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) ||
        doc.type() != core::json::Type::Object || doc.find("layers") == nullptr || doc.find("layers")->type() != core::json::Type::Array) {
        error = "cannot read the layer table " + layers;
        return false;
    }
    if (const core::json::Value* srgb = doc.find("srgb")) {
        if (srgb->type() != core::json::Type::Bool) { error = layers + ": 'srgb' must be a boolean"; return false; }
        out.albedo_srgb = srgb->as_bool();
    }
    if (const core::json::Value* st = doc.find("stochastic"); st != nullptr && !parse_stochastic(*st, out.stochastic, error)) { error = layers + ": " + error; return false; }
    if (const core::json::Value* comp = doc.find("compression")) {
        if (comp->type() != core::json::Type::String || !parse_compression_name(comp->as_string(), out.compression)) {
            error = layers + ": 'compression' must be bc7, bc1 or none";
            return false;
        }
        out.compression_set = true;
    }
    if (!out.albedo_srgb && out.compression_set && out.compression == LayerCompression::BC1) {
        rhi::Format unused = rhi::Format::RGBA8Unorm;
        return resolve_albedo_format(out.compression, out.albedo_srgb, unused, error);
    }
    const std::string dir(platform::parent_path(layers));
    if (const core::json::Value* cm = doc.find("colour_map")) {
        if (cm->type() != core::json::Type::String) { error = layers + ": 'colour_map' must be a string"; return false; }
        if (!cm->as_string().empty()) { out.colour_map_file = layer_file(dir, cm->as_string(), error); if (out.colour_map_file.empty()) return false; }
    }
    if (const core::json::Value* cms = doc.find("colour_map_srgb")) {
        if (cms->type() != core::json::Type::Bool) { error = layers + ": 'colour_map_srgb' must be a boolean"; return false; }
        out.colour_map_srgb = cms->as_bool();
    } else {
        out.colour_map_srgb = out.colour_map_file.empty() ? out.albedo_srgb : true;
    }
    if (const core::json::Value* sm = doc.find("colour_map_smoothness")) {
        if (!sm->is_number()) { error = layers + ": 'colour_map_smoothness' must be a number"; return false; }
        out.colour_map_smoothness = std::clamp(static_cast<float>(sm->as_double()), 0.0f, 1.0f);
    }
    if (const core::json::Value* hb = doc.find("height_blend")) {
        if (!hb->is_number() || !(hb->as_double() >= 0.0 && hb->as_double() <= 1.0)) { error = layers + ": 'height_blend' must be a number from 0 to 1"; return false; }
        out.height_blend = static_cast<float>(hb->as_double());
    }
    for (const core::json::Value& e : doc.find("layers")->as_array()) {
        const core::json::Value* mk = e.type() == core::json::Type::Object ? e.find("mask") : nullptr;
        if (mk == nullptr) continue;
        if (mk->type() != core::json::Type::String || mk->as_string().empty()) { error = layers + ": a layer's 'mask' must name an image"; return false; }
        out.has_masks = true;
        const core::json::Value* depth = e.find("depth");
        out.has_depths = out.has_depths || (depth != nullptr && depth->is_number() && depth->as_double() > 0);
    }
    return true;
}

namespace {
std::atomic<std::uint64_t> g_layer_images_decoded{0};
}  // namespace

std::uint64_t layer_images_decoded() noexcept { return g_layer_images_decoded.load(std::memory_order_relaxed); }

namespace {
bool load_layer_images(std::string_view path, std::vector<TerrainLayer>& out, std::string& error, bool lazy, bool masks, const TerrainLayerTableOptions& opts, const KnownTerrainLayers* known) {
    out.clear();
    const std::string layers(path);
    std::vector<std::uint8_t> bytes;
    core::json::Value doc;
    core::json::ParseError pe;
    if (!platform::read_file(layers, bytes) || !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) || doc.find("layers") == nullptr) { error = "cannot read the layer table " + layers; return false; }
    const std::string dir(platform::parent_path(layers));
    for (const core::json::Value& e : doc.find("layers")->as_array()) {
        const core::json::Value* index = e.find("index");
        const core::json::Value* albedo = e.find("albedo");
        if (index == nullptr || albedo == nullptr || !index->is_number() || index->as_double() < 0 || index->as_double() >= kCutQuad) { error = layers + ": a layer needs an index below 255 and an albedo"; return false; }
        const auto i = static_cast<std::size_t>(index->as_double());
        if (out.size() <= i) out.resize(i + 1);
        TerrainLayer& l = out[i];
        const auto image = [&](const core::json::Value* fp, assets::Image& img) {
            std::vector<std::uint8_t> data;
            if (fp != nullptr) g_layer_images_decoded.fetch_add(1, std::memory_order_relaxed);
            return fp == nullptr || (platform::read_file(layer_file(dir, fp->as_string(), error), data) && assets::decode_image(data, img, error) && img.format == assets::PixelFormat::RGBA8);
        };
        const core::json::Value* mask_val = e.find("mask");
        if (mask_val != nullptr && mask_val->type() == core::json::Type::String) {
            l.mask_file = layer_file(dir, mask_val->as_string(), error);
            if (l.mask_file.empty()) return false;
        }
        const core::json::Value* mask = masks ? mask_val : nullptr;
        if (lazy) {
            const PrebakedTerrainLayerMeta* was = nullptr;
            if (known != nullptr)
                if (const auto it = std::find_if(known->layers.begin(), known->layers.end(), [&](const PrebakedTerrainLayerMeta& k) { return k.world_index == i; }); it != known->layers.end()) was = &*it;
            // the albedo read once for its size and mean, both kept as files
            l.albedo_file = layer_file(dir, albedo->as_string(), error);
            if (const core::json::Value* n = e.find("normal")) l.normal_file = layer_file(dir, n->as_string(), error);
            if (was != nullptr) {
                l.albedo_size = known->albedo_size;
                l.mean = was->mean;
                l.mean_alpha = was->mean_alpha;
            } else {
                assets::Image probe;
                if (!image(albedo, probe)) { if (error.empty()) error = layers + ": layer " + std::to_string(i) + " is not an 8-bit image"; return false; }
                l.albedo_size = std::max(probe.width, probe.height);
                TerrainLayer held;
                held.albedo = std::move(probe);
                l.mean = detail::layer_mean(held, opts.albedo_srgb, &l.mean_alpha);
            }
            l.has_mean = true;
            // the mask read once for its mean when mask maps are enabled, or its known mean
            if (mask != nullptr && was != nullptr && was->has_mask) {
                l.mask_mean = was->mask_mean;
                l.has_mask_mean = true;
            } else if (mask != nullptr) {
                assets::Image mprobe;
                if (!image(mask, mprobe)) { if (error.empty()) error = layers + ": layer " + std::to_string(i) + " mask is not an 8-bit image"; return false; }
                l.mask_mean = mask_mean(mprobe);
                l.has_mask_mean = true;
            }
        } else if (!image(albedo, l.albedo) || !image(e.find("normal"), l.normal)) { if (error.empty()) error = layers + ": layer " + std::to_string(i) + " is not an 8-bit image"; return false; }
        else if (!image(mask, l.mask)) { if (error.empty()) error = layers + ": layer " + std::to_string(i) + " mask is not an 8-bit image"; return false; }
        else if (rgba8(l.mask)) { l.mask.srgb = false; l.mask_mean = mask_mean(l.mask); l.has_mask_mean = true; }
        const auto number = [&](const char* key, float fallback) { const core::json::Value* v = e.find(key); return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback; };
        l.tile_x = number("tile_x", 4); l.tile_z = number("tile_z", 4);
        l.smoothness = number("smoothness", 0.1f); l.metallic = number("metallic", 0); l.normal_scale = number("normal_scale", 1);
        if (const core::json::Value* d = e.find("depth"); d != nullptr) {
            if (!d->is_number() || !(d->as_double() >= 0.0 && d->as_double() <= static_cast<double>(kMaxLayerDepth))) { error = layers + ": layer " + std::to_string(i) + " 'depth' must be metres from 0 to 1"; return false; }
            l.depth = static_cast<float>(d->as_double());
        }
        if (const core::json::Value* d = e.find("level"); d != nullptr) {
            if (!d->is_number() || !(d->as_double() >= 0.0 && d->as_double() <= 1.0)) { error = layers + ": layer " + std::to_string(i) + " 'level' must be a mask height from 0 to 1"; return false; }
            l.level = static_cast<float>(d->as_double());
        }
        if (const core::json::Value* so = e.find("specular_off"); so != nullptr) {
            if (so->type() != core::json::Type::Bool) { error = layers + ": layer " + std::to_string(i) + " 'specular_off' must be a boolean"; return false; }
            l.specular_off = so->as_bool();
        }
        if (const core::json::Value* st = e.find("stochastic"); st != nullptr) {
            if (st->type() != core::json::Type::Bool) { error = layers + ": layer " + std::to_string(i) + " 'stochastic' must be a boolean"; return false; }
            l.stochastic = st->as_bool();
        }
        l.mean[3] = l.smoothness;
    }
    return true;
}
}  // namespace

bool load_layer_table(std::string_view path, std::vector<TerrainLayer>& out, std::string& error, bool lazy, const KnownTerrainLayers* known) {
    TerrainLayerTableOptions opts;
    if (!read_layer_table_options(path, opts, error)) { out.clear(); return false; }
    return load_layer_images(path, out, error, lazy, true, opts, known);
}

bool load_layer_table(std::string_view path, TerrainMaterial& out, std::string& error, bool lazy, const KnownTerrainLayers* known) {
    TerrainLayerTableOptions opts;
    if (!read_layer_table_options(path, opts, error)) return false;
    out.albedo_srgb = opts.albedo_srgb;
    out.stochastic = opts.stochastic;
    if (opts.compression_set) out.compression = opts.compression;
    out.colour_map_file = opts.colour_map_file;
    out.colour_map_srgb = opts.colour_map_srgb;
    out.colour_map_smoothness = opts.colour_map_smoothness;
    out.height_blend = opts.height_blend;
    rhi::Format unused = rhi::Format::RGBA8Unorm;
    if (!resolve_albedo_format(out.compression, out.albedo_srgb, unused, error)) return false;
    return load_layer_images(path, out.layers, error, lazy, out.mask_maps, opts, known);
}

bool read_layer_table_surface_material(std::string_view path, std::string& out, std::string& error) {
    out.clear();
    const std::string layers(path);
    std::vector<std::uint8_t> bytes;
    core::json::Value doc;
    core::json::ParseError pe;
    if (!platform::read_file(layers, bytes) || !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) || doc.type() != core::json::Type::Object) {
        error = "cannot read the layer table " + layers;
        return false;
    }
    const core::json::Value* sm = doc.find("surface_material");
    if (sm == nullptr) return true;
    if (sm->type() != core::json::Type::String) {
        error = layers + ": surface_material must be a string";
        return false;
    }
    out = sm->as_string();
    return true;
}

bool project_material(const scene::Project& project, std::uint32_t world_layers, std::string_view layers, std::uint32_t layer_size, TerrainMaterial& out, std::string& error) {
    out = TerrainMaterial{};
    out.layer_size = layer_size;
    out.assets_dir = platform::join(std::string(project.folder()), "assets");
    const core::json::Value* streaming = project.settings().type() == core::json::Type::Object ? project.settings().find("streaming") : nullptr;
    const core::json::Value* client = streaming != nullptr && streaming->type() == core::json::Type::Object ? streaming->find("client") : nullptr;
    if (client != nullptr && client->type() != core::json::Type::Object) client = nullptr;
    std::string table(layers);
    if (const core::json::Value* t = client != nullptr ? client->find("terrain_layers") : nullptr; table.empty() && t != nullptr && t->type() == core::json::Type::String) table = t->as_string();
    if (table.empty()) {
        out.layers = starting_layers(world_layers);
        return true;
    }
    std::string path;
    if (!project.resolved_root()->inside(table, path, error)) { error = "terrain layers " + table + ": " + error; return false; }
    if (!load_layer_table(path, out, error, true) || !read_layer_table_surface_material(path, out.surface_material, error)) return false;
    if (const core::json::Value* sm = client != nullptr ? client->find("terrain_surface_material") : nullptr; sm != nullptr && sm->type() == core::json::Type::String && !sm->as_string().empty())
        out.surface_material = sm->as_string();
    return true;
}

namespace {

bool parse_hex64(std::string_view hex, core::Sha256& out) noexcept {
    if (hex.size() != 64) return false;
    auto nib = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return true;
}

core::Sha256 hash_layer_source(const assets::Image& img, const std::string& file, std::string_view tag) {
    core::Sha256Stream s;
    s.update(tag);
    if (!file.empty()) {
        std::vector<std::uint8_t> data;
        if (platform::read_file(file, data)) {
            s.update(std::span<const std::uint8_t>(data));
            return s.finish();
        }
    }
    if (rgba8(img)) {
        const std::uint32_t wh[2] = {img.width, img.height};
        s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(wh), sizeof wh));
        s.update(std::span<const std::uint8_t>(img.pixels));
    }
    return s.finish();
}

}  // namespace

bool terrain_layers_descriptor_hash(std::string_view layers_json_path, std::uint32_t synthetic_count, core::Sha256& out, std::string& error) {
    core::Sha256Stream s;
    s.update("jage-terrain-layers-desc 1");
    if (layers_json_path.empty()) {
        s.update("starting-layers-1:");
        s.update(std::to_string(synthetic_count));
        s.update(":64");
        out = s.finish();
        return true;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(layers_json_path, bytes)) {
        error = "cannot read the layer table " + std::string(layers_json_path);
        return false;
    }
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) || doc.find("layers") == nullptr || doc.find("layers")->type() != core::json::Type::Array) {
        error = "cannot read the layer table " + std::string(layers_json_path);
        return false;
    }
    s.update("file:");
    s.update(core::json::write(doc));
    out = s.finish();
    return true;
}

namespace {
bool stopped(const std::atomic<bool>* stop, std::string& error) {
    if (stop == nullptr || !stop->load(std::memory_order_acquire)) return false;
    error = "stopped";
    return true;
}
}  // namespace

bool terrain_layers_sources_hash(std::string_view layers_json_path, std::uint32_t synthetic_count, core::Sha256& out, std::string& error, const std::atomic<bool>* stop) {
    core::Sha256Stream s;
    s.update("jage-terrain-layers-sources 1");
    if (layers_json_path.empty()) {
        s.update("starting-layers-1:");
        s.update(std::to_string(synthetic_count));
        s.update(":64");
        out = s.finish();
        return true;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(layers_json_path, bytes)) {
        error = "cannot read the layer table " + std::string(layers_json_path);
        return false;
    }
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, pe) || doc.find("layers") == nullptr || doc.find("layers")->type() != core::json::Type::Array) {
        error = "cannot read the layer table " + std::string(layers_json_path);
        return false;
    }
    const std::string dir(platform::parent_path(layers_json_path));
    for (const core::json::Value& e : doc.find("layers")->as_array()) {
        for (const char* field : {"albedo", "normal", "mask"}) {
            const core::json::Value* fp = e.find(field);
            if (fp == nullptr || fp->type() != core::json::Type::String || fp->as_string().empty()) continue;
            const std::string full = layer_file(dir, fp->as_string(), error);
            if (stopped(stop, error)) return false;
            std::vector<std::uint8_t> img_bytes;
            if (full.empty()) return false;
            if (!platform::read_file(full, img_bytes)) {
                error = "cannot read terrain layer image " + full;
                return false;
            }
            s.update(field);
            s.update(fp->as_string());
            const core::Sha256 fh = core::sha256(img_bytes);
            s.update(std::span<const std::uint8_t>(fh.bytes));
        }
    }
    if (const core::json::Value* cm = doc.find("colour_map"); cm != nullptr && cm->type() == core::json::Type::String && !cm->as_string().empty()) {
        const std::string full = layer_file(dir, cm->as_string(), error);
        std::vector<std::uint8_t> img_bytes;
        if (full.empty()) return false;
        if (!platform::read_file(full, img_bytes)) {
            error = "cannot read terrain colour map " + full;
            return false;
        }
        s.update("colour_map");
        s.update(cm->as_string());
        const core::Sha256 fh = core::sha256(img_bytes);
        s.update(std::span<const std::uint8_t>(fh.bytes));
    }
    out = s.finish();
    return true;
}

bool derive_streamed_terrain_layers(assets::DerivationCache& cache, std::span<const std::uint8_t> far_bytes, const TerrainMaterial& m, std::uint32_t colour_texels,
                                    std::string_view profile, const core::Sha256& layers_hash, const core::Sha256& sources_hash, DerivedTerrainLayersResult& out, std::string& error,
                                    const std::atomic<bool>* stop) {
    out = DerivedTerrainLayersResult{};
    rhi::Format albedo_format = rhi::Format::BC7Srgb;
    if (!resolve_albedo_format(m.compression, m.albedo_srgb, albedo_format, error)) return false;
    streaming::FarTerrain far;
    if (!streaming::read_far_terrain(far_bytes, far, error)) { error = "terrain.jagefar: " + error; return false; }
    std::vector<std::uint8_t> remap(256, 0);
    std::vector<std::uint32_t> used;
    for (std::uint32_t i = 0; i < m.layers.size() && i < kCutQuad; ++i) {
        if (present(m.layers[i])) {
            remap[i] = static_cast<std::uint8_t>(used.size());
            used.push_back(i);
        }
    }
    remap[kCutQuad] = kCutQuad;
    if (used.empty()) { error = "terrain material has no layers to derive"; return false; }
    const TerrainLayer& first = m.layers[used[0]];
    const std::uint32_t first_size = rgba8(first.albedo) ? std::max(first.albedo.width, first.albedo.height) : first.albedo_size;
    std::uint32_t size = 0, top_mip = 0;
    compute_layer_size_and_top(first_size, m.layer_size, m.compression, size, top_mip);
    const assets::TextureRole albedo_role = m.albedo_srgb ? assets::TextureRole::Color : assets::TextureRole::Data;
    const rhi::Format normal_format = m.compression == LayerCompression::None ? rhi::Format::RGBA8Unorm : rhi::Format::BC5Unorm;
    const std::uint32_t full = size << top_mip;
    std::vector<core::Sha256> albedo_keys(used.size()), normal_keys(m.normal_maps ? used.size() : 0), albedo_sources(used.size());
    std::vector<std::array<float, 4>> means(used.size());
    std::vector<float> mean_alphas(used.size(), 1.0f);
    std::vector<std::size_t> masked;
    if (m.mask_maps) for (std::size_t li = 0; li < used.size(); ++li) if (masks_layer(m, m.layers[used[li]])) masked.push_back(li);
    std::uint32_t mask_size = 0, mask_top = 0;
    compute_layer_size_and_top(first_size, mask_limit(m.layer_size, std::ranges::any_of(masked, [&](std::size_t li) { return gives_heights(m.layers[used[li]]); })), m.compression, mask_size, mask_top);
    std::vector<core::Sha256> mask_keys(masked.size());
    const std::size_t plain = used.size() * (m.normal_maps ? 2u : 1u);
    std::vector<std::string> errors(plain + masked.size());
    for (std::size_t li = 0; li < used.size(); ++li) {
        if (stopped(stop, error)) return false;
        const TerrainLayer& l = m.layers[used[li]];
        means[li] = detail::layer_mean(l, m.albedo_srgb, &mean_alphas[li]);
        if (!l.albedo_file.empty()) out.source_files.push_back(l.albedo_file);
        if (m.normal_maps && !l.normal_file.empty()) out.source_files.push_back(l.normal_file);
        const auto make_layer_key = [&](assets::TextureRole role, rhi::Format fmt, const core::Sha256& src_hash, bool of_mask = false) {
            core::Sha256Stream ks;
            ks.update("jage-terrain-layer 1");
            ks.update(std::to_string(assets::kTextureEncoderVersion));
            ks.update(rhi::format_name(fmt));
            ks.update(assets::role_name(role));
            const std::uint32_t dims[2] = {of_mask ? mask_size : size, of_mask ? mask_top : top_mip};
            ks.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(dims), sizeof dims));
            ks.update(std::span<const std::uint8_t>(src_hash.bytes));
            return cache.relaxed_key(ks.finish());
        };
        albedo_sources[li] = hash_layer_source(l.albedo, l.albedo_file, "albedo");
        albedo_keys[li] = make_layer_key(albedo_role, albedo_format, albedo_sources[li]);
        if (m.normal_maps) {
            const std::string heights = tilts_by_heights(l, m.mask_maps) ? "normal-of-heights:" + hash_layer_source(l.mask, l.mask_file, "mask").hex() + ":" + std::to_string(l.depth) + ":" + std::to_string(l.tile_x) + ":" + std::to_string(l.tile_z) : std::string();
            const core::Sha256 n_src = (!l.normal_file.empty() || rgba8(l.normal)) ? hash_layer_source(l.normal, l.normal_file, "normal") : core::sha256(!heights.empty() ? heights : "flat-normal:" + std::to_string(full));
            normal_keys[li] = make_layer_key(assets::TextureRole::Normal, normal_format, n_src);
        }
        if (const auto at = std::find(masked.begin(), masked.end(), li); at != masked.end()) {
            if (!l.mask_file.empty()) out.source_files.push_back(l.mask_file);
            mask_keys[static_cast<std::size_t>(at - masked.begin())] = make_layer_key(assets::TextureRole::Data, detail::mask_format(m.compression), hash_layer_source(l.mask, l.mask_file, "mask"), true);
        }
    }
    // one job per distinct key, so a key that several layers share is derived once
    std::vector<std::size_t> jobs;
    std::vector<core::Sha256> job_keys;
    for (std::size_t k = 0; k < plain + masked.size(); ++k) {
        const core::Sha256& key = k >= plain ? mask_keys[k - plain] : k < used.size() ? albedo_keys[k] : normal_keys[k - used.size()];
        if (std::find(job_keys.begin(), job_keys.end(), key) == job_keys.end()) { job_keys.push_back(key); jobs.push_back(k); }
    }
    std::vector<std::uint8_t> derived_flags(jobs.size(), 0), cached_flags(jobs.size(), 0);
    (void)detail::parallel_for(jobs.size(), m.workers, [&](std::size_t j) {
        if (stop != nullptr && stop->load(std::memory_order_acquire)) return;
        const std::size_t k = jobs[j];
        const std::size_t li = k >= plain ? masked[k - plain] : k % used.size();
        const TerrainLayer& l = m.layers[used[li]];
        const core::Sha256 key = k >= plain ? mask_keys[k - plain] : k < used.size() ? albedo_keys[li] : normal_keys[li];
        if (cache.touch(key)) { cached_flags[j] = 1; return; }
        assets::Image scratch;
        assets::TextureBlob blob;
        if (k >= plain) {
            const assets::Image* src = layer_image(l.mask, l.mask_file, scratch, errors[k]);
            if (src == nullptr) { if (errors[k].empty()) errors[k] = "a mask map is not an 8-bit image"; return; }
            if (!encode_layer(*src, assets::TextureRole::Data, detail::mask_format(m.compression), mask_size, mask_top, blob, errors[k])) return;
        } else if (k < used.size()) {
            const assets::Image* src = layer_image(l.albedo, l.albedo_file, scratch, errors[k]);
            if (src == nullptr || !encode_layer(*src, albedo_role, albedo_format, size, top_mip, blob, errors[k])) return;
        } else {
            assets::Image flat;
            const assets::Image* src = layer_image(l.normal, l.normal_file, scratch, errors[k]);
            if (!errors[k].empty()) return;
            if (src == nullptr) {
                if (!missing_normal(l, m.mask_maps, full, flat, errors[k])) return;
                src = &flat;
            }
            if (!encode_layer(*src, assets::TextureRole::Normal, normal_format, size, top_mip, blob, errors[k])) return;
        }
        const std::vector<std::uint8_t> bytes = assets::serialize_texture(blob);
        if (!cache.write(key, bytes)) { errors[k] = "cannot store derived terrain layer blob " + key.hex(); return; }
        derived_flags[j] = 1;
    });
    if (stopped(stop, error)) return false;
    for (const std::string& e : errors) if (!e.empty()) { error = "terrain layer: " + e; return false; }
    const core::Sha256 far_hash = core::sha256(far_bytes);
    const rhi::Format cmap_format = m.colour_map_srgb ? rhi::Format::BC3Srgb : rhi::Format::RGBA8Unorm;
    const bool external_cmap = !m.colour_map_file.empty();
    core::Sha256 colour_key;
    if (external_cmap) {
        std::vector<std::uint8_t> cmap_file_bytes;
        if (!platform::read_file(m.colour_map_file, cmap_file_bytes)) {
            error = "cannot read terrain colour map " + m.colour_map_file;
            return false;
        }
        out.source_files.push_back(m.colour_map_file);
        const core::Sha256 cmap_file_hash = core::sha256(cmap_file_bytes);
        const float sm = std::clamp(m.colour_map_smoothness, 0.0f, 1.0f);
        std::uint8_t sm_bytes[sizeof(float)]{};
        std::memcpy(sm_bytes, &sm, sizeof sm_bytes);
        core::Sha256Stream cs;
        cs.update("jage-terrain-colour-file 1");
        cs.update(std::to_string(assets::kTextureEncoderVersion));
        cs.update(rhi::format_name(cmap_format));
        cs.update(m.colour_map_srgb ? "1" : "0");
        cs.update(std::span<const std::uint8_t>(sm_bytes));
        cs.update(std::span<const std::uint8_t>(cmap_file_hash.bytes));
        colour_key = cache.relaxed_key(cs.finish());
    } else {
        // the bake's inputs, never its float results: per used layer its albedo source, smoothness and given mean
        const auto bits = [&](core::Sha256Stream& s, const float* v, std::size_t n) { s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v), n * sizeof(float))); };
        core::Sha256Stream cs;
        cs.update("jage-terrain-colour 2");
        cs.update(std::to_string(assets::kTextureEncoderVersion));
        cs.update(rhi::format_name(cmap_format));
        cs.update(std::to_string(colour_texels));
        cs.update(std::span<const std::uint8_t>(far_hash.bytes));
        for (std::size_t li = 0; li < used.size(); ++li) {
            const TerrainLayer& l = m.layers[used[li]];
            cs.update(std::to_string(used[li]));
            cs.update(std::span<const std::uint8_t>(albedo_sources[li].bytes));
            bits(cs, &l.smoothness, 1);
            cs.update(l.has_mean ? "m" : "-");
            if (l.has_mean) {
                bits(cs, l.mean.data(), l.mean.size());
                bits(cs, &l.mean_alpha, 1);
            }
        }
        cs.update(m.albedo_srgb ? "s" : "u");
        colour_key = cache.relaxed_key(cs.finish());
    }
    bool colour_derived = false;
    if (!cache.touch(colour_key)) {
        assets::Image cmap;
        if (external_cmap) {
            if (!detail::load_colour_map_image(m.colour_map_file, m.colour_map_smoothness, cmap, error)) return false;
        } else {
            scene::WorldTerrain near_t, far_t;
            scene::WorldGrid far_grid;
            detail::init_far_geometry(far.head, near_t, far_t, far_grid);
            if (!detail::bake_far_colour_map_image(far, far_t, far_grid, m, colour_texels, cmap, error)) return false;
        }
        assets::TextureBlob blob;
        if (!detail::encode_colour_map_blob(cmap, assets::MipBuildCause::Derivation, blob, error, m.colour_map_srgb)) {
            if (external_cmap) error = m.colour_map_file + ": " + error;
            return false;
        }
        const std::vector<std::uint8_t> cbytes = assets::serialize_texture(blob);
        if (!cache.write(colour_key, cbytes)) { error = "cannot store derived terrain colour map " + colour_key.hex(); return false; }
        colour_derived = true;
    }
    for (std::size_t j = 0; j < jobs.size(); ++j) { out.derived += derived_flags[j]; out.cached += cached_flags[j]; }
    if (colour_derived) ++out.derived; else ++out.cached;
    for (const core::Sha256& k : albedo_keys) out.keys.push_back(k);
    for (const core::Sha256& k : normal_keys) out.keys.push_back(k);
    for (const core::Sha256& k : mask_keys) out.keys.push_back(k);
    out.keys.push_back(colour_key);
    std::sort(out.keys.begin(), out.keys.end(), [](const core::Sha256& a, const core::Sha256& b) { return a.bytes < b.bytes; });
    out.keys.erase(std::unique(out.keys.begin(), out.keys.end()), out.keys.end());
    // Serialize sorted deterministic terrain.layers.json (format 1).
    core::json::Array jlayers;
    for (std::size_t li = 0; li < used.size(); ++li) {
        const TerrainLayer& l = m.layers[used[li]];
        core::json::Array jmean;
        for (const float v : means[li]) jmean.emplace_back(static_cast<double>(v));
        core::json::Object lo;
        lo.emplace_back("albedo_key", core::json::Value(albedo_keys[li].hex()));
        if (const auto at = std::find(masked.begin(), masked.end(), li); at != masked.end()) {
            lo.emplace_back("mask_key", core::json::Value(mask_keys[static_cast<std::size_t>(at - masked.begin())].hex()));
            core::json::Array jmask;
            for (const float v : layer_mask_mean(l)) jmask.emplace_back(static_cast<double>(v));
            lo.emplace_back("mask_mean", core::json::Value(std::move(jmask)));
            if (l.depth > 0.0f) lo.emplace_back("depth", core::json::Value(static_cast<double>(l.depth)));
            if (l.level >= 0.0f) lo.emplace_back("level", core::json::Value(static_cast<double>(l.level)));
        }
        lo.emplace_back("mean", core::json::Value(std::move(jmean)));
        if (std::fabs(mean_alphas[li] - 1.0f) > 1e-6f) lo.emplace_back("mean_alpha", core::json::Value(static_cast<double>(mean_alphas[li])));
        lo.emplace_back("metallic", core::json::Value(static_cast<double>(l.metallic)));
        if (m.normal_maps) lo.emplace_back("normal_key", core::json::Value(normal_keys[li].hex()));
        lo.emplace_back("normal_scale", core::json::Value(static_cast<double>(l.normal_scale)));
        lo.emplace_back("smoothness", core::json::Value(static_cast<double>(l.smoothness)));
        if (l.specular_off || m.specular_off) lo.emplace_back("specular_off", core::json::Value(true));
        if (!l.stochastic) lo.emplace_back("stochastic", core::json::Value(false));
        lo.emplace_back("tile_x", core::json::Value(static_cast<double>(l.tile_x)));
        lo.emplace_back("tile_z", core::json::Value(static_cast<double>(l.tile_z)));
        lo.emplace_back("world_index", core::json::Value(static_cast<std::int64_t>(used[li])));
        jlayers.emplace_back(std::move(lo));
    }
    core::json::Array jremap;
    for (const std::uint8_t rv : remap) jremap.emplace_back(static_cast<std::int64_t>(rv));
    core::json::Object root;
    if (!m.albedo_srgb) root.emplace_back("albedo_srgb", core::json::Value(false));
    root.emplace_back("colour_map_key", core::json::Value(colour_key.hex()));
    if (external_cmap) root.emplace_back("colour_map_source", core::json::Value(true));
    if (!m.colour_map_srgb) root.emplace_back("colour_map_srgb", core::json::Value(false));
    root.emplace_back("colour_texels", core::json::Value(static_cast<std::int64_t>(colour_texels)));
    root.emplace_back("compression", core::json::Value(std::string(compression_name(m.compression))));
    root.emplace_back("far_hash", core::json::Value(far_hash.hex()));
    root.emplace_back("first_albedo_size", core::json::Value(static_cast<std::int64_t>(first_size)));
    root.emplace_back("format", core::json::Value(kTerrainLayersFormat));
    root.emplace_back("has_normals", core::json::Value(m.normal_maps));
    if (m.heights_only && !masked.empty()) root.emplace_back("heights_only", core::json::Value(true));
    if (m.height_blend > 0.0f) root.emplace_back("height_blend", core::json::Value(static_cast<double>(m.height_blend)));
    root.emplace_back("layer_size", core::json::Value(static_cast<std::int64_t>(m.layer_size)));
    root.emplace_back("layers", core::json::Value(std::move(jlayers)));
    if (!masked.empty()) root.emplace_back("masks", core::json::Value(true));
    if (m.stochastic.enabled) root.emplace_back("stochastic", stochastic_json(m.stochastic));
    root.emplace_back("layers_hash", core::json::Value(layers_hash.hex()));
    root.emplace_back("profile", core::json::Value(std::string(profile)));
    root.emplace_back("remap", core::json::Value(std::move(jremap)));
    root.emplace_back("size", core::json::Value(static_cast<std::int64_t>(size)));
    root.emplace_back("sources_hash", core::json::Value(sources_hash.hex()));
    if (!m.surface_material.empty()) root.emplace_back("surface_material", core::json::Value(m.surface_material));
    root.emplace_back("top_mip", core::json::Value(static_cast<std::int64_t>(top_mip)));
    out.json = core::json::write(core::json::Value(std::move(root)));
    return true;
}

bool known_terrain_layers(std::string_view json, const core::Sha256& layers_hash, const core::Sha256& sources_hash, KnownTerrainLayers& out) {
    out = KnownTerrainLayers{};
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(json, doc, pe) || doc.type() != core::json::Type::Object) return false;
    const auto is = [&](const char* key, const std::string& hex) { const core::json::Value* v = doc.find(key); return v != nullptr && v->type() == core::json::Type::String && v->as_string() == hex; };
    const core::json::Value* format = doc.find("format");
    const core::json::Value* size = doc.find("first_albedo_size");
    const core::json::Value* layers = doc.find("layers");
    if (format == nullptr || format->type() != core::json::Type::Int || format->as_int() != kTerrainLayersFormat || !is("layers_hash", layers_hash.hex()) || !is("sources_hash", sources_hash.hex()) ||
        size == nullptr || size->type() != core::json::Type::Int || size->as_int() <= 0 || size->as_int() > 65536 || layers == nullptr || layers->type() != core::json::Type::Array) return false;
    const auto four = [](const core::json::Value* v, std::array<float, 4>& to) {
        if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 4) return false;
        for (std::size_t c = 0; c < 4; ++c) {
            if (!v->as_array()[c].is_number()) return false;
            to[c] = static_cast<float>(v->as_array()[c].as_double());
        }
        return true;
    };
    for (const core::json::Value& l : layers->as_array()) {
        if (l.type() != core::json::Type::Object) return false;
        PrebakedTerrainLayerMeta m;
        const core::json::Value* index = l.find("world_index");
        if (index == nullptr || index->type() != core::json::Type::Int || index->as_int() < 0 || index->as_int() >= kCutQuad || !four(l.find("mean"), m.mean)) return false;
        m.world_index = static_cast<std::uint32_t>(index->as_int());
        if (const core::json::Value* a = l.find("mean_alpha"); a != nullptr) {
            if (!a->is_number()) return false;
            m.mean_alpha = static_cast<float>(a->as_double());
        }
        m.has_mask = four(l.find("mask_mean"), m.mask_mean);
        out.layers.push_back(m);
    }
    out.albedo_size = static_cast<std::uint32_t>(size->as_int());
    return !out.layers.empty();
}

bool load_streamed_terrain_layers(std::string_view json_text, assets::DerivationCache& cache, std::uint32_t expected_layer_size, bool expected_normals,
                                  LayerCompression expected_compression, const core::Sha256& expected_layers_hash, const core::Sha256* expected_sources_hash,
                                  std::span<const std::uint8_t> far_bytes, std::uint32_t expected_colour_texels, PrebakedTerrainLayers& out, std::string& error,
                                  bool expected_albedo_srgb, bool expected_colour_map_srgb, bool expected_colour_map_external, bool expected_masks, bool expected_heights_only) {
    out = PrebakedTerrainLayers{};
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(json_text, doc, pe) || doc.type() != core::json::Type::Object) {
        error = "terrain.layers.json is not a JSON object";
        return false;
    }
    const auto req_int = [&](const char* name, std::int64_t& val) -> bool {
        const core::json::Value* v = doc.find(name);
        if (v == nullptr || v->type() != core::json::Type::Int) { error = std::string("terrain.layers.json missing integer '") + name + "'"; return false; }
        val = v->as_int();
        return true;
    };
    const auto req_str = [&](const char* name, std::string& val) -> bool {
        const core::json::Value* v = doc.find(name);
        if (v == nullptr || v->type() != core::json::Type::String) { error = std::string("terrain.layers.json missing string '") + name + "'"; return false; }
        val = v->as_string();
        return true;
    };
    const auto opt_bool = [&](const char* name, bool fallback, bool& val) -> bool {
        const core::json::Value* v = doc.find(name);
        if (v == nullptr) { val = fallback; return true; }
        if (v->type() != core::json::Type::Bool) { error = std::string("terrain.layers.json invalid boolean '") + name + "'"; return false; }
        val = v->as_bool();
        return true;
    };
    std::int64_t fmt = 0, layer_size = 0, size = 0, top_mip = 0, first_size = 0, colour_texels = 0;
    if (!req_int("format", fmt) || !req_int("layer_size", layer_size) || !req_int("size", size) || !req_int("top_mip", top_mip) ||
        !req_int("first_albedo_size", first_size) || !req_int("colour_texels", colour_texels)) return false;
    if (fmt > kTerrainLayersFormat) { error = "terrain.layers.json: " + core::newer_format_text("jage-terrain-layers", fmt, kTerrainLayersFormat); return false; }
    if (fmt != kTerrainLayersFormat) { error = "terrain.layers.json format " + std::to_string(fmt) + " is not supported (expected " + std::to_string(kTerrainLayersFormat) + ")"; return false; }
    const core::json::Value* hn = doc.find("has_normals");
    if (hn == nullptr || hn->type() != core::json::Type::Bool) { error = "terrain.layers.json missing boolean 'has_normals'"; return false; }
    const bool has_normals = hn->as_bool();
    bool albedo_srgb = true, colour_map_srgb = true, colour_map_source = false, masks = false, heights_only = false;
    if (!opt_bool("albedo_srgb", true, albedo_srgb) || !opt_bool("colour_map_srgb", true, colour_map_srgb) || !opt_bool("colour_map_source", false, colour_map_source) ||
        !opt_bool("masks", false, masks) || !opt_bool("heights_only", false, heights_only)) return false;
    if (masks != expected_masks) {
        error = std::string("terrain.layers.json masks mismatch (baked ") + (masks ? "true" : "false") + ", running profile asks " + (expected_masks ? "true" : "false") + ")";
        return false;
    }
    if (masks && heights_only != expected_heights_only) {
        error = std::string("terrain.layers.json heights_only mismatch (baked ") + (heights_only ? "true" : "false") + ", running profile asks " + (expected_heights_only ? "true" : "false") + ")";
        return false;
    }
    if (const core::json::Value* hb = doc.find("height_blend"); hb != nullptr) {
        if (!hb->is_number() || !(hb->as_double() >= 0.0 && hb->as_double() <= 1.0)) { error = "terrain.layers.json 'height_blend' must be a number from 0 to 1"; return false; }
        out.height_blend = static_cast<float>(hb->as_double());
    }
    std::string comp_str, lhash_str, shash_str, fhash_str, cmap_str;
    if (!req_str("compression", comp_str) || !req_str("layers_hash", lhash_str) || !req_str("sources_hash", shash_str) || !req_str("far_hash", fhash_str) || !req_str("colour_map_key", cmap_str)) return false;
    LayerCompression comp = LayerCompression::BC7;
    if (!parse_compression_name(comp_str, comp)) { error = "terrain.layers.json has invalid compression '" + comp_str + "'"; return false; }
    if (const core::json::Value* st = doc.find("stochastic"); st != nullptr && !parse_stochastic(*st, out.stochastic, error)) { error = "terrain.layers.json: " + error; return false; }
    core::Sha256 lhash, shash, fhash, cmap_key;
    if (!parse_hex64(lhash_str, lhash) || !parse_hex64(shash_str, shash) || !parse_hex64(fhash_str, fhash) || !parse_hex64(cmap_str, cmap_key)) { error = "terrain.layers.json has an invalid 64-hex hash"; return false; }
    // Strict descriptor verification against what start_terrain computes for the running profile.
    if (layer_size < 0 || static_cast<std::uint32_t>(layer_size) != expected_layer_size) {
        error = "terrain.layers.json layer_size mismatch (baked " + std::to_string(layer_size) + ", running profile asks " + std::to_string(expected_layer_size) + ")";
        return false;
    }
    if (has_normals != expected_normals) {
        error = std::string("terrain.layers.json has_normals mismatch (baked ") + (has_normals ? "true" : "false") + ", running profile asks " + (expected_normals ? "true" : "false") + ")";
        return false;
    }
    if (comp != expected_compression) {
        error = "terrain.layers.json compression mismatch (baked " + comp_str + ", running profile asks " + std::string(compression_name(expected_compression)) + ")";
        return false;
    }
    if (albedo_srgb != expected_albedo_srgb) {
        error = std::string("terrain.layers.json albedo_srgb mismatch (baked ") + (albedo_srgb ? "true" : "false") + ", running profile asks " + (expected_albedo_srgb ? "true" : "false") + ")";
        return false;
    }
    if (colour_map_srgb != expected_colour_map_srgb) {
        error = std::string("terrain.layers.json colour_map_srgb mismatch (baked ") + (colour_map_srgb ? "true" : "false") + ", running profile asks " + (expected_colour_map_srgb ? "true" : "false") + ")";
        return false;
    }
    if (colour_map_source != expected_colour_map_external) {
        error = std::string("terrain.layers.json colour_map_source mismatch (baked ") + (colour_map_source ? "true" : "false") + ", running profile asks " + (expected_colour_map_external ? "true" : "false") + ")";
        return false;
    }
    if (!(lhash == expected_layers_hash)) {
        error = "terrain.layers.json layers_hash mismatch against resolved layer table";
        return false;
    }
    if (expected_sources_hash != nullptr && !(shash == *expected_sources_hash)) {
        error = "terrain.layers.json sources_hash mismatch against layer source images";
        return false;
    }
    if (!colour_map_source && (colour_texels <= 0 || static_cast<std::uint32_t>(colour_texels) != expected_colour_texels)) {
        error = "terrain.layers.json colour_texels mismatch (baked " + std::to_string(colour_texels) + ", expected " + std::to_string(expected_colour_texels) + ")";
        return false;
    }
    const core::Sha256 expected_far_hash = core::sha256(far_bytes);
    if (!(fhash == expected_far_hash)) {
        error = "terrain.layers.json far_hash mismatch against terrain.jagefar";
        return false;
    }
    if (first_size <= 0 || size <= 0 || top_mip < 0) { error = "terrain.layers.json has invalid layer dimensions"; return false; }
    std::uint32_t exp_size = 0, exp_top = 0;
    compute_layer_size_and_top(static_cast<std::uint32_t>(first_size), expected_layer_size, expected_compression, exp_size, exp_top);
    if (static_cast<std::uint32_t>(size) != exp_size || static_cast<std::uint32_t>(top_mip) != exp_top) {
        error = "terrain.layers.json size/top_mip mismatch (baked " + std::to_string(size) + "/" + std::to_string(top_mip) + ", expected " + std::to_string(exp_size) + "/" + std::to_string(exp_top) + ")";
        return false;
    }
    const core::json::Value* jremap = doc.find("remap");
    const core::json::Value* jlayers = doc.find("layers");
    if (jremap == nullptr || jremap->type() != core::json::Type::Array || jremap->as_array().size() != 256 ||
        jlayers == nullptr || jlayers->type() != core::json::Type::Array || jlayers->as_array().empty()) {
        error = "terrain.layers.json has invalid remap or layers array";
        return false;
    }
    out.size = static_cast<std::uint32_t>(size);
    out.remap.resize(256, 0);
    out.layer_present.fill(0);
    for (std::size_t i = 0; i < 256; ++i) {
        const core::json::Value& rv = jremap->as_array()[i];
        if (rv.type() != core::json::Type::Int || rv.as_int() < 0 || rv.as_int() > 255) { error = "terrain.layers.json has invalid remap entry"; return false; }
        out.remap[i] = static_cast<std::uint8_t>(rv.as_int());
    }
    rhi::Format exp_albedo_fmt = rhi::Format::BC7Srgb;
    if (!resolve_albedo_format(expected_compression, expected_albedo_srgb, exp_albedo_fmt, error)) return false;
    std::uint32_t mask_size = 0, mask_top = 0;
    const bool heights = std::ranges::any_of(jlayers->as_array(), [](const core::json::Value& lv) {
        const core::json::Value* depth = lv.type() == core::json::Type::Object && lv.find("mask_key") != nullptr ? lv.find("depth") : nullptr;
        return depth != nullptr && depth->is_number() && depth->as_double() > 0;
    });
    compute_layer_size_and_top(static_cast<std::uint32_t>(first_size), mask_limit(expected_layer_size, heights), expected_compression, mask_size, mask_top);
    const rhi::Format exp_normal_fmt = expected_compression == LayerCompression::None ? rhi::Format::RGBA8Unorm : rhi::Format::BC5Unorm;
    for (const core::json::Value& lv : jlayers->as_array()) {
        if (lv.type() != core::json::Type::Object) { error = "terrain.layers.json layer entry is not an object"; return false; }
        const core::json::Value* wi = lv.find("world_index");
        const core::json::Value* ak = lv.find("albedo_key");
        const core::json::Value* meanv = lv.find("mean");
        if (wi == nullptr || wi->type() != core::json::Type::Int || wi->as_int() < 0 || wi->as_int() >= kCutQuad ||
            ak == nullptr || ak->type() != core::json::Type::String ||
            meanv == nullptr || meanv->type() != core::json::Type::Array || meanv->as_array().size() != 4) {
            error = "terrain.layers.json has malformed layer entry";
            return false;
        }
        out.layer_present[static_cast<std::size_t>(wi->as_int())] = 1;
        core::Sha256 akey;
        if (!parse_hex64(ak->as_string(), akey)) { error = "terrain.layers.json has invalid albedo_key"; return false; }
        std::vector<std::uint8_t> bytes;
        assets::TextureBlob ablob;
        if (!cache.read(akey, bytes) || !assets::deserialize_texture(bytes, ablob) || ablob.mips.empty() || ablob.width != out.size || ablob.height != out.size ||
            ablob.format != exp_albedo_fmt || ablob.srgb != expected_albedo_srgb) {
            error = "terrain.layers.json missing or corrupt derived albedo blob " + akey.hex();
            return false;
        }
        out.albedo.push_back(std::move(ablob));
        if (has_normals) {
            const core::json::Value* nk = lv.find("normal_key");
            core::Sha256 nkey;
            if (nk == nullptr || nk->type() != core::json::Type::String || !parse_hex64(nk->as_string(), nkey)) { error = "terrain.layers.json has invalid normal_key"; return false; }
            assets::TextureBlob nblob;
            if (!cache.read(nkey, bytes) || !assets::deserialize_texture(bytes, nblob) || nblob.mips.empty() || nblob.width != out.size || nblob.height != out.size || nblob.format != exp_normal_fmt) {
                error = "terrain.layers.json missing or corrupt derived normal blob " + nkey.hex();
                return false;
            }
            out.normal.push_back(std::move(nblob));
        }
        PrebakedTerrainLayerMeta meta;
        if (const core::json::Value* mk = lv.find("mask_key"); mk != nullptr && masks) {
            core::Sha256 mkey;
            const core::json::Value* mm = lv.find("mask_mean");
            if (mk->type() != core::json::Type::String || !parse_hex64(mk->as_string(), mkey) || mm == nullptr || mm->type() != core::json::Type::Array || mm->as_array().size() != 4) {
                error = "terrain.layers.json has an invalid mask_key or mask_mean";
                return false;
            }
            assets::TextureBlob mblob;
            if (!cache.read(mkey, bytes) || !assets::deserialize_texture(bytes, mblob) || mblob.mips.empty() || mblob.width != mask_size || mblob.height != mask_size ||
                mblob.format != detail::mask_format(expected_compression)) {
                error = "terrain.layers.json missing or corrupt derived mask blob " + mkey.hex();
                return false;
            }
            for (std::size_t c = 0; c < 4; ++c) {
                if (!mm->as_array()[c].is_number()) { error = "terrain.layers.json has non-numeric mask_mean"; return false; }
                meta.mask_mean[c] = static_cast<float>(mm->as_array()[c].as_double());
            }
            meta.has_mask = true;
            out.mask.push_back(std::move(mblob));
        }
        meta.world_index = static_cast<std::uint32_t>(wi->as_int());
        auto num = [&](const char* k, float fb) { const core::json::Value* v = lv.find(k); return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fb; };
        meta.tile_x = num("tile_x", 4.0f);
        meta.tile_z = num("tile_z", 4.0f);
        meta.smoothness = num("smoothness", 0.1f);
        meta.metallic = num("metallic", 0.0f);
        meta.depth = std::clamp(num("depth", 0.0f), 0.0f, kMaxLayerDepth);
        meta.level = std::min(num("level", -1.0f), 1.0f);
        meta.normal_scale = num("normal_scale", 1.0f);
        meta.mean_alpha = num("mean_alpha", 1.0f);
        if (const core::json::Value* so = lv.find("specular_off"); so != nullptr) {
            if (so->type() != core::json::Type::Bool) { error = "terrain.layers.json layer 'specular_off' must be a boolean"; return false; }
            meta.specular_off = so->as_bool();
        }
        if (const core::json::Value* st = lv.find("stochastic"); st != nullptr) {
            if (st->type() != core::json::Type::Bool) { error = "terrain.layers.json layer 'stochastic' must be a boolean"; return false; }
            meta.stochastic = st->as_bool();
        }
        for (std::size_t c = 0; c < 4; ++c) {
            if (!meanv->as_array()[c].is_number()) { error = "terrain.layers.json has non-numeric mean"; return false; }
            meta.mean[c] = static_cast<float>(meanv->as_array()[c].as_double());
        }
        out.layers.push_back(meta);
    }
    const rhi::Format exp_cmap_fmt = expected_colour_map_srgb ? rhi::Format::BC3Srgb : rhi::Format::RGBA8Unorm;
    std::vector<std::uint8_t> cbytes;
    if (!cache.read(cmap_key, cbytes) || !assets::deserialize_texture(cbytes, out.colour_map) || out.colour_map.mips.empty() ||
        out.colour_map.format != exp_cmap_fmt || out.colour_map.srgb != expected_colour_map_srgb) {
        error = "terrain.layers.json missing or corrupt derived colour map blob " + cmap_key.hex();
        return false;
    }
    out.albedo_srgb = albedo_srgb;
    out.colour_map_srgb = colour_map_srgb;
    out.colour_map_source = colour_map_source;
    if (const core::json::Value* sm = doc.find("surface_material"); sm != nullptr) {
        if (sm->type() != core::json::Type::String) { error = "terrain.layers.json surface_material must be a string"; return false; }
        out.surface_material = sm->as_string();
    }
    out.has_colour_map = true;
    out.valid = true;
    return true;
}

}  // namespace jage::terrain
