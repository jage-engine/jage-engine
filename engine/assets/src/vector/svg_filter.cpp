#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "svg_internal.hpp"

// Filter Effects 1 as raster operations on float premultiplied RGBA buffers; no fused multiply-adds, detmath for pow and trig.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets::svgx {
namespace {
namespace dm = core::detmath;

using Rect = PixelRect;
Rect intersect(const Rect& a, const Rect& b) { return Rect{std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)}; }
struct URect { double x0 = 0, y0 = 0, x1 = 0, y1 = 0; };  // user space

// ---- colour space conversion between sRGB and linearRGB of unpremultiplied components, by table with linear interpolation
constexpr int kLut = 65536;
struct Luts {
    std::vector<float> to_linear, to_srgb;
    Luts() : to_linear(kLut + 1), to_srgb(kLut + 1) {
        for (int i = 0; i <= kLut; ++i) {
            const double v = static_cast<double>(i) / kLut;
            to_linear[static_cast<std::size_t>(i)] = static_cast<float>(v <= 0.04045 ? v / 12.92 : dm::pow((v + 0.055) / 1.055, 2.4));
            to_srgb[static_cast<std::size_t>(i)] = static_cast<float>(v <= 0.0031308 ? v * 12.92 : 1.055 * dm::pow(v, 1.0 / 2.4) - 0.055);
        }
    }
};
const Luts& luts() { static const Luts l; return l; }
float lut_lookup(const std::vector<float>& t, float v) {
    if (!(v > 0)) return 0;
    if (v >= 1) return 1;
    const float f = v * static_cast<float>(kLut);
    const int i = static_cast<int>(f);
    const float fr = f - static_cast<float>(i);
    return t[static_cast<std::size_t>(i)] + (t[static_cast<std::size_t>(i) + 1] - t[static_cast<std::size_t>(i)]) * fr;
}

using Img = FloatImage;

void convert_space(Img& img, bool to_linear) {
    const Luts& l = luts();
    const std::vector<float>& t = to_linear ? l.to_linear : l.to_srgb;
    for (std::size_t i = 0; i + 3 < img.px.size(); i += 4) {
        const float a = img.px[i + 3];
        if (!(a > 0)) continue;
        for (int c = 0; c < 3; ++c) img.px[i + static_cast<std::size_t>(c)] = lut_lookup(t, img.px[i + static_cast<std::size_t>(c)] / a) * a;
    }
}

struct Run {
    const VecFilter& f;
    double m[6];     // user space to device pixels
    FilterLimits& limits;
    Rect region;     // the device pixels of the filter region (the buffers)
    URect region_user;
    std::uint64_t pixels = 0;

    bool charge_work(std::uint64_t units) {
        if (limits.work < units) { limits.work = 0; return false; }
        limits.work -= units;
        limits.filter_work += units;
        return true;
    }
    bool alloc(Img& img) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(pixels) * 16;
        if (limits.bytes < bytes) return false;
        limits.bytes -= bytes;
        img.r = region;
        img.px.assign(static_cast<std::size_t>(pixels) * 4, 0.0f);
        return true;
    }
    // temporary working memory (not an image): charged against the same byte budget while it lives
    bool charge_bytes(std::uint64_t bytes) {
        if (limits.bytes < bytes) return false;
        limits.bytes -= bytes;
        return true;
    }
    void refund_bytes(std::uint64_t bytes) { limits.bytes += bytes; }
    void release(Img& img) {
        if (img.px.empty()) return;
        limits.bytes += static_cast<std::uint64_t>(img.px.size()) * 4;
        std::vector<float>().swap(img.px);
    }
    [[nodiscard]] double scale_x() const { return std::sqrt(m[0] * m[0] + m[1] * m[1]); }
    [[nodiscard]] double scale_y() const { return std::sqrt(m[2] * m[2] + m[3] * m[3]); }
    // a user rectangle to the pixels it touches, outwards, inside the buffer rectangle
    [[nodiscard]] Rect pixel_rect(const URect& u) const {
        double xs[4] = {u.x0, u.x1, u.x0, u.x1}, ys[4] = {u.y0, u.y0, u.y1, u.y1};
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        for (int i = 0; i < 4; ++i) {
            const double dx = m[0] * xs[i] + m[2] * ys[i] + m[4], dy = m[1] * xs[i] + m[3] * ys[i] + m[5];
            minx = std::min(minx, dx); maxx = std::max(maxx, dx); miny = std::min(miny, dy); maxy = std::max(maxy, dy);
        }
        auto clampi = [](double v) { return static_cast<int>(std::clamp(v, -2e9, 2e9)); };
        Rect r{clampi(std::floor(minx + 1e-4)), clampi(std::floor(miny + 1e-4)), clampi(std::ceil(maxx - 1e-4)), clampi(std::ceil(maxy - 1e-4))};
        return intersect(r, region);
    }
};

// ---- the common pixel loops
void clip_to(Img& img, const Rect& keep) {  // transparent black outside `keep`
    const Rect all = img.r;
    for (int y = all.y0; y < all.y1; ++y) {
        const bool row_in = y >= keep.y0 && y < keep.y1;
        for (int x = all.x0; x < all.x1; ++x) {
            if (row_in && x >= keep.x0 && x < keep.x1) continue;
            float* p = img.at(x, y);
            p[0] = p[1] = p[2] = p[3] = 0;
        }
    }
}

// ---- Gaussian blur (Filter Effects 9.14)
double ext_index(int idx, int n, int mode, bool& valid) {  // the source index for idx under the edge mode
    valid = true;
    if (idx >= 0 && idx < n) return idx;
    if (mode == 1) return idx < 0 ? 0 : n - 1;
    if (mode == 2) { int k = idx % n; if (k < 0) k += n; return k; }
    valid = false;
    return 0;
}

// Blurs one line: `in` holds n_in samples (4 floats); outputs are positions [out_start, out_start + n_out), possibly outside.
void blur_line(const float* in, int n_in, int out_start, int n_out, double sigma, int mode, float* out) {
    auto sample = [&](int idx, int c) -> double {
        bool valid;
        const int k = static_cast<int>(ext_index(idx, n_in, mode, valid));
        return valid ? static_cast<double>(in[static_cast<std::size_t>(k) * 4 + static_cast<std::size_t>(c)]) : 0.0;
    };
    if (sigma < 2.0) {
        const int radius = std::max(1, jage::core::saturate_cast<int>(std::ceil(sigma * 3.0)));
        std::vector<double> w(static_cast<std::size_t>(radius) * 2 + 1);
        double sum = 0;
        for (int k = -radius; k <= radius; ++k) { const double v = dm::exp(-static_cast<double>(k * k) / (2.0 * sigma * sigma)); w[static_cast<std::size_t>(k + radius)] = v; sum += v; }
        for (double& v : w) v /= sum;
        for (int o = 0; o < n_out; ++o)
            for (int c = 0; c < 4; ++c) {
                double acc = 0;
                for (int k = -radius; k <= radius; ++k) acc += w[static_cast<std::size_t>(k + radius)] * sample(out_start + o + k, c);
                out[static_cast<std::size_t>(o) * 4 + static_cast<std::size_t>(c)] = static_cast<float>(acc);
            }
        return;
    }
    // three box blurs: window [i - lo, i + hi]
    const int d = jage::core::saturate_cast<int>(std::floor(sigma * 1.8799712059732503 + 0.5));
    int lo[3], hi[3];
    if (d % 2 == 1) { for (int p = 0; p < 3; ++p) lo[p] = hi[p] = (d - 1) / 2; }
    else { lo[0] = d / 2; hi[0] = d / 2 - 1; lo[1] = d / 2 - 1; hi[1] = d / 2; lo[2] = hi[2] = d / 2; }
    int size[3] = {d, d, d % 2 == 1 ? d : d + 1};
    const int reach_lo = lo[0] + lo[1] + lo[2], reach_hi = hi[0] + hi[1] + hi[2];
    const int n = n_out + reach_lo + reach_hi;
    std::vector<double> a(static_cast<std::size_t>(n) * 4), b(static_cast<std::size_t>(n) * 4), prefix(static_cast<std::size_t>(n + 1) * 4);
    for (int i = 0; i < n; ++i) for (int c = 0; c < 4; ++c) a[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(c)] = sample(out_start - reach_lo + i, c);
    for (int p = 0; p < 3; ++p) {
        for (int c = 0; c < 4; ++c) {
            prefix[static_cast<std::size_t>(c)] = 0;
            for (int i = 0; i < n; ++i) prefix[static_cast<std::size_t>(i + 1) * 4 + static_cast<std::size_t>(c)] = prefix[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(c)] + a[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(c)];
        }
        for (int i = 0; i < n; ++i) {
            const int from = std::max(0, i - lo[p]), to = std::min(n, i + hi[p] + 1);
            for (int c = 0; c < 4; ++c) b[static_cast<std::size_t>(i) * 4 + static_cast<std::size_t>(c)] = (prefix[static_cast<std::size_t>(to) * 4 + static_cast<std::size_t>(c)] - prefix[static_cast<std::size_t>(from) * 4 + static_cast<std::size_t>(c)]) / static_cast<double>(size[p]);
        }
        a.swap(b);
    }
    for (int o = 0; o < n_out; ++o) for (int c = 0; c < 4; ++c) out[static_cast<std::size_t>(o) * 4 + static_cast<std::size_t>(c)] = static_cast<float>(a[static_cast<std::size_t>(o + reach_lo) * 4 + static_cast<std::size_t>(c)]);
}

