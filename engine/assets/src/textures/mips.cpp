// Mip chains (manual chapter 10); no floating-point contraction in this file, so the bytes match on arm64 and x86-64.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "jage_texture_keys.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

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

std::array<std::atomic<std::uint64_t>, 6> g_mip_builds{};
constinit thread_local MipBuildCause g_mip_cause = MipBuildCause::Other;

double srgb_decode(double v) noexcept { return v <= 0.04045 ? v / 12.92 : core::detmath::pow((v + 0.055) / 1.055, 2.4); }
double srgb_encode(double v) noexcept { return v <= 0.0031308 ? v * 12.92 : 1.055 * core::detmath::pow(v, 1.0 / 2.4) - 0.055; }

const std::array<float, 256>& srgb8_table() {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t{};
        for (std::size_t i = 0; i < 256; ++i) t[i] = static_cast<float>(srgb_decode(static_cast<double>(i) / 255.0));
        return t;
    }();
    return table;
}

// The working level: float RGBA, colour in linear light for sRGB images.
struct Level {
    std::uint32_t width = 0, height = 0;
    std::vector<float> px;
};

Level decode_level(const Image& img) {
    Level l;
    l.width = img.width; l.height = img.height;
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height * 4;
    l.px.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const bool colour = img.srgb && (i & 3u) != 3u;
        switch (img.format) {
            case PixelFormat::RGBA8: l.px[i] = colour ? srgb8_table()[img.pixels[i]] : static_cast<float>(img.pixels[i]) / 255.0f; break;
            case PixelFormat::RGBA16: {
                std::uint16_t v;
                std::memcpy(&v, img.pixels.data() + i * 2, 2);
                l.px[i] = colour ? static_cast<float>(srgb_decode(static_cast<double>(v) / 65535.0)) : static_cast<float>(v) / 65535.0f;
                break;
            }
            case PixelFormat::RGBA32F: {
                float v;
                std::memcpy(&v, img.pixels.data() + i * 4, 4);
                l.px[i] = colour ? static_cast<float>(srgb_decode(static_cast<double>(v))) : v;
                break;
            }
        }
    }
    return l;
}

// The stored image of a level; `fade` mixes colour towards 0.5 of the stored value.
Image encode_level(const Level& l, const Image& like, float fade) {
    Image img;
    img.width = l.width; img.height = l.height; img.format = like.format; img.srgb = like.srgb; img.channels = like.channels;
    const std::size_t n = l.px.size();
    img.pixels.resize(n * (like.format == PixelFormat::RGBA8 ? 1 : like.format == PixelFormat::RGBA16 ? 2 : 4));
    const float keep = 1.0f - fade, grey = 0.5f * fade;
    for (std::size_t i = 0; i < n; ++i) {
        const bool alpha = (i & 3u) == 3u;
        float v = l.px[i];
        if (like.format != PixelFormat::RGBA32F) v = std::clamp(v, 0.0f, 1.0f);
        if (like.srgb && !alpha) v = static_cast<float>(srgb_encode(static_cast<double>(std::max(v, 0.0f))));
        if (fade > 0.0f && !alpha) v = v * keep + grey;
        switch (like.format) {
            case PixelFormat::RGBA8: img.pixels[i] = jage::core::saturate_cast<std::uint8_t>(std::floor(v * 255.0f + 0.5f)); break;
            case PixelFormat::RGBA16: { const auto q = jage::core::saturate_cast<std::uint16_t>(std::floor(v * 65535.0f + 0.5f)); std::memcpy(img.pixels.data() + i * 2, &q, 2); break; }
            case PixelFormat::RGBA32F: std::memcpy(img.pixels.data() + i * 4, &v, 4); break;
        }
    }
    return img;
}

struct Tap { std::uint32_t index; float weight; };
using Taps = std::vector<std::vector<Tap>>;  // per destination texel, in source order

// the zeroth modified Bessel function of the first kind, its power series to double precision
double bessel_i0(double x) noexcept {
    double sum = 1.0, term = 1.0, k = 0.0;
    for (int i = 0; i < 64; ++i) {
        k += 2.0;
        term *= (x * x) / (k * k);
        sum += term;
        if (term <= sum * 1e-12) break;
    }
    return sum;
}

constexpr double kRadius = 3.0, kAlpha = 4.0;
constexpr double kPi = 3.141592653589793;

// the Kaiser-windowed sinc at x destination texels from the centre
double kaiser_sinc(double x) noexcept {
    const double t = x / kRadius;
    if (t * t >= 1.0) return 0.0;
    const double a = kPi * x;
    const double sinc = std::abs(a) < 1e-9 ? 1.0 : core::detmath::sin(a) / a;
    return sinc * bessel_i0(kAlpha * std::sqrt(1.0 - t * t)) / bessel_i0(kAlpha);
}

// the source index of a tap outside 0..n-1 per the wrap mode (GPU address modes: mirrors repeat the edge texel)
std::uint32_t edge_index(std::int64_t i, std::uint32_t n, TextureWrap wrap) noexcept {
    const std::int64_t len = n;
    switch (wrap) {
        case TextureWrap::Repeat: { std::int64_t m = i % len; if (m < 0) m += len; return static_cast<std::uint32_t>(m); }
        case TextureWrap::Mirror: { const std::int64_t period = 2 * len; std::int64_t m = i % period; if (m < 0) m += period; return static_cast<std::uint32_t>(m < len ? m : period - 1 - m); }
        case TextureWrap::MirrorOnce: { const std::int64_t m = i < 0 ? -1 - i : i; return static_cast<std::uint32_t>(std::min(m, len - 1)); }
        default: return static_cast<std::uint32_t>(std::clamp<std::int64_t>(i, 0, len - 1));
    }
}

Taps filter_taps(std::uint32_t src, std::uint32_t dst, TextureWrap wrap) {
    Taps taps(dst);
    const double scale = static_cast<double>(dst) / static_cast<double>(src), iscale = static_cast<double>(src) / static_cast<double>(dst);
    const double reach = kRadius * iscale;  // in source texels
    for (std::uint32_t i = 0; i < dst; ++i) {
        const double centre = (static_cast<double>(i) + 0.5) * iscale;
        const auto left = jage::core::saturate_cast<std::int64_t>(std::floor(centre - reach)), right = jage::core::saturate_cast<std::int64_t>(std::ceil(centre + reach));
        std::vector<std::pair<std::int64_t, double>> w;
        double total = 0.0;
        for (std::int64_t j = left; j <= right; ++j) {
            const double k = kaiser_sinc((static_cast<double>(j) + 0.5 - centre) * scale);
            if (k == 0.0) continue;
            w.emplace_back(j, k);
            total += k;
        }
        for (const auto& [j, k] : w) taps[i].push_back(Tap{edge_index(j, src, wrap), static_cast<float>(k / total)});
    }
    return taps;
}

Level filter(const Level& src, const Taps& tx, const Taps& ty) {
    const std::uint32_t nw = static_cast<std::uint32_t>(tx.size()), nh = static_cast<std::uint32_t>(ty.size());
    std::vector<float> tmp(static_cast<std::size_t>(nw) * src.height * 4, 0.0f);
    for (std::uint32_t y = 0; y < src.height; ++y)
        for (std::uint32_t x = 0; x < nw; ++x)
            for (std::size_t c = 0; c < 4; ++c) {
                float acc = 0.0f;
                for (const Tap& t : tx[x]) acc += t.weight * src.px[(static_cast<std::size_t>(y) * src.width + t.index) * 4 + c];
                tmp[(static_cast<std::size_t>(y) * nw + x) * 4 + c] = acc;
            }
    Level out;
    out.width = nw; out.height = nh;
    out.px.assign(static_cast<std::size_t>(nw) * nh * 4, 0.0f);
    for (std::uint32_t y = 0; y < nh; ++y)
        for (std::uint32_t x = 0; x < nw; ++x)
            for (std::size_t c = 0; c < 4; ++c) {
                float acc = 0.0f;
                for (const Tap& t : ty[y]) acc += t.weight * tmp[(static_cast<std::size_t>(t.index) * nw + x) * 4 + c];
                out.px[(static_cast<std::size_t>(y) * nw + x) * 4 + c] = acc;
            }
    return out;
}

// alpha below this filters colour unweighted (a premultiplied colour over a vanishing alpha is noise)
constexpr float kMinWeightedAlpha = 1.0f / 1024.0f;