// One pass over all the lines of an axis (rows or columns); input samples run over `in_span`, outputs over `out_span`.
void blur_axis(const Img& src, Img& dst, bool horizontal, int line0, int line1, int in0, int in1, int out0, int out1, double sigma, int mode) {
    const int n_in = in1 - in0, n_out = out1 - out0;
    if (n_in <= 0 || n_out <= 0) return;
    std::vector<float> line(static_cast<std::size_t>(n_in) * 4), result(static_cast<std::size_t>(n_out) * 4);
    for (int l = line0; l < line1; ++l) {
        for (int i = 0; i < n_in; ++i) std::memcpy(&line[static_cast<std::size_t>(i) * 4], horizontal ? src.at(in0 + i, l) : src.at(l, in0 + i), 4 * sizeof(float));
        blur_line(line.data(), n_in, out0 - in0, n_out, sigma, mode, result.data());
        for (int i = 0; i < n_out; ++i) std::memcpy(horizontal ? dst.at(out0 + i, l) : dst.at(l, out0 + i), &result[static_cast<std::size_t>(i) * 4], 4 * sizeof(float));
    }
}


// ---- the primitives
void copy_pixel(float* d, const float* s) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3]; }

// The working memory of one blur pass over lines of n_in input and n_out output samples.
std::uint64_t blur_pass_bytes(int n_in, int n_out, double sigma) {
    const std::uint64_t d = jage::core::saturate_cast<std::uint64_t>(std::floor(std::min(sigma, kMaxBlurSigmaPx) * 1.8799712059732503 + 0.5)) + 2;
    const std::uint64_t n = static_cast<std::uint64_t>(std::max(n_out, 0)) + 3 * d;
    return (n * 4 * 3 + (n + 1) * 4) * sizeof(double) + (static_cast<std::uint64_t>(std::max(n_in, 0)) + static_cast<std::uint64_t>(std::max(n_out, 0))) * 4 * sizeof(float);
}

bool blur_image(Run& run, const Img& in, const Rect& in_rect, Img& out, const Rect& out_rect, double sxd, double syd, int mode) {
    sxd = std::min(sxd, kMaxBlurSigmaPx);
    syd = std::min(syd, kMaxBlurSigmaPx);
    if (in_rect.empty() || out_rect.empty()) return true;
    if (!(sxd > 0) && !(syd > 0)) {  // nothing to blur: the input, inside the output rectangle
        const Rect both = intersect(in_rect, out_rect);
        for (int y = both.y0; y < both.y1; ++y) for (int x = both.x0; x < both.x1; ++x) copy_pixel(out.at(x, y), in.at(x, y));
        return true;
    }
    // the passes run one after the other: the larger of their temporaries is what is live at a time
    std::uint64_t temp = 0;
    if (sxd > 0) temp = std::max(temp, blur_pass_bytes(in_rect.x1 - in_rect.x0, out_rect.x1 - out_rect.x0, sxd));
    if (syd > 0) temp = std::max(temp, blur_pass_bytes(in_rect.y1 - in_rect.y0, out_rect.y1 - out_rect.y0, syd));
    if (!run.charge_bytes(temp)) return false;
    bool ok = true;
    if (sxd > 0 && syd > 0) {
        Img tmp;
        if (!run.alloc(tmp)) ok = false;
        else {
            blur_axis(in, tmp, true, in_rect.y0, in_rect.y1, in_rect.x0, in_rect.x1, out_rect.x0, out_rect.x1, sxd, mode);
            blur_axis(tmp, out, false, out_rect.x0, out_rect.x1, in_rect.y0, in_rect.y1, out_rect.y0, out_rect.y1, syd, mode);
            run.release(tmp);
        }
    } else if (sxd > 0) {
        blur_axis(in, out, true, std::max(in_rect.y0, out_rect.y0), std::min(in_rect.y1, out_rect.y1), in_rect.x0, in_rect.x1, out_rect.x0, out_rect.x1, sxd, mode);
    } else {
        blur_axis(in, out, false, std::max(in_rect.x0, out_rect.x0), std::min(in_rect.x1, out_rect.x1), in_rect.y0, in_rect.y1, out_rect.y0, out_rect.y1, syd, mode);
    }
    run.refund_bytes(temp);
    return ok;
}

void offset_image(const Img& in, Img& out, const Rect& sub, int ox, int oy) {
    for (int y = sub.y0; y < sub.y1; ++y) {
        const int sy = y - oy;
        if (sy < in.r.y0 || sy >= in.r.y1) continue;
        for (int x = sub.x0; x < sub.x1; ++x) {
            const int sx = x - ox;
            if (sx < in.r.x0 || sx >= in.r.x1) continue;
            copy_pixel(out.at(x, y), in.at(sx, sy));
        }
    }
}

// ---- blending (Compositing and Blending 1, section 10 and 11)
double lum(const double c[3]) { return 0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2]; }
void clip_color(double c[3]) {
    const double l = lum(c), n = std::min({c[0], c[1], c[2]}), x = std::max({c[0], c[1], c[2]});
    if (n < 0) for (int i = 0; i < 3; ++i) c[i] = l + (c[i] - l) * l / (l - n);
    if (x > 1) for (int i = 0; i < 3; ++i) c[i] = l + (c[i] - l) * (1 - l) / (x - l);
}
void set_lum(const double c[3], double l, double out[3]) { const double d = l - lum(c); for (int i = 0; i < 3; ++i) out[i] = c[i] + d; clip_color(out); }
double sat(const double c[3]) { return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]}); }
void set_sat(const double c[3], double s, double out[3]) {
    int mx = 0, mn = 0;
    for (int i = 1; i < 3; ++i) { if (c[i] > c[mx]) mx = i; if (c[i] < c[mn]) mn = i; }
    int mid = 3 - mx - mn;
    if (mx == mn) { out[0] = out[1] = out[2] = 0; return; }  // all equal
    out[mid] = (c[mid] - c[mn]) * s / (c[mx] - c[mn]);
    out[mx] = s;
    out[mn] = 0;
}
double blend_channel(int mode, double cb, double cs) {
    switch (mode) {
        case 0: return cs;
        case 1: return cb * cs;
        case 2: return cb + cs - cb * cs;
        case 3: return blend_channel(8, cs, cb);  // overlay = hard-light with the roles swapped
        case 4: return std::min(cb, cs);
        case 5: return std::max(cb, cs);
        case 6: return cb == 0 ? 0 : cs >= 1 ? 1 : std::min(1.0, cb / (1 - cs));
        case 7: return cb >= 1 ? 1 : cs <= 0 ? 0 : 1 - std::min(1.0, (1 - cb) / cs);
        case 8: return cs <= 0.5 ? cb * 2 * cs : blend_channel(2, cb, 2 * cs - 1);
        case 9: {
            if (cs <= 0.5) return cb - (1 - 2 * cs) * cb * (1 - cb);
            const double d = cb <= 0.25 ? ((16 * cb - 12) * cb + 4) * cb : std::sqrt(cb);
            return cb + (2 * cs - 1) * (d - cb);
        }
        case 10: return std::fabs(cb - cs);
        case 11: return cb + cs - 2 * cb * cs;
        default: return cs;
    }
}
void blend_colors(int mode, const double cb[3], const double cs[3], double out[3]) {
    if (mode < 12) { for (int i = 0; i < 3; ++i) out[i] = blend_channel(mode, cb[i], cs[i]); return; }
    double t[3];
    switch (mode) {
        case 12: set_sat(cs, sat(cb), t); set_lum(t, lum(cb), out); return;   // hue
        case 13: set_sat(cb, sat(cs), t); set_lum(t, lum(cb), out); return;   // saturation
        case 14: set_lum(cs, lum(cb), out); return;                            // color
        default: set_lum(cb, lum(cs), out); return;                            // luminosity
    }
}