Level next_level(const Level& src, const MipSettings& s, bool ldr) {
    const std::uint32_t nw = std::max(1u, src.width / 2), nh = std::max(1u, src.height / 2);
    const TextureWrap eu = s.border ? TextureWrap::Clamp : s.edge_u, ev = s.border ? TextureWrap::Clamp : s.edge_v;
    const Taps tx = filter_taps(src.width, nw, eu), ty = filter_taps(src.height, nh, ev);
    Level out = filter(src, tx, ty);
    if (s.alpha_transparency) {
        Level pre = src;
        for (std::size_t i = 0; i < pre.px.size(); i += 4) for (std::size_t c = 0; c < 3; ++c) pre.px[i + c] = src.px[i + c] * src.px[i + 3];
        const Level weighted = filter(pre, tx, ty);
        for (std::size_t i = 0; i < out.px.size(); i += 4) {
            const float a = weighted.px[i + 3];
            if (a > kMinWeightedAlpha) for (std::size_t c = 0; c < 3; ++c) out.px[i + c] = weighted.px[i + c] / a;
        }
    }
    if (ldr) for (float& v : out.px) v = std::clamp(v, 0.0f, 1.0f);
    return out;
}

// Replicate Border: outer rows and columns filtered from the outer ones above alone (clamped), columns written last.
void replicate_border(const Level& src, Level& dst, bool ldr) {
    const Taps tx = filter_taps(src.width, dst.width, TextureWrap::Clamp), ty = filter_taps(src.height, dst.height, TextureWrap::Clamp);
    const auto px = [](const Level& l, std::uint32_t x, std::uint32_t y, std::size_t c) { return l.px[(static_cast<std::size_t>(y) * l.width + x) * 4 + c]; };
    const auto put = [ldr](Level& l, std::uint32_t x, std::uint32_t y, std::size_t c, float v) { l.px[(static_cast<std::size_t>(y) * l.width + x) * 4 + c] = ldr ? std::clamp(v, 0.0f, 1.0f) : v; };
    const auto row = [&](std::uint32_t sy, std::uint32_t x, std::size_t c) { float acc = 0.0f; for (const Tap& t : tx[x]) acc += t.weight * px(src, t.index, sy, c); return acc; };
    const auto column = [&](std::uint32_t sx, std::uint32_t y, std::size_t c) { float acc = 0.0f; for (const Tap& t : ty[y]) acc += t.weight * px(src, sx, t.index, c); return acc; };
    const std::uint32_t bottom = src.height - 1, right = src.width - 1;
    for (std::uint32_t x = 0; x < dst.width; ++x)
        for (std::size_t c = 0; c < 4; ++c) {
            if (dst.height == 1) { put(dst, x, 0, c, 0.5f * row(0, x, c) + 0.5f * row(bottom, x, c)); continue; }
            put(dst, x, 0, c, row(0, x, c));
            put(dst, x, dst.height - 1, c, row(bottom, x, c));
        }
    for (std::uint32_t y = 0; y < dst.height; ++y)
        for (std::size_t c = 0; c < 4; ++c) {
            if (dst.width == 1) { put(dst, 0, y, c, 0.5f * column(0, y, c) + 0.5f * column(right, y, c)); continue; }
            put(dst, 0, y, c, column(0, y, c));
            put(dst, dst.width - 1, y, c, column(right, y, c));
        }
}

// texels whose value in the channel the alpha test reads, scaled and clamped to 1, is above the cutoff
std::uint64_t passing(const Level& l, std::size_t channel, float scale, float cutoff) noexcept {
    std::uint64_t n = 0;
    for (std::size_t i = channel; i < l.px.size(); i += 4) if (std::min(1.0f, l.px[i] * scale) > cutoff) ++n;
    return n;
}

// Castano's coverage scale: the threshold lies halfway between the target-th largest alpha and the next.
float coverage_scale(const Level& l, std::size_t channel, std::uint64_t pass0, std::uint64_t count0, float cutoff) {
    if (!(cutoff > 0.0f && cutoff < 1.0f)) return 1.0f;  // at 0 every positive alpha passes, at 1 none can
    const std::uint64_t n = static_cast<std::uint64_t>(l.width) * l.height;
    const std::uint64_t target = (2 * pass0 * n + count0) / (2 * count0);
    std::vector<float> a;
    a.reserve(static_cast<std::size_t>(n));
    for (std::size_t i = channel; i < l.px.size(); i += 4) a.push_back(l.px[i]);
    const auto kth = [&a](std::uint64_t k) {  // the (k + 1)-th largest alpha
        std::nth_element(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(k), a.end(), std::greater<float>());
        return a[static_cast<std::size_t>(k)];
    };
    if (target == 0) { const float top = kth(0); return top > cutoff ? cutoff / top : 1.0f; }
    const float above = kth(target - 1), below = target < n ? kth(target) : 0.0f;
    const float threshold = 0.5f * (above + below);
    return threshold > 0.0f ? cutoff / threshold : 1.0f;
}

void scale_channel(Level& l, std::size_t channel, float scale) noexcept {
    if (scale == 1.0f) return;
    for (std::size_t i = channel; i < l.px.size(); i += 4) l.px[i] = std::min(1.0f, l.px[i] * scale);
}

float fade_amount(std::uint32_t level, const MipSettings& s) noexcept {
    if (!s.fade_out || level < s.fade_start) return 0.0f;
    if (level >= s.fade_end) return 1.0f;
    return static_cast<float>(static_cast<double>(level - s.fade_start) / static_cast<double>(s.fade_end - s.fade_start));
}

void renormalise(Level& l) {
    for (std::size_t i = 0; i < l.px.size(); i += 4) {
        const float nx = l.px[i] * 2.0f - 1.0f, ny = l.px[i + 1] * 2.0f - 1.0f, nz = l.px[i + 2] * 2.0f - 1.0f;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-6f) { l.px[i] = nx / len * 0.5f + 0.5f; l.px[i + 1] = ny / len * 0.5f + 0.5f; l.px[i + 2] = nz / len * 0.5f + 0.5f; }
    }
}

// A texel's red, green and blue added as whole numbers; a float channel counts in steps of 1/4096.
std::int64_t brightness(const std::uint8_t* texel, PixelFormat format) noexcept {
    std::int64_t sum = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        if (format == PixelFormat::RGBA8) {
            sum += texel[c];
        } else if (format == PixelFormat::RGBA16) {
            std::uint16_t v;
            std::memcpy(&v, texel + 2 * c, sizeof v);
            sum += v;
        } else {
            float v;
            std::memcpy(&v, texel + 4 * c, sizeof v);
            sum += core::saturate_cast<std::int32_t>(static_cast<double>(v) * 4096.0);
        }
    }
    return sum;
}

// The next level of pixel art: of each four texels the most frequent one, so no colour appears that was not there.
Image pixel_level(const Image& from) {
    const std::size_t size = from.bytes_per_pixel();
    Image to;
    to.width = std::max(1u, from.width / 2);
    to.height = std::max(1u, from.height / 2);
    to.format = from.format;
    to.srgb = from.srgb;
    to.channels = from.channels;
    to.pixels.resize(std::size_t{to.width} * to.height * size);
    // the darker texel first, equal ones by their bytes: the choice never depends on a texel's place
    const auto darker = [&](const std::uint8_t* a, const std::uint8_t* b) {
        const std::int64_t x = brightness(a, from.format), y = brightness(b, from.format);
        return x != y ? x < y : std::memcmp(a, b, size) < 0;
    };
    const auto at = [&](std::uint32_t x, std::uint32_t y) { return from.pixels.data() + (std::size_t{y} * from.width + x) * size; };
    for (std::uint32_t y = 0; y < to.height; ++y) {
        const std::uint32_t y0 = std::min(2 * y, from.height - 1), y1 = std::min(2 * y + 1, from.height - 1);
        for (std::uint32_t x = 0; x < to.width; ++x) {
            const std::uint32_t x0 = std::min(2 * x, from.width - 1), x1 = std::min(2 * x + 1, from.width - 1);
            const std::uint8_t* const four[] = {at(x0, y0), at(x1, y0), at(x0, y1), at(x1, y1)};
            const std::uint8_t* best = nullptr;
            int most = 0;
            for (const std::uint8_t* one : four) {
                int same = 0;
                for (const std::uint8_t* other : four) same += std::memcmp(one, other, size) == 0 ? 1 : 0;
                if (same > most || (same == most && darker(one, best))) {
                    best = one;
                    most = same;
                }
            }
            std::memcpy(to.pixels.data() + (std::size_t{y} * to.width + x) * size, best, size);
        }
    }
    return to;
}

}  // namespace