struct Result {
    Img img, conv;  // `conv` is `img` in the other colour space, made when a primitive needs it
    bool has_conv = false;
    bool linear = true;
    URect user;  // the primitive subregion in user space
    Rect px;     // and in device pixels
};

struct Chain {
    Run& run;
    const Img& source;
    std::vector<Result>& res;
    Img src_linear, src_alpha, zero;
    bool have_linear = false, have_alpha = false, have_zero = false;

    const Img* input(std::int32_t code, bool linear) {
        if (code == -1) {
            if (!linear) return &source;
            if (!have_linear) { if (!run.alloc(src_linear)) return nullptr; src_linear.px = source.px; convert_space(src_linear, true); have_linear = true; }
            return &src_linear;
        }
        if (code == -2) {
            if (!have_alpha) { if (!run.alloc(src_alpha)) return nullptr; for (std::size_t i = 3; i < source.px.size(); i += 4) src_alpha.px[i] = source.px[i]; have_alpha = true; }
            return &src_alpha;
        }
        if (code < 0 || static_cast<std::size_t>(code) >= res.size()) {
            if (!have_zero) { if (!run.alloc(zero)) return nullptr; have_zero = true; }
            return &zero;
        }
        Result& r = res[static_cast<std::size_t>(code)];
        if (r.linear == linear) return &r.img;
        if (!r.has_conv) { if (!run.alloc(r.conv)) return nullptr; r.conv.px = r.img.px; convert_space(r.conv, linear); r.has_conv = true; }
        return &r.conv;
    }
    // the colour space an input is stored in (the source and its alpha are sRGB; a result is in the space of its primitive)
    [[nodiscard]] bool own_space(std::int32_t code) const { return code >= 0 && static_cast<std::size_t>(code) < res.size() && res[static_cast<std::size_t>(code)].linear; }
    [[nodiscard]] URect input_user(std::int32_t code) const { return code >= 0 && static_cast<std::size_t>(code) < res.size() ? res[static_cast<std::size_t>(code)].user : run.region_user; }
    [[nodiscard]] Rect input_px(std::int32_t code) const { return code >= 0 && static_cast<std::size_t>(code) < res.size() ? res[static_cast<std::size_t>(code)].px : run.region; }
};

void composite_op(int op, const float* s, const float* b, float* o, const float k[4]) {
    const float as = s[3], ab = b[3];
    switch (op) {
        case 0: for (int c = 0; c < 4; ++c) o[c] = s[c] + b[c] * (1 - as); break;
        case 1: for (int c = 0; c < 4; ++c) o[c] = s[c] * ab; break;
        case 2: for (int c = 0; c < 4; ++c) o[c] = s[c] * (1 - ab); break;
        case 3: for (int c = 0; c < 3; ++c) o[c] = s[c] * ab + b[c] * (1 - as); o[3] = ab; break;
        case 4: for (int c = 0; c < 4; ++c) o[c] = s[c] * (1 - ab) + b[c] * (1 - as); break;
        case 5: for (int c = 0; c < 4; ++c) o[c] = std::min(1.0f, s[c] + b[c]); break;
        default: {
            for (int c = 0; c < 4; ++c) o[c] = std::clamp(k[0] * s[c] * b[c] + k[1] * s[c] + k[2] * b[c] + k[3], 0.0f, 1.0f);
            for (int c = 0; c < 3; ++c) o[c] = std::min(o[c], o[3]);  // premultiplied colour never exceeds alpha
            break;
        }
    }
    for (int c = 0; c < 3; ++c) o[c] = std::min(std::clamp(o[c], 0.0f, 1.0f), std::clamp(o[3], 0.0f, 1.0f));
    o[3] = std::clamp(o[3], 0.0f, 1.0f);
}

// ---- feTurbulence (Filter Effects 9.21, the reference code)
struct Turb {
    static constexpr int kB = 0x100, kBm = 0xff, kPerlinN = 0x1000;
    int selector[kB + kB + 2];
    double gradient[4][kB + kB + 2][2];
    struct Stitch { int w, h, wrap_x, wrap_y; };
    // the generator of 9.21 in 64 bit integers: the reference code uses `long`, which is 32 bits on some platforms; the values stay below 2^31
    static std::int64_t setup_seed(std::int64_t s) { if (s <= 0) s = -(s % (std::int64_t{2147483647} - 1)) + 1; if (s > std::int64_t{2147483647} - 1) s = std::int64_t{2147483647} - 1; return s; }
    static std::int64_t next(std::int64_t s) { std::int64_t r = 16807 * (s % 127773) - 2836 * (s / 127773); if (r <= 0) r += 2147483647; return r; }
    explicit Turb(std::int64_t seed) {
        seed = setup_seed(seed);
        int i = 0;
        for (int k = 0; k < 4; ++k) {
            for (i = 0; i < kB; ++i) {
                selector[i] = i;
                do {
                    for (int j = 0; j < 2; ++j) { seed = next(seed); gradient[k][i][j] = static_cast<double>((seed % (kB + kB)) - kB) / kB; }
                } while (gradient[k][i][0] == 0 && gradient[k][i][1] == 0);
                const double s = std::sqrt(gradient[k][i][0] * gradient[k][i][0] + gradient[k][i][1] * gradient[k][i][1]);
                if (s > 1) { --i; continue; }  // discard the current random vector and try again
                gradient[k][i][0] /= s;
                gradient[k][i][1] /= s;
            }
        }
        while (--i) {
            const int k = selector[i];
            seed = next(seed);
            const int j = static_cast<int>(seed % kB);
            selector[i] = selector[j];
            selector[j] = k;
        }
        for (i = 0; i < kB + 2; ++i) {
            selector[kB + i] = selector[i];
            for (int k = 0; k < 4; ++k) for (int j = 0; j < 2; ++j) gradient[k][kB + i][j] = gradient[k][i][j];
        }
    }
    double noise2(int ch, const double vec[2], const Stitch* st) const {
        auto s_curve = [](double t) { return t * t * (3.0 - 2.0 * t); };
        auto lattice = [](double v) { return std::isfinite(v) ? std::clamp(v, -1.0e9, 1.0e9) : 0.0; };  // the integer part must fit an int
        double t = lattice(vec[0]) + kPerlinN;
        int bx0 = static_cast<int>(t), bx1 = bx0 + 1;
        const double rx0 = t - static_cast<int>(t), rx1 = rx0 - 1.0;
        t = lattice(vec[1]) + kPerlinN;
        int by0 = static_cast<int>(t), by1 = by0 + 1;
        const double ry0 = t - static_cast<int>(t), ry1 = ry0 - 1.0;
        if (st != nullptr) {
            if (bx0 >= st->wrap_x) bx0 -= st->w;
            if (bx1 >= st->wrap_x) bx1 -= st->w;
            if (by0 >= st->wrap_y) by0 -= st->h;
            if (by1 >= st->wrap_y) by1 -= st->h;
        }
        bx0 &= kBm; bx1 &= kBm; by0 &= kBm; by1 &= kBm;
        const int i = selector[bx0], j = selector[bx1];
        const int b00 = selector[i + by0], b10 = selector[j + by0], b01 = selector[i + by1], b11 = selector[j + by1];
        const double sx = s_curve(rx0), sy = s_curve(ry0);
        const double* q = gradient[ch][b00];
        double u = rx0 * q[0] + ry0 * q[1];
        q = gradient[ch][b10];
        double v = rx1 * q[0] + ry0 * q[1];
        const double a = u + sx * (v - u);
        q = gradient[ch][b01]; u = rx0 * q[0] + ry1 * q[1];
        q = gradient[ch][b11]; v = rx1 * q[0] + ry1 * q[1];
        const double b = u + sx * (v - u);
        return a + sy * (b - a);
    }
    double turbulence(int ch, const double point[2], double fx, double fy, int octaves, bool fractal, bool stitch, double tx, double ty, double tw, double th) const {
        Stitch info{0, 0, 0, 0};
        const Stitch* pinfo = nullptr;
        if (stitch) {
            if (fx != 0.0) { const double lo = std::floor(tw * fx) / tw, hi = std::ceil(tw * fx) / tw; fx = (fx / lo < hi / fx) ? lo : hi; }
            if (fy != 0.0) { const double lo = std::floor(th * fy) / th, hi = std::ceil(th * fy) / th; fy = (fy / lo < hi / fy) ? lo : hi; }
            pinfo = &info;
            auto bounded = [](double v) { return std::isfinite(v) ? static_cast<int>(std::clamp(v, -1.0e8, 1.0e8)) : 0; };
            info.w = bounded(tw * fx + 0.5);
            info.wrap_x = bounded(tx * fx + kPerlinN + info.w);
            info.h = bounded(th * fy + 0.5);
            info.wrap_y = bounded(ty * fy + kPerlinN + info.h);
        }
        double sum = 0, ratio = 1;
        double vec[2] = {point[0] * fx, point[1] * fy};
        for (int o = 0; o < octaves; ++o) {
            const double n = noise2(ch, vec, pinfo);
            sum += (fractal ? n : std::fabs(n)) / ratio;
            vec[0] *= 2; vec[1] *= 2; ratio *= 2;
            if (pinfo != nullptr) {  // the stitch values double per octave: keep them inside int
                auto twice = [](int v) { return std::clamp(v, -(1 << 29), 1 << 29) * 2; };
                info.w = twice(info.w); info.wrap_x = twice(info.wrap_x) - kPerlinN; info.h = twice(info.h); info.wrap_y = twice(info.wrap_y) - kPerlinN;
            }
        }
        return sum;
    }
};