double alpha_coverage(const Image& img, float cutoff, std::uint8_t channel) noexcept {
    if (img.width == 0 || img.height == 0) return 0.0;
    const Level l = decode_level(img);
    return static_cast<double>(passing(l, channel, 1.0f, cutoff)) / (static_cast<double>(img.width) * img.height);
}

MipBuildScope::MipBuildScope(MipBuildCause cause) noexcept : previous_(g_mip_cause) { g_mip_cause = cause; }
MipBuildScope::~MipBuildScope() noexcept { g_mip_cause = previous_; }

MipBuildStats mip_build_stats() noexcept {
    return {
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::AssetBind)].load(std::memory_order_relaxed),
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::Derivation)].load(std::memory_order_relaxed),
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::RuntimeTexture)].load(std::memory_order_relaxed),
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::Terrain)].load(std::memory_order_relaxed),
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::Water)].load(std::memory_order_relaxed),
        g_mip_builds[static_cast<std::size_t>(MipBuildCause::Other)].load(std::memory_order_relaxed),
    };
}

std::vector<Image> build_mips(const Image& base, TextureRole role, std::uint32_t max_size, const MipSettings& s) {
    std::vector<Image> mips;
    if (base.width == 0 || base.height == 0) return mips;
    g_mip_builds[static_cast<std::size_t>(g_mip_cause)].fetch_add(1, std::memory_order_relaxed);
    if (s.pixels) {  // every level holds texels of the one above: no filter and none of its options
        Image top = base;
        while (max_size != 0 && (top.width > max_size || top.height > max_size)) top = pixel_level(top);
        mips.push_back(std::move(top));
        while (s.enabled && (mips.back().width > 1 || mips.back().height > 1)) {
            mips.push_back(pixel_level(mips.back()));
            if (g_mip_cause == MipBuildCause::Derivation) note_derivation_work();
        }
        return mips;
    }
    const bool ldr = base.format != PixelFormat::RGBA32F;
    Level cur = decode_level(base);
    bool clamped = false;
    while (max_size != 0 && (cur.width > max_size || cur.height > max_size)) { cur = next_level(cur, s, ldr); clamped = true; }
    const bool normals = role == TextureRole::Normal && s.renormalize;
    if (clamped && normals) renormalise(cur);
    mips.push_back(clamped ? encode_level(cur, base, fade_amount(0, s)) : (fade_amount(0, s) > 0.0f ? encode_level(cur, base, fade_amount(0, s)) : base));
    if (!s.enabled) return mips;
    const std::uint64_t count0 = static_cast<std::uint64_t>(cur.width) * cur.height, pass0 = s.preserve_coverage ? passing(cur, s.coverage_channel, 1.0f, s.alpha_cutoff) : 0;
    for (std::uint32_t level = 1; cur.width > 1 || cur.height > 1; ++level) {
        Level next = next_level(cur, s, ldr);
        if (s.border) replicate_border(cur, next, ldr);
        if (normals) renormalise(next);
        if (s.preserve_coverage) {
            // the scaled channel is the output; the next level filters the unscaled one
            Level out = next;
            scale_channel(out, s.coverage_channel, coverage_scale(next, s.coverage_channel, pass0, count0, s.alpha_cutoff));
            mips.push_back(encode_level(out, base, fade_amount(level, s)));
        } else {
            mips.push_back(encode_level(next, base, fade_amount(level, s)));
        }
        cur = std::move(next);
        if (g_mip_cause == MipBuildCause::Derivation) note_derivation_work();  // only a cache derivation's chain is progress (manual 26)
    }
    return mips;
}

namespace { constexpr std::string_view kChannels = "rgba"; }