// feComponentTransfer (Filter Effects 9.7); `fn` holds the type, the count and the parameters.
float transfer(const float* fn, float c) {
    const int type = static_cast<int>(fn[0]);
    const int n = static_cast<int>(fn[1]);
    const float* p = fn + 2;
    switch (type) {
        case 1: {  // table
            if (n <= 0) return c;
            if (n == 1) return std::clamp(p[0], 0.0f, 1.0f);
            const int segs = n - 1;
            int k = jage::core::saturate_cast<int>(std::floor(c * static_cast<float>(segs)));
            k = std::clamp(k, 0, segs - 1);
            return std::clamp(p[k] + (c - static_cast<float>(k) / static_cast<float>(segs)) * static_cast<float>(segs) * (p[k + 1] - p[k]), 0.0f, 1.0f);
        }
        case 2: {  // discrete
            if (n <= 0) return c;
            int k = jage::core::saturate_cast<int>(std::floor(c * static_cast<float>(n)));
            k = std::clamp(k, 0, n - 1);
            return std::clamp(p[k], 0.0f, 1.0f);
        }
        case 3: return std::clamp(p[0] * c + p[1], 0.0f, 1.0f);
        case 4: return std::clamp(p[0] * static_cast<float>(dm::pow(static_cast<double>(c), static_cast<double>(p[1]))) + p[2], 0.0f, 1.0f);
        default: return c;
    }
}

}  // namespace

float srgb_to_linear(float v) { return lut_lookup(luts().to_linear, v); }

bool filter_region_pixels(const VecFilter& f, const double m[6], const PixelRect& canvas, PixelRect& out) {
    if (!(f.width > 0) || !(f.height > 0) || !std::isfinite(f.x) || !std::isfinite(f.y) || !std::isfinite(f.width) || !std::isfinite(f.height)) return false;
    const double xs[4] = {static_cast<double>(f.x), static_cast<double>(f.x) + static_cast<double>(f.width), static_cast<double>(f.x), static_cast<double>(f.x) + static_cast<double>(f.width)};
    const double ys[4] = {static_cast<double>(f.y), static_cast<double>(f.y), static_cast<double>(f.y) + static_cast<double>(f.height), static_cast<double>(f.y) + static_cast<double>(f.height)};
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    for (int i = 0; i < 4; ++i) {
        const double dx = m[0] * xs[i] + m[2] * ys[i] + m[4], dy = m[1] * xs[i] + m[3] * ys[i] + m[5];
        if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
        minx = std::min(minx, dx); maxx = std::max(maxx, dx); miny = std::min(miny, dy); maxy = std::max(maxy, dy);
    }
    auto clampi = [](double v) { return static_cast<int>(std::clamp(v, -2e9, 2e9)); };
    out = intersect(PixelRect{clampi(std::floor(minx + 1e-4)), clampi(std::floor(miny + 1e-4)), clampi(std::ceil(maxx - 1e-4)), clampi(std::ceil(maxy - 1e-4))}, canvas);
    return !out.empty() && static_cast<std::uint64_t>(out.x1 - out.x0) * static_cast<std::uint64_t>(out.y1 - out.y0) <= kMaxFilterRegionPixels;
}

// ---- feImage: the dimensions of a PNG or JPEG before anything is allocated for it
bool image_dimensions(const std::vector<std::uint8_t>& b, std::uint32_t& w, std::uint32_t& h) {
    if (b.size() >= 24 && b[0] == 137 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') {
        w = (static_cast<std::uint32_t>(b[16]) << 24) | (static_cast<std::uint32_t>(b[17]) << 16) | (static_cast<std::uint32_t>(b[18]) << 8) | b[19];
        h = (static_cast<std::uint32_t>(b[20]) << 24) | (static_cast<std::uint32_t>(b[21]) << 16) | (static_cast<std::uint32_t>(b[22]) << 8) | b[23];
        return true;
    }
    if (b.size() >= 4 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) {
        std::size_t pos = 2;
        while (pos + 9 < b.size()) {
            if (b[pos] != 0xFF) return false;
            const std::uint8_t marker = b[pos + 1];
            if (marker == 0xFF) { ++pos; continue; }  // fill byte
            const std::size_t len = (static_cast<std::size_t>(b[pos + 2]) << 8) | b[pos + 3];
            if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                h = (static_cast<std::uint32_t>(b[pos + 5]) << 8) | b[pos + 6];
                w = (static_cast<std::uint32_t>(b[pos + 7]) << 8) | b[pos + 8];
                return true;
            }
            pos += 2 + len;
        }
    }
    return false;
}
constexpr std::uint64_t kMaxImagePixels = std::uint64_t{1} << 24;  // an feImage picture of more pixels is not decoded

// The picture as premultiplied sRGB floats; false when it is not a PNG or JPEG, is too large or does not decode.
bool decode_picture(const std::vector<std::uint8_t>& bytes, std::uint32_t& w, std::uint32_t& h, std::vector<float>& px) {
    if (!image_dimensions(bytes, w, h) || w == 0 || h == 0 || static_cast<std::uint64_t>(w) * h > kMaxImagePixels) return false;
    Image img;
    std::string error;
    if (!decode_image(bytes, img, error) || img.width != w || img.height != h || img.pixels.empty()) return false;
    if (img.format != PixelFormat::RGBA8 && img.format != PixelFormat::RGBA16) return false;
    const std::size_t n = static_cast<std::size_t>(w) * h;
    px.assign(n * 4, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        float c[4];
        for (int k = 0; k < 4; ++k) {
            if (img.format == PixelFormat::RGBA8) c[k] = static_cast<float>(img.pixels[i * 4 + static_cast<std::size_t>(k)]) / 255.0f;
            else { const std::size_t o = (i * 4 + static_cast<std::size_t>(k)) * 2; c[k] = static_cast<float>((img.pixels[o] << 8) | img.pixels[o + 1]) / 65535.0f; }
        }
        px[i * 4] = c[0] * c[3]; px[i * 4 + 1] = c[1] * c[3]; px[i * 4 + 2] = c[2] * c[3]; px[i * 4 + 3] = c[3];
    }
    return true;
}

bool apply_filter(const VecFilter& f, const double m[6], const FloatImage& source, FloatImage& out, FilterLimits& limits, FilterHost* host) {
    const std::size_t count = f.primitives.size();
    if (count == 0 || count > kMaxFilterPrimitives || source.r.empty()) return false;
    Run run{f, {m[0], m[1], m[2], m[3], m[4], m[5]}, limits, source.r, URect{static_cast<double>(f.x), static_cast<double>(f.y), static_cast<double>(f.x) + static_cast<double>(f.width), static_cast<double>(f.y) + static_cast<double>(f.height)}, static_cast<std::uint64_t>(source.w()) * static_cast<std::uint64_t>(source.h())};
    std::vector<Result> res(count);
    Chain chain{run, source, res, Img{}, Img{}, Img{}, false, false, false};
    std::vector<int> last_use(count, -1);
    for (std::size_t k = 0; k < count; ++k) for (const std::int32_t in : f.primitives[k].inputs) if (in >= 0 && static_cast<std::size_t>(in) < k) last_use[static_cast<std::size_t>(in)] = static_cast<int>(k);
    bool ok = true;
    const std::uint64_t px = run.pixels;
    const double sx = run.scale_x(), sy = run.scale_y();
    for (std::size_t k = 0; k < count && ok; ++k) {
        const VecFilterPrimitive& p = f.primitives[k];
        auto in_code = [&](std::size_t i) -> std::int32_t { return i < p.inputs.size() ? p.inputs[i] : -1; };
        // the subregion: the union of the subregions of the inputs, or the filter region, with the given edges on top
        URect sub = run.region_user;
        bool standard = p.inputs.empty() || p.op == VecFilterOp::Tile;
        for (const std::int32_t in : p.inputs) if (in < 0) standard = true;
        if (!standard) {
            sub = chain.input_user(p.inputs[0]);
            for (std::size_t i = 1; i < p.inputs.size(); ++i) { const URect u = chain.input_user(p.inputs[i]); sub.x0 = std::min(sub.x0, u.x0); sub.y0 = std::min(sub.y0, u.y0); sub.x1 = std::max(sub.x1, u.x1); sub.y1 = std::max(sub.y1, u.y1); }
        }
        {
            double x = sub.x0, y = sub.y0, w = sub.x1 - sub.x0, h = sub.y1 - sub.y0;
            if ((p.set & 1) != 0) x = static_cast<double>(p.x);
            if ((p.set & 2) != 0) y = static_cast<double>(p.y);
            if ((p.set & 4) != 0) w = static_cast<double>(p.width);
            if ((p.set & 8) != 0) h = static_cast<double>(p.height);
            sub = URect{x, y, x + w, y + h};
        }
        const bool disabled = !(sub.x1 > sub.x0) || !(sub.y1 > sub.y0) || !std::isfinite(sub.x0) || !std::isfinite(sub.y0) || !std::isfinite(sub.x1) || !std::isfinite(sub.y1);
        Result& r = res[k];
        r.linear = p.op == VecFilterOp::Image ? false : p.linear_rgb;
        r.user = sub;
        r.px = disabled ? Rect{} : run.pixel_rect(sub);
        if (!run.alloc(r.img)) { ok = false; break; }
        if (!disabled && !r.px.empty()) {
            const Rect sr = r.px;
            Img& o = r.img;
            auto cost = [&](std::uint64_t units) { return run.charge_work(px * units + 1); };
            switch (p.op) {
                case VecFilterOp::Blur: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr) { ok = false; break; }
                    const float bx = p.v.size() > 0 ? p.v[0] : 0.0f, by = p.v.size() > 1 ? p.v[1] : 0.0f;
                    const double sxd = bx > 0 ? static_cast<double>(bx) * sx : 0.0, syd = by > 0 ? static_cast<double>(by) * sy : 0.0;
                    const int taps = static_cast<int>(std::min(std::max(sxd, syd) * 6.0 + 3.0, 64.0));
                    if (!cost(static_cast<std::uint64_t>(taps) * 2 + 8) || !blur_image(run, *in, chain.input_px(in_code(0)), o, sr, sxd, syd, p.mode)) ok = false;
                    break;
                }
                case VecFilterOp::Offset: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || !cost(2)) { ok = false; break; }
                    const double dx = p.v.size() > 0 ? static_cast<double>(p.v[0]) : 0.0, dy = p.v.size() > 1 ? static_cast<double>(p.v[1]) : 0.0;
                    auto round_clamped = [](double v) { return static_cast<int>(std::clamp(std::floor(v + 0.5), -1e7, 1e7)); };
                    offset_image(*in, o, sr, round_clamped(run.m[0] * dx + run.m[2] * dy), round_clamped(run.m[1] * dx + run.m[3] * dy));
                    break;
                }
                case VecFilterOp::Flood: {
                    if (!cost(1)) { ok = false; break; }
                    float c[4] = {static_cast<float>(p.rgba >> 24) / 255.0f, static_cast<float>((p.rgba >> 16) & 255) / 255.0f, static_cast<float>((p.rgba >> 8) & 255) / 255.0f, static_cast<float>(p.rgba & 255) / 255.0f};
                    if (p.linear_rgb) for (int i = 0; i < 3; ++i) c[i] = lut_lookup(luts().to_linear, c[i]);
                    for (int i = 0; i < 3; ++i) c[i] *= c[3];
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) copy_pixel(o.at(x, y), c);
                    break;
                }
                case VecFilterOp::Composite: {
                    const Img* a = chain.input(in_code(0), p.linear_rgb);
                    const Img* b = chain.input(in_code(1), p.linear_rgb);
                    if (a == nullptr || b == nullptr || !cost(3)) { ok = false; break; }
                    float kk[4] = {0, 0, 0, 0};
                    for (std::size_t i = 0; i < 4 && i < p.v.size(); ++i) kk[i] = p.v[i];
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) composite_op(p.mode, a->at(x, y), b->at(x, y), o.at(x, y), kk);
                    break;
                }
                case VecFilterOp::Merge: {
                    if (!cost(2 * p.inputs.size() + 1)) { ok = false; break; }
                    for (std::size_t i = 0; i < p.inputs.size() && ok; ++i) {
                        const Img* a = chain.input(p.inputs[i], p.linear_rgb);
                        if (a == nullptr) { ok = false; break; }
                        for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                            const float* s = a->at(x, y);
                            float* d = o.at(x, y);
                            for (int c = 0; c < 4; ++c) d[c] = s[c] + d[c] * (1 - s[3]);
                        }
                    }
                    break;
                }
                case VecFilterOp::ColorMatrix: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || !cost(4)) { ok = false; break; }
                    float mat[20] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
                    if (p.mode == 0) { for (std::size_t i = 0; i < 20 && i < p.v.size(); ++i) mat[i] = p.v[i]; }
                    else if (p.mode == 1) {
                        const float s = p.v.empty() ? 1.0f : p.v[0];
                        const float t[12] = {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s, 0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0, 0};
                        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) mat[i * 5 + j] = t[i * 3 + j];
                    } else if (p.mode == 2) {
                        const double ang = (p.v.empty() ? 0.0 : static_cast<double>(p.v[0])) * 3.14159265358979323846 / 180.0;
                        const float c = static_cast<float>(dm::cos(ang)), s = static_cast<float>(dm::sin(ang));
                        const float t[9] = {0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f,
                                            0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f,
                                            0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f};
                        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) mat[i * 5 + j] = t[i * 3 + j];
                    } else {
                        for (int i = 0; i < 20; ++i) mat[i] = 0;
                        mat[15] = 0.2126f; mat[16] = 0.7152f; mat[17] = 0.0722f;
                    }
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const float* s = in->at(x, y);
                        float* d = o.at(x, y);
                        const float a = s[3];
                        const float cin[4] = {a > 0 ? s[0] / a : 0.0f, a > 0 ? s[1] / a : 0.0f, a > 0 ? s[2] / a : 0.0f, a};
                        float res4[4];
                        for (int i = 0; i < 4; ++i) res4[i] = std::clamp(mat[i * 5] * cin[0] + mat[i * 5 + 1] * cin[1] + mat[i * 5 + 2] * cin[2] + mat[i * 5 + 3] * cin[3] + mat[i * 5 + 4], 0.0f, 1.0f);
                        d[0] = res4[0] * res4[3]; d[1] = res4[1] * res4[3]; d[2] = res4[2] * res4[3]; d[3] = res4[3];
                    }
                    break;
                }
                case VecFilterOp::Blend: {
                    const Img* a = chain.input(in_code(0), p.linear_rgb);
                    const Img* b = chain.input(in_code(1), p.linear_rgb);
                    if (a == nullptr || b == nullptr || !cost(8)) { ok = false; break; }
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const float* s = a->at(x, y);
                        const float* bk = b->at(x, y);
                        float* d = o.at(x, y);
                        const double as = static_cast<double>(s[3]), ab = static_cast<double>(bk[3]);
                        double cs[3] = {0, 0, 0}, cb[3] = {0, 0, 0};
                        for (int c = 0; c < 3; ++c) { if (as > 0) cs[c] = static_cast<double>(s[c]) / as; if (ab > 0) cb[c] = static_cast<double>(bk[c]) / ab; }
                        double bl[3];
                        blend_colors(p.mode, cb, cs, bl);
                        for (int c = 0; c < 3; ++c) d[c] = static_cast<float>(std::clamp((1 - ab) * static_cast<double>(s[c]) + (1 - as) * static_cast<double>(bk[c]) + as * ab * bl[c], 0.0, 1.0));
                        d[3] = static_cast<float>(as + ab - as * ab);
                    }
                    break;
                }
                case VecFilterOp::DropShadow: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || !cost(24)) { ok = false; break; }
                    Img alpha, blurred;
                    if (!run.alloc(alpha)) { ok = false; break; }
                    if (!run.alloc(blurred)) { run.release(alpha); ok = false; break; }
                    for (std::size_t i = 3; i < in->px.size(); i += 4) alpha.px[i] = in->px[i];
                    const double bx = p.v.size() > 0 && p.v[0] > 0 ? static_cast<double>(p.v[0]) * sx : 0.0, by = p.v.size() > 1 && p.v[1] > 0 ? static_cast<double>(p.v[1]) * sy : 0.0;
                    const double dx = p.v.size() > 2 ? static_cast<double>(p.v[2]) : 0.0, dy = p.v.size() > 3 ? static_cast<double>(p.v[3]) : 0.0;
                    if (!blur_image(run, alpha, chain.input_px(in_code(0)), blurred, sr, bx, by, 0)) { run.release(alpha); run.release(blurred); ok = false; break; }
                    // the offset blurred alpha reuses `alpha` (cleared) as its target
                    std::fill(alpha.px.begin(), alpha.px.end(), 0.0f);
                    auto round_clamped = [](double v) { return static_cast<int>(std::clamp(std::floor(v + 0.5), -1e7, 1e7)); };
                    offset_image(blurred, alpha, sr, round_clamped(run.m[0] * dx + run.m[2] * dy), round_clamped(run.m[1] * dx + run.m[3] * dy));
                    float c[4] = {static_cast<float>(p.rgba >> 24) / 255.0f, static_cast<float>((p.rgba >> 16) & 255) / 255.0f, static_cast<float>((p.rgba >> 8) & 255) / 255.0f, static_cast<float>(p.rgba & 255) / 255.0f};
                    if (p.linear_rgb) for (int i = 0; i < 3; ++i) c[i] = lut_lookup(luts().to_linear, c[i]);
                    for (int i = 0; i < 3; ++i) c[i] *= c[3];
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const float sa = alpha.at(x, y)[3];
                        const float* s = in->at(x, y);
                        float* d = o.at(x, y);
                        float shadow[4];
                        for (int i = 0; i < 4; ++i) shadow[i] = c[i] * sa;
                        for (int i = 0; i < 4; ++i) d[i] = s[i] + shadow[i] * (1 - s[3]);
                    }
                    run.release(alpha);
                    run.release(blurred);
                    break;
                }
                case VecFilterOp::ComponentTransfer: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || !cost(5)) { ok = false; break; }
                    const float* fns[4] = {nullptr, nullptr, nullptr, nullptr};
                    std::size_t at = 0;
                    for (int c = 0; c < 4; ++c) {
                        if (at + 2 > p.v.size()) break;
                        fns[c] = &p.v[at];
                        const int n = static_cast<int>(p.v[at + 1]);
                        const int type = static_cast<int>(p.v[at]);
                        at += 2 + static_cast<std::size_t>(type == 1 || type == 2 ? n : type == 3 ? 2 : type == 4 ? 3 : 0);
                    }
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const float* s = in->at(x, y);
                        float* d = o.at(x, y);
                        const float a = s[3];
                        float cc[4] = {a > 0 ? s[0] / a : 0.0f, a > 0 ? s[1] / a : 0.0f, a > 0 ? s[2] / a : 0.0f, a};
                        for (int c = 0; c < 4; ++c) if (fns[c] != nullptr) cc[c] = transfer(fns[c], cc[c]);
                        d[0] = cc[0] * cc[3]; d[1] = cc[1] * cc[3]; d[2] = cc[2] * cc[3]; d[3] = cc[3];
                    }
                    break;
                }
                case VecFilterOp::Morphology: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr) { ok = false; break; }
                    const double rxu = p.v.size() > 0 ? static_cast<double>(p.v[0]) : 0.0, ryu = p.v.size() > 1 ? static_cast<double>(p.v[1]) : 0.0;
                    if (!(rxu > 0) && !(ryu > 0)) { for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) copy_pixel(o.at(x, y), in->at(x, y)); break; }
                    const int rx = rxu > 0 ? static_cast<int>(std::min(256.0, std::floor(rxu * sx + 0.5))) : 0, ry = ryu > 0 ? static_cast<int>(std::min(256.0, std::floor(ryu * sy + 0.5))) : 0;
                    if (!cost(static_cast<std::uint64_t>(2 * rx + 2 * ry + 4))) { ok = false; break; }
                    const bool dilate = p.mode == 1;
                    Img tmp;
                    if (!run.alloc(tmp)) { ok = false; break; }
                    const Rect ir = chain.input_px(in_code(0));
                    // a rectangular window is separable: along x into tmp, then along y; outside the input subregion is transparent black
                    for (int y = ir.y0; y < ir.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        float acc[4] = {dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f};
                        for (int dx = -rx; dx <= rx; ++dx) {
                            const int xx = x + dx;
                            const bool inside = xx >= ir.x0 && xx < ir.x1 && y >= ir.y0 && y < ir.y1;
                            const float* s = inside ? in->at(xx, y) : nullptr;
                            for (int c = 0; c < 4; ++c) { const float v = s != nullptr ? s[c] : 0.0f; acc[c] = dilate ? std::max(acc[c], v) : std::min(acc[c], v); }
                        }
                        copy_pixel(tmp.at(x, y), acc);
                    }
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        float acc[4] = {dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f, dilate ? 0.0f : 1.0f};
                        for (int dy = -ry; dy <= ry; ++dy) {
                            const int yy = y + dy;
                            const bool inside = yy >= ir.y0 && yy < ir.y1;
                            for (int c = 0; c < 4; ++c) { const float v = inside ? tmp.at(x, yy)[c] : 0.0f; acc[c] = dilate ? std::max(acc[c], v) : std::min(acc[c], v); }
                        }
                        copy_pixel(o.at(x, y), acc);
                    }
                    run.release(tmp);
                    break;
                }
                case VecFilterOp::Tile: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || !cost(2)) { ok = false; break; }
                    const Rect ir = chain.input_px(in_code(0));
                    const int tw = ir.x1 - ir.x0, th = ir.y1 - ir.y0;
                    if (tw <= 0 || th <= 0) break;
                    for (int y = sr.y0; y < sr.y1; ++y) {
                        int sy2 = (y - ir.y0) % th; if (sy2 < 0) sy2 += th;
                        for (int x = sr.x0; x < sr.x1; ++x) {
                            int sx2 = (x - ir.x0) % tw; if (sx2 < 0) sx2 += tw;
                            copy_pixel(o.at(x, y), in->at(ir.x0 + sx2, ir.y0 + sy2));
                        }
                    }
                    break;
                }
                case VecFilterOp::ConvolveMatrix: {
                    const Img* in = chain.input(in_code(0), p.linear_rgb);
                    if (in == nullptr || p.v.size() < 7) { ok = false; break; }
                    const int ox = static_cast<int>(p.v[0]), oy = static_cast<int>(p.v[1]);
                    if (ox <= 0 || oy <= 0 || p.v.size() < 7 + static_cast<std::size_t>(ox) * static_cast<std::size_t>(oy)) break;
                    if (!cost(static_cast<std::uint64_t>(ox) * static_cast<std::uint64_t>(oy) * 2 + 4)) { ok = false; break; }
                    const float divisor = p.v[2], bias = p.v[3];
                    const int tx = static_cast<int>(p.v[4]), ty = static_cast<int>(p.v[5]);
                    const bool keep_alpha = p.v[6] != 0;
                    const float* kernel = &p.v[7];
                    const Rect ir = chain.input_px(in_code(0));
                    const int iw = ir.x1 - ir.x0, ih = ir.y1 - ir.y0;
                    auto fetch = [&](int x, int y, float* out4) {
                        bool inside = x >= ir.x0 && x < ir.x1 && y >= ir.y0 && y < ir.y1;
                        if (!inside) {
                            if (p.mode == 1) { x = std::clamp(x, ir.x0, ir.x1 - 1); y = std::clamp(y, ir.y0, ir.y1 - 1); inside = true; }
                            else if (p.mode == 2) { int a2 = (x - ir.x0) % iw; if (a2 < 0) a2 += iw; int b2 = (y - ir.y0) % ih; if (b2 < 0) b2 += ih; x = ir.x0 + a2; y = ir.y0 + b2; inside = true; }
                        }
                        if (!inside) { out4[0] = out4[1] = out4[2] = out4[3] = 0; return; }
                        const float* s = in->at(x, y);
                        if (keep_alpha) { const float a = s[3]; out4[0] = a > 0 ? s[0] / a : 0.0f; out4[1] = a > 0 ? s[1] / a : 0.0f; out4[2] = a > 0 ? s[2] / a : 0.0f; out4[3] = a; }
                        else copy_pixel(out4, s);
                    };
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        double acc[4] = {0, 0, 0, 0};
                        for (int i = 0; i < oy; ++i) for (int j = 0; j < ox; ++j) {
                            float t[4];
                            fetch(x - tx + j, y - ty + i, t);
                            const double kv = static_cast<double>(kernel[(oy - i - 1) * ox + (ox - j - 1)]);
                            for (int c = 0; c < 4; ++c) acc[c] += static_cast<double>(t[c]) * kv;
                        }
                        float center[4];
                        fetch(x, y, center);
                        float* d = o.at(x, y);
                        const double div = divisor == 0 ? 1.0 : static_cast<double>(divisor);
                        float res4[4];
                        for (int c = 0; c < 4; ++c) res4[c] = static_cast<float>(std::clamp(acc[c] / div + static_cast<double>(bias) * static_cast<double>(center[3]), 0.0, 1.0));
                        if (keep_alpha) { d[3] = center[3]; for (int c = 0; c < 3; ++c) d[c] = res4[c] * center[3]; }
                        else { d[3] = res4[3]; for (int c = 0; c < 3; ++c) d[c] = std::min(res4[c], res4[3]); }
                    }
                    break;
                }
                case VecFilterOp::DisplacementMap: {
                    // FE1 9.x: color-interpolation-filters applies to `in2` (the map) only; `in` keeps its own space and so does the result
                    const bool own = chain.own_space(in_code(0));
                    const Img* in = chain.input(in_code(0), own);
                    const Img* map = chain.input(in_code(1), p.linear_rgb);
                    if (in == nullptr || map == nullptr || !cost(6)) { ok = false; break; }
                    r.linear = own;
                    const double scale = (p.v.empty() ? 0.0 : static_cast<double>(p.v[0])) * (sx + sy) / 2.0;
                    const int xc = p.mode & 3, yc = (p.mode >> 2) & 3;
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const float* mp = map->at(x, y);
                        const float a = mp[3];
                        auto comp = [&](int c) { return c == 3 ? a : (a > 0 ? mp[c] / a : 0.0f); };
                        const double px2 = static_cast<double>(x) + scale * (static_cast<double>(comp(xc)) - 0.5), py2 = static_cast<double>(y) + scale * (static_cast<double>(comp(yc)) - 0.5);
                        const int sx2 = static_cast<int>(std::clamp(std::floor(px2 + 0.5), -1e7, 1e7)), sy2 = static_cast<int>(std::clamp(std::floor(py2 + 0.5), -1e7, 1e7));
                        if (sx2 < in->r.x0 || sx2 >= in->r.x1 || sy2 < in->r.y0 || sy2 >= in->r.y1) continue;
                        copy_pixel(o.at(x, y), in->at(sx2, sy2));
                    }
                    break;
                }
                case VecFilterOp::DiffuseLighting:
                case VecFilterOp::SpecularLighting: {
                    // Filter Effects 1 9.10 and 9.19: the input alpha is the height map I; the normal comes from the Sobel kernels.
                    const bool diffuse = p.op == VecFilterOp::DiffuseLighting;
                    const Img* in = chain.input(in_code(0), chain.own_space(in_code(0)));
                    if (in == nullptr || !cost(80)) { ok = false; break; }
                    const Rect ir = chain.input_px(in_code(0));
                    const double ss = static_cast<double>(p.v[0]), kconst = static_cast<double>(p.v[1]), sexp = static_cast<double>(p.v[2]);
                    // kernelUnitLength is in the filter units; the step between the samples is that many device pixels (one by default)
                    const double dxs = p.v[3] > 0 ? std::clamp(static_cast<double>(p.v[3]) * sx, 1.0 / 64, 64.0) : 1.0;
                    const double dys = p.v[4] > 0 ? std::clamp(static_cast<double>(p.v[4]) * sy, 1.0 / 64, 64.0) : 1.0;
                    const int type = static_cast<int>(p.v[5]);
                    auto dev = [&](double ux, double uy, double& dx2, double& dy2) { dx2 = run.m[0] * ux + run.m[2] * uy + run.m[4]; dy2 = run.m[1] * ux + run.m[3] * uy + run.m[5]; };
                    const double zscale = std::sqrt(std::fabs(run.m[0] * run.m[3] - run.m[1] * run.m[2]));
                    constexpr double kDeg = 3.14159265358979323846 / 180.0;
                    double lvx = 0, lvy = 0, lvz = 0;     // the constant light vector of a distant light
                    double lpx = 0, lpy = 0, lpz = 0;     // the position of a point or spot light, in device pixels
                    double sdx = 0, sdy = 0, sdz = -1;    // the unit axis of a spot light
                    double spot_exp = 1, cone_cos = -2;
                    if (type == 0) {
                        const double az = static_cast<double>(p.v[6]) * kDeg, el = static_cast<double>(p.v[7]) * kDeg;
                        lvx = dm::cos(az) * dm::cos(el); lvy = dm::sin(az) * dm::cos(el); lvz = dm::sin(el);
                    } else {
                        dev(static_cast<double>(p.v[6]), static_cast<double>(p.v[7]), lpx, lpy);
                        lpz = static_cast<double>(p.v[8]) * zscale;
                        if (type == 2) {
                            double ax, ay;
                            dev(static_cast<double>(p.v[9]), static_cast<double>(p.v[10]), ax, ay);
                            const double az2 = static_cast<double>(p.v[11]) * zscale;
                            double ex = ax - lpx, ey = ay - lpy, ez = az2 - lpz;
                            const double el2 = std::sqrt(ex * ex + ey * ey + ez * ez);
                            if (el2 > 0) { sdx = ex / el2; sdy = ey / el2; sdz = ez / el2; }
                            spot_exp = static_cast<double>(p.v[12]);
                            if (p.v[13] >= 0) cone_cos = dm::cos(static_cast<double>(p.v[13]) * kDeg);
                        }
                    }
                    // the light colour in the space of the primitive
                    double lc[3];
                    for (int c = 0; c < 3; ++c) {
                        const float b = static_cast<float>((p.rgba >> (24 - 8 * c)) & 255) / 255.0f;
                        lc[c] = static_cast<double>(p.linear_rgb ? srgb_to_linear(b) : b);
                    }
                    // the alpha of the input at a (possibly fractional) pixel position: bilinear, transparent outside the input
                    auto height = [&](double fx, double fy) {
                        const double gx = std::clamp(fx, static_cast<double>(ir.x0), static_cast<double>(ir.x1 - 1)), gy = std::clamp(fy, static_cast<double>(ir.y0), static_cast<double>(ir.y1 - 1));
                        const int x0 = jage::core::saturate_cast<int>(std::floor(gx)), y0 = jage::core::saturate_cast<int>(std::floor(gy));
                        const int x1 = std::min(x0 + 1, ir.x1 - 1), y1 = std::min(y0 + 1, ir.y1 - 1);
                        const double tx = gx - x0, ty = gy - y0;
                        auto at = [&](int xx, int yy) { return static_cast<double>(in->at(xx, yy)[3]); };
                        return (at(x0, y0) * (1 - tx) + at(x1, y0) * tx) * (1 - ty) + (at(x0, y1) * (1 - tx) + at(x1, y1) * tx) * ty;
                    };
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const double fx = static_cast<double>(x), fy = static_cast<double>(y);
                        const bool left = x - dxs < ir.x0, right = x + dxs > ir.x1 - 1, top = y - dys < ir.y0, bottom = y + dys > ir.y1 - 1;
                        const double xl = left ? fx : fx - dxs, xr = right ? fx : fx + dxs, yt = top ? fy : fy - dys, yb = bottom ? fy : fy + dys;
                        // Nx: rows y - dy, y, y + dy with the weights 1, 2, 1 (a row outside the input is left out), columns xl and xr
                        double nx = 0, ny = 0;
                        if (xr > xl) {
                            const double wt = top ? 0.0 : 1.0, wb = bottom ? 0.0 : 1.0, sumw = wt + 2.0 + wb;
                            double acc = 2.0 * (height(xr, fy) - height(xl, fy));
                            if (!top) acc += height(xr, yt) - height(xl, yt);
                            if (!bottom) acc += height(xr, yb) - height(xl, yb);
                            nx = -ss * (2.0 / ((xr - xl) * sumw)) * acc;
                        }
                        if (yb > yt) {
                            const double wl = left ? 0.0 : 1.0, wr = right ? 0.0 : 1.0, sumw = wl + 2.0 + wr;
                            double acc = 2.0 * (height(fx, yb) - height(fx, yt));
                            if (!left) acc += height(xl, yb) - height(xl, yt);
                            if (!right) acc += height(xr, yb) - height(xr, yt);
                            ny = -ss * (2.0 / ((yb - yt) * sumw)) * acc;
                        }
                        const double nn = std::sqrt(nx * nx + ny * ny + 1.0);
                        const double nvx = nx / nn, nvy = ny / nn, nvz = 1.0 / nn;
                        double lx = lvx, ly = lvy, lz = lvz;
                        double factor = 1.0;
                        if (type != 0) {
                            lx = lpx - fx; ly = lpy - fy; lz = lpz - ss * static_cast<double>(in->at(x, y)[3]);
                            const double ln = std::sqrt(lx * lx + ly * ly + lz * lz);
                            if (ln > 0) { lx /= ln; ly /= ln; lz /= ln; } else { lx = 0; ly = 0; lz = 1; }
                            if (type == 2) {
                                const double minus_ls = -(lx * sdx + ly * sdy + lz * sdz);
                                factor = (minus_ls < 0 || minus_ls < cone_cos) ? 0.0 : dm::pow(minus_ls, spot_exp);
                            }
                        }
                        float* d = o.at(x, y);
                        if (diffuse) {
                            const double nl = std::max(0.0, nvx * lx + nvy * ly + nvz * lz);
                            for (int c = 0; c < 3; ++c) d[c] = static_cast<float>(std::clamp(kconst * nl * lc[c] * factor, 0.0, 1.0));
                            d[3] = 1.0f;
                        } else {
                            double hx = lx, hy = ly, hz = lz + 1.0;
                            const double hn = std::sqrt(hx * hx + hy * hy + hz * hz);
                            if (hn > 0) { hx /= hn; hy /= hn; hz /= hn; }
                            const double nh = std::max(0.0, nvx * hx + nvy * hy + nvz * hz);
                            const double spec = nh > 0 ? kconst * dm::pow(nh, sexp) : 0.0;
                            float mx = 0;
                            for (int c = 0; c < 3; ++c) { d[c] = static_cast<float>(std::clamp(spec * lc[c] * factor, 0.0, 1.0)); mx = std::max(mx, d[c]); }
                            d[3] = mx;  // Sa = max(Sr, Sg, Sb); the colour is premultiplied by it
                        }
                    }
                    break;
                }
                case VecFilterOp::Image: {
                    // Filter Effects 1 9.15. The result is in sRGB whatever color-interpolation-filters says.
                    if (p.content >= 0) {
                        if (host == nullptr || !cost(4)) break;
                        Img content;
                        if (!run.alloc(content)) { ok = false; break; }
                        const bool drawn = host->render_content(p.content, content);
                        if (drawn) for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) copy_pixel(o.at(x, y), content.at(x, y));
                        run.release(content);
                        if (!drawn) ok = false;
                        break;
                    }
                    if (p.data.empty()) break;  // nothing to show: transparent black over the subregion
                    std::uint32_t iw = 0, ih = 0;
                    std::vector<float> pic;
                    if (!decode_picture(p.data, iw, ih, pic)) break;  // not a picture we can decode: transparent black
                    if (!cost(40)) { ok = false; break; }
                    const double det = run.m[0] * run.m[3] - run.m[1] * run.m[2];
                    if (!(std::fabs(det) > 1e-12)) break;
                    const double ia = run.m[3] / det, ib = -run.m[1] / det, ic = -run.m[2] / det, id = run.m[0] / det;
                    const double ie = -(ia * run.m[4] + ic * run.m[5]), iff = -(ib * run.m[4] + id * run.m[5]);
                    // preserveAspectRatio: the picture (iw x ih) in the box of the subregion
                    const double bw2 = sub.x1 - sub.x0, bh2 = sub.y1 - sub.y0;
                    double psx = bw2 / static_cast<double>(iw), psy = bh2 / static_cast<double>(ih);
                    const bool none = p.mode == 18, slice = p.mode >= 9 && !none;
                    const int align = none ? 4 : p.mode % 9;
                    if (!none) { const double u = slice ? std::max(psx, psy) : std::min(psx, psy); psx = psy = u; }
                    const double tx = sub.x0 + (none ? 0.0 : (bw2 - static_cast<double>(iw) * psx) * (align % 3) / 2.0);
                    const double ty = sub.y0 + (none ? 0.0 : (bh2 - static_cast<double>(ih) * psy) * (align / 3) / 2.0);
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const double dxp = static_cast<double>(x) + 0.5, dyp = static_cast<double>(y) + 0.5;
                        const double ux = ia * dxp + ic * dyp + ie, uy = ib * dxp + id * dyp + iff;
                        const double u = (ux - tx) / psx, v = (uy - ty) / psy;  // picture coordinates, 0..iw and 0..ih
                        if (!(u >= 0 && u < static_cast<double>(iw) && v >= 0 && v < static_cast<double>(ih))) continue;
                        const double gx = std::clamp(u - 0.5, 0.0, static_cast<double>(iw - 1)), gy = std::clamp(v - 0.5, 0.0, static_cast<double>(ih - 1));
                        const std::uint32_t x0 = static_cast<std::uint32_t>(gx), y0 = static_cast<std::uint32_t>(gy);
                        const std::uint32_t x1 = std::min(x0 + 1, iw - 1), y1 = std::min(y0 + 1, ih - 1);
                        const float fx2 = static_cast<float>(gx - x0), fy2 = static_cast<float>(gy - y0);
                        float* d = o.at(x, y);
                        for (int c = 0; c < 4; ++c) {
                            const float a = pic[(static_cast<std::size_t>(y0) * iw + x0) * 4 + static_cast<std::size_t>(c)], b = pic[(static_cast<std::size_t>(y0) * iw + x1) * 4 + static_cast<std::size_t>(c)];
                            const float cc = pic[(static_cast<std::size_t>(y1) * iw + x0) * 4 + static_cast<std::size_t>(c)], dd = pic[(static_cast<std::size_t>(y1) * iw + x1) * 4 + static_cast<std::size_t>(c)];
                            d[c] = (a * (1 - fx2) + b * fx2) * (1 - fy2) + (cc * (1 - fx2) + dd * fx2) * fy2;
                        }
                    }
                    break;
                }
                case VecFilterOp::Turbulence: {
                    const int octaves = p.v.size() > 2 ? static_cast<int>(std::clamp(p.v[2], 0.0f, 16.0f)) : 1;
                    if (!cost(static_cast<std::uint64_t>(octaves) * 90 + 2)) { ok = false; break; }
                    const Turb turb(static_cast<std::int64_t>(std::clamp(p.v.size() > 3 ? p.v[3] : 0.0f, -2.0e9f, 2.0e9f)));
                    const bool fractal = (p.mode & 1) != 0, stitch = (p.mode & 2) != 0;
                    const double fx = p.v.size() > 0 ? static_cast<double>(p.v[0]) : 0.0, fy = p.v.size() > 1 ? static_cast<double>(p.v[1]) : 0.0;
                    const double det = run.m[0] * run.m[3] - run.m[1] * run.m[2];
                    if (!(std::fabs(det) > 1e-12)) break;
                    const double ia = run.m[3] / det, ib = -run.m[1] / det, ic = -run.m[2] / det, id = run.m[0] / det;
                    const double ie = -(ia * run.m[4] + ic * run.m[5]), iff = -(ib * run.m[4] + id * run.m[5]);
                    for (int y = sr.y0; y < sr.y1; ++y) for (int x = sr.x0; x < sr.x1; ++x) {
                        const double pt[2] = {ia * x + ic * y + ie, ib * x + id * y + iff};
                        float c[4];
                        for (int ch = 0; ch < 4; ++ch) {
                            const double v = turb.turbulence(ch, pt, fx, fy, octaves, fractal, stitch, sub.x0, sub.y0, sub.x1 - sub.x0, sub.y1 - sub.y0);
                            c[ch] = static_cast<float>(std::clamp(fractal ? (v + 1.0) / 2.0 : v, 0.0, 1.0));
                        }
                        float* d = o.at(x, y);
                        d[0] = c[0] * c[3]; d[1] = c[1] * c[3]; d[2] = c[2] * c[3]; d[3] = c[3];
                    }
                    break;
                }
            }
            if (ok) clip_to(o, sr);
        }
        // results nobody reads any more are freed (their inputs' converted copies as well)
        for (std::size_t j = 0; j < k; ++j) if (last_use[j] == static_cast<int>(k)) { run.release(res[j].img); run.release(res[j].conv); }
    }
    Result& last = res[count - 1];
    if (ok) {
        if (last.linear) convert_space(last.img, false);
        out = std::move(last.img);
        last.img = Img{};
    }
    // everything else the run allocated goes back to the budget
    for (Result& r : res) { run.release(r.img); run.release(r.conv); }
    run.release(chain.src_linear); run.release(chain.src_alpha); run.release(chain.zero);
    return ok;
}

}  // namespace jage::assets::svgx