bool parse_mip_settings(const core::json::Value& v, MipSettings& out, std::string& error) {
    using core::json::Type;
    if (v.type() != Type::Object) return true;
    auto boolean = [&](const char* key, bool& field) {
        const core::json::Value* x = v.find(key);
        if (x == nullptr) return true;
        if (x->type() != Type::Bool) { error = std::string(key) + " must be true or false"; return false; }
        field = x->as_bool();
        return true;
    };
    auto level = [&](const char* key, std::uint32_t& field) {
        const core::json::Value* x = v.find(key);
        if (x == nullptr) return true;
        if (!texture_keys::whole_number(*x, 15, field)) { error = std::string(key) + " must be a mip level 0..15"; return false; }
        return true;
    };
    if (!boolean(texture_keys::mipmaps, out.enabled) || !boolean(texture_keys::mip_preserve_coverage, out.preserve_coverage) || !boolean(texture_keys::mip_border, out.border) || !boolean(texture_keys::mip_fade, out.fade_out) || !boolean(texture_keys::mip_renormalize, out.renormalize) || !boolean(texture_keys::alpha_is_transparency, out.alpha_transparency) || !boolean(texture_keys::mip_pixels, out.pixels)) return false;
    if (!level(texture_keys::mip_fade_start, out.fade_start) || !level(texture_keys::mip_fade_end, out.fade_end)) return false;
    // the filter's edges follow the sampler's wrap modes
    SamplerSettings edges;
    edges.wrap_u = out.edge_u; edges.wrap_v = out.edge_v;
    if (!parse_sampler_settings(v, edges, error)) return false;
    out.edge_u = edges.wrap_u; out.edge_v = edges.wrap_v;
    if (const core::json::Value* c = v.find(texture_keys::alpha_cutoff)) {
        if ((c->type() != Type::Double && c->type() != Type::Int) || c->as_double() < 0.0 || c->as_double() > 1.0) { error = "alpha_cutoff must be a number 0..1"; return false; }
        out.alpha_cutoff = static_cast<float>(c->as_double());
    }
    if (const core::json::Value* c = v.find(texture_keys::coverage_channel)) {
        const std::size_t channel = c->type() == Type::String && c->as_string().size() == 1 ? kChannels.find(c->as_string()[0]) : kChannels.npos;
        if (channel == kChannels.npos) { error = "coverage_channel must be r, g, b or a"; return false; }
        out.coverage_channel = static_cast<std::uint8_t>(channel);
    }
    if (out.fade_out && out.fade_end < out.fade_start) { error = "mip_fade_end must not be below mip_fade_start"; return false; }
    return true;
}

void write_mip_settings(const MipSettings& s, core::json::Object& o, bool include_defaults) {
    const MipSettings d;
    const std::string_view keys[] = {"mipmaps", "mip_preserve_coverage", "alpha_cutoff", "coverage_channel", "mip_border", "mip_fade", "mip_fade_start", "mip_fade_end", "mip_renormalize", "alpha_is_transparency", "mip_pixels"};
    std::erase_if(o, [&](const auto& kv) { return std::find(std::begin(keys), std::end(keys), kv.first) != std::end(keys); });
    if (include_defaults || s.enabled != d.enabled) o.emplace_back("mipmaps", core::json::Value(s.enabled));
    if (include_defaults || s.preserve_coverage != d.preserve_coverage) o.emplace_back("mip_preserve_coverage", core::json::Value(s.preserve_coverage));
    if (include_defaults || s.alpha_cutoff != d.alpha_cutoff) o.emplace_back("alpha_cutoff", core::json::Value(static_cast<double>(s.alpha_cutoff)));
    if (include_defaults || s.coverage_channel != d.coverage_channel) o.emplace_back("coverage_channel", core::json::Value(std::string(kChannels.substr(s.coverage_channel, 1))));
    if (include_defaults || s.border != d.border) o.emplace_back("mip_border", core::json::Value(s.border));
    if (include_defaults || s.fade_out != d.fade_out) o.emplace_back("mip_fade", core::json::Value(s.fade_out));
    if (include_defaults || s.fade_start != d.fade_start) o.emplace_back("mip_fade_start", core::json::Value(static_cast<std::int64_t>(s.fade_start)));
    if (include_defaults || s.fade_end != d.fade_end) o.emplace_back("mip_fade_end", core::json::Value(static_cast<std::int64_t>(s.fade_end)));
    if (include_defaults || s.renormalize != d.renormalize) o.emplace_back("mip_renormalize", core::json::Value(s.renormalize));
    if (include_defaults || s.alpha_transparency != d.alpha_transparency) o.emplace_back("alpha_is_transparency", core::json::Value(s.alpha_transparency));
    if (include_defaults || s.pixels != d.pixels) o.emplace_back("mip_pixels", core::json::Value(s.pixels));
}

}  // namespace jage::assets
