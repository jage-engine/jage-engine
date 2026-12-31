// Splash images (project files, the embedded engine logo) and the CPU reference compositor.
#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/splash/splash.hpp"

namespace jage::splash {
namespace {

// RGBA8, sRGB-encoded: 16-bit and float sources are clamped (no HDR splash images), linear float encoded first
bool to_rgba8(assets::Image& img) {
    if (img.format == assets::PixelFormat::RGBA8) return true;
    if (img.format == assets::PixelFormat::RGBA32F && !img.srgb) {
        float* f = reinterpret_cast<float*>(img.pixels.data());
        const std::size_t n = static_cast<std::size_t>(img.width) * img.height * 4;
        for (std::size_t i = 0; i < n; ++i) if ((i & 3) != 3) f[i] = assets::linear_to_srgb(std::clamp(f[i], 0.0f, 1.0f));
    }
    assets::Image out;
    assets::convert(img, assets::PixelFormat::RGBA8, out);
    out.srgb = true;
    img = std::move(out);
    return true;
}

bool load_one(std::string_view project_folder, std::string_view rel, assets::Image& out, std::vector<std::string>& issues) {
    std::vector<std::uint8_t> bytes;
    const platform::ResolvedRoot root{std::string(project_folder)};
    std::string path, refusal;
    if (!root.inside(rel, path, refusal)) { issues.push_back("splash: " + refusal); return false; }
    if (!platform::read_file(path, bytes)) { issues.push_back("splash: cannot read " + std::string(rel)); return false; }
    std::string error;
    if (!assets::decode_image(bytes, out, error) || out.width == 0 || out.height == 0) { issues.push_back("splash: cannot decode " + std::string(rel) + ": " + error); out = assets::Image{}; return false; }
    return to_rgba8(out);
}

// bilinear sample at texel-space (sx, sy) (texel i spans i..i+1), clamped edges; the image's RGBA in 0..1
void sample(const assets::Image& img, double sx, double sy, double out[4]) {
    const double fx = sx - 0.5, fy = sy - 0.5;
    const double x0f = std::floor(fx), y0f = std::floor(fy);
    const double tx = fx - x0f, ty = fy - y0f;
    const auto clampi = [](double v, std::uint32_t n) { return static_cast<std::uint32_t>(std::clamp(v, 0.0, static_cast<double>(n) - 1.0)); };
    const std::uint32_t x0 = clampi(x0f, img.width), x1 = clampi(x0f + 1, img.width), y0 = clampi(y0f, img.height), y1 = clampi(y0f + 1, img.height);
    const auto px = [&](std::uint32_t x, std::uint32_t y, int c) { return img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4 + static_cast<std::size_t>(c)] / 255.0; };
    for (int c = 0; c < 4; ++c) {
        const double a = px(x0, y0, c) + (px(x1, y0, c) - px(x0, y0, c)) * tx;
        const double b = px(x0, y1, c) + (px(x1, y1, c) - px(x0, y1, c)) * tx;
        out[c] = a + (b - a) * ty;
    }
}

// source: own, manual 16 "Drawing"
std::vector<double> kernel(double sigma) {
    if (sigma <= 0) return {1.0};
    const int radius = blur_radius(sigma);
    std::vector<double> k(static_cast<std::size_t>(radius) * 2 + 1);
    double sum = 0;
    for (int i = -radius; i <= radius; ++i) { const double w = std::exp(-static_cast<double>(i * i) / (2.0 * sigma * sigma)); k[static_cast<std::size_t>(i + radius)] = w; sum += w; }
    for (double& w : k) w /= sum;
    return k;
}

void draw_logo(const assets::Image& img, const LogoDraw& d, double px, double py, double rgb[3], const assets::Image* strip = nullptr, const StripMap& map = {}) {
    if (!d.visible || img.width == 0 || d.alpha <= 0) return;
    if (px < d.rect.x0 || px >= d.rect.x1 || py < d.rect.y0 || py >= d.rect.y1) return;
    const double u = (px - d.rect.x0) / d.rect.width(), v = (py - d.rect.y0) / d.rect.height();
    double c[4];
    const double row = v * map.scale + map.offset;
    if (strip != nullptr && row >= map.edge && row < 0.5 - map.edge) {
        double moved[4];
        sample(*strip, u * strip->width, row * strip->height, c);
        sample(*strip, (u - map.shift) * strip->width, (row + 0.5) * strip->height, moved);
        for (int i = 0; i < 4; ++i) c[i] = moved[i] + c[i] * (1.0 - moved[3]);
    } else {
        sample(img, u * img.width, v * img.height, c);
    }
    const double a = c[3] * d.alpha;
    for (int i = 0; i < 3; ++i) rgb[i] = c[i] * d.alpha + rgb[i] * (1.0 - a);  // premultiplied
}

// the loading pass of splash_loading.slang over a display-encoded pixel
double bar_coverage(double px, double py, const Rect& r) {
    const double hx = 0.5 * r.width(), hy = 0.5 * r.height();
    const double dx = std::fabs(px - 0.5 * (r.x0 + r.x1)) - (hx - hy), dy = std::fabs(py - 0.5 * (r.y0 + r.y1));
    const double sd = std::hypot(std::max(dx, 0.0), std::max(dy, 0.0)) + std::min(std::max(dx, dy), 0.0) - hy;
    return std::clamp(0.5 - sd, 0.0, 1.0);
}

void draw_loading(const LoadingParts& lp, const assets::Image& loading, const assets::Image& status, std::uint32_t w, std::uint32_t h, double px, double py, std::uint8_t* o) {
    double image[4] = {0, 0, 0, 0};
    if (lp.image) {
        const double cover = cover_scale(w, h, loading.width, loading.height);
        sample(loading, (px - w * 0.5) / cover + loading.width * 0.5, (py - h * 0.5) / cover + loading.height * 0.5, image);
        for (double& c : image) c *= lp.visible;  // premultiplied
    }
    double part = 0;
    if (lp.bar) {
        const double filled = lp.layout.bar.x0 + lp.layout.bar.width() * lp.progress;
        part = std::max(part, bar_coverage(px, py, lp.layout.bar) * lp.bar_alpha * std::max(kLoadingTrackAlpha, std::clamp(filled - px + 0.5, 0.0, 1.0)));
    }
    if (lp.indicator) {
        const double dx = px - lp.layout.indicator_x, dy = py - lp.layout.indicator_y, r = std::hypot(dx, dy);
        const double ring = std::clamp(0.5 + lp.layout.indicator_half_width - std::fabs(r - lp.layout.indicator_radius), 0.0, 1.0);
        const double head = r > 0 ? 0.5 + 0.5 * (dx * lp.head_cos + dy * lp.head_sin) / r : 0.0;
        part = std::max(part, ring * (kLoadingTrackAlpha + (1.0 - kLoadingTrackAlpha) * head * head));
    }
    if (lp.text && px >= lp.text_rect.x0 && px < lp.text_rect.x1 && py >= lp.text_rect.y0 && py < lp.text_rect.y1) {
        double c[4];
        sample(status, (px - lp.text_rect.x0) / lp.text_rect.width() * status.width, (py - lp.text_rect.y0) / lp.text_rect.height() * status.height, c);
        part = std::max(part, c[3] * lp.text_alpha);
    }
    part *= lp.visible;
    const double under = image[3] * (1.0 - part);
    for (int i = 0; i < 3; ++i) o[i] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(lp.rgb[static_cast<std::size_t>(i)] * part + image[i] * (1.0 - part) + o[i] / 255.0 * (1.0 - part - under), 0.0, 1.0) * 255.0)));
}

}  // namespace

ImageSizes SplashImages::sizes() const {
    ImageSizes s;
    for (const assets::Image& l : logos) s.logos.push_back({l.width, l.height});
    if (engine.width > 0) s.engine = {engine.width, engine.height};
    return s;
}

std::vector<bool> SplashImages::present() const {
    std::vector<bool> p;
    for (const assets::Image& l : logos) p.push_back(l.width > 0);
    return p;
}

bool load_loading_image(const SplashSettings& s, std::string_view project_folder, assets::Image& out, std::vector<std::string>& issues) {
    out = assets::Image{};
    return !s.loading_image.empty() && load_one(project_folder, schema::intern_text(s.loading_image), out, issues);
}

bool engine_logo_image(bool light, std::uint32_t slot_width, std::uint32_t slot_height, assets::Image& out, std::string& error, LogoStrip* strip) {
    const std::span<const platform::SplashLogoImage> set = platform::splash_logo_images(light);
    const platform::SplashLogoImage* pick = nullptr;
    // the smallest one the slot draws at its size or smaller, the largest otherwise and for a slot of no size yet
    for (const platform::SplashLogoImage& i : set) {
        pick = &i;
        if (slot_width != 0 && slot_height != 0 && std::min(static_cast<double>(slot_width) / i.width, static_cast<double>(slot_height) / i.height) <= 1.0) break;
    }
    if (pick == nullptr) { error = "no embedded engine logo"; return false; }
    if (!assets::decode_png(pick->png, out, error)) return false;
    if (strip != nullptr) {
        if (!assets::decode_png(pick->strip, strip->image, error) || !to_rgba8(strip->image)) return false;
        strip->row = pick->strip_row;
    }
    return to_rgba8(out);
}

std::uint32_t engine_logo_pixels(const SplashSettings& s, std::uint32_t screen_min_dimension) noexcept {
    return jage::core::saturate_cast<std::uint32_t>(std::ceil(engine_logo_fraction(s) * screen_min_dimension - 1e-9));
}

std::uint32_t engine_slot_pixels(std::uint32_t screen_min_dimension) noexcept {
    return jage::core::saturate_cast<std::uint32_t>(std::ceil(kEngineSlotWidth * screen_min_dimension - 1e-9));
}

bool engine_logo_for(const SplashSettings& s, std::uint32_t screen_min_dimension, assets::Image& out, std::string& error, LogoStrip* strip) {
    if (strip != nullptr) *strip = LogoStrip{};
    return engine_logo_image(s.style == SplashStyle::DarkOnLight, engine_slot_pixels(screen_min_dimension), engine_logo_pixels(s, screen_min_dimension), out, error, s.animation == SplashAnimation::Static ? nullptr : strip);
}

SplashImages load_images(const SplashSettings& s, std::string_view project_folder, std::uint32_t screen_min_dimension, std::vector<std::string>& issues, bool loading) {
    SplashImages im;
    im.logos.resize(s.logos.size());
    for (std::size_t i = 0; i < s.logos.size(); ++i) {
        const SplashLogo& l = s.logos[i];
        if (l.engine_logo || l.image.empty()) continue;
        (void)load_one(project_folder, schema::intern_text(l.image), im.logos[i], issues);
    }
    if (!s.background_image.empty()) (void)load_one(project_folder, schema::intern_text(s.background_image), im.background, issues);
    if (!s.background_portrait.empty()) (void)load_one(project_folder, schema::intern_text(s.background_portrait), im.background_portrait, issues);
    if (loading) (void)load_loading_image(s, project_folder, im.loading, issues);
    std::string error;
    if (!engine_logo_for(s, screen_min_dimension, im.engine, error, &im.strip)) issues.push_back("splash: engine logo: " + error);
    return im;
}

assets::Image blur_image(const assets::Image& src, double sigma_x, double sigma_y) {
    const std::vector<double> kx = kernel(sigma_x), ky = kernel(sigma_y);
    const int rx = static_cast<int>(kx.size() / 2), ry = static_cast<int>(ky.size() / 2);
    const int w = static_cast<int>(src.width), h = static_cast<int>(src.height);
    assets::Image tmp = src, out = src;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) {
                double acc = 0;
                for (int k = -rx; k <= rx; ++k) acc += kx[static_cast<std::size_t>(k + rx)] * src.pixels[(static_cast<std::size_t>(y) * src.width + static_cast<std::size_t>(std::clamp(x + k, 0, w - 1))) * 4 + static_cast<std::size_t>(c)];
                tmp.pixels[(static_cast<std::size_t>(y) * src.width + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(acc, 0.0, 255.0))));
            }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) {
                double acc = 0;
                for (int k = -ry; k <= ry; ++k) acc += ky[static_cast<std::size_t>(k + ry)] * tmp.pixels[(static_cast<std::size_t>(std::clamp(y + k, 0, h - 1)) * src.width + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(c)];
                out.pixels[(static_cast<std::size_t>(y) * src.width + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(acc, 0.0, 255.0))));
            }
    return out;
}

void test_configuration(SplashSettings& s, SplashImages& images) {
    s = SplashSettings{};
    s.overlay_opacity = 0.5f;
    s.background_color = schema::Color{0.0f, 0.0f, 1.0f, 1.0f};
    s.logos = {SplashLogo{schema::intern("generated/logo-a.png"), 2.0f, false}, SplashLogo{schema::intern("generated/logo-b.png"), 2.0f, false}, SplashLogo{schema::StringId{}, 2.0f, false}};
    s.background_image = schema::intern("generated/background.png");
    auto solid = [](std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        assets::Image img;
        img.width = w;
        img.height = h;
        img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = 255; }
        return img;
    };
    images = SplashImages{};
    images.logos = {solid(512, 256, 255, 0, 255), solid(256, 256, 0, 255, 0), assets::Image{}};
    images.background = solid(1024, 512, 255, 128, 0);
    for (std::uint32_t y = 0; y < 512; ++y)
        for (std::uint32_t x = 0; x < 1024; ++x)
            if ((((x / 64) + (y / 64)) & 1) == 0) for (std::size_t c = 0; c < 3; ++c) images.background.pixels[(static_cast<std::size_t>(y) * 1024 + x) * 4 + c] = 255;
    std::string error;
    (void)engine_logo_image(false, 4096, 256, images.engine, error, &images.strip);
}

assets::Image premultiplied(const assets::Image& straight) {
    assets::Image out = straight;
    for (std::size_t i = 0; i + 3 < out.pixels.size(); i += 4) {
        const unsigned a = out.pixels[i + 3];
        for (std::size_t c = 0; c < 3; ++c) out.pixels[i + c] = static_cast<std::uint8_t>((out.pixels[i + c] * a + 127u) / 255u);
    }
    return out;
}

ReferenceCompositor::ReferenceCompositor(const SplashSettings& settings, const SplashImages& images) : settings_(settings), images_(images) {
    for (const assets::Image& l : images.logos) logos_.push_back(premultiplied(l));
    engine_ = premultiplied(images.engine);
    strip_ = premultiplied(images.strip.image);
    background_[0] = premultiplied(images.background);
    background_[1] = premultiplied(images.background_portrait);
    loading_ = premultiplied(images.loading);
}

const assets::Image& ReferenceCompositor::blurred(bool portrait) JAGE_LIFETIMEBOUND {
    const int slot = portrait && background_[1].width > 0 ? 1 : 0;
    const assets::Image& src = background_[slot];
    if (!settings_.blur_background) return src;
    if (!blurred_ready_[slot]) {
        double sx = 0, sy = 0;
        blur_sigma(src.width, src.height, sx, sy);
        blurred_[slot] = src.width > 0 ? blur_image(src, sx, sy) : src;
        blurred_ready_[slot] = true;
    }
    return blurred_[slot];
}

void ReferenceCompositor::render(const FrameParams& f, std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>* scene) {
    const std::uint32_t w = f.width, h = f.height;
    out.assign(static_cast<std::size_t>(w) * h * 4, 255);
    const bool shown = settings_.show_splash;
    // the slot the presenter picks: the portrait image on a portrait screen when there is one, else the landscape image
    const assets::Image& chosen = f.portrait && background_[1].width > 0 ? background_[1] : background_[0];
    const assets::Image* bg = nullptr;
    if (shown && chosen.width > 0) bg = &blurred(f.portrait);
    const double cover = bg != nullptr ? cover_scale(w, h, bg->width, bg->height) * f.background_scale : 1.0;
    const double base[3] = {std::clamp(static_cast<double>(settings_.background_color.r), 0.0, 1.0), std::clamp(static_cast<double>(settings_.background_color.g), 0.0, 1.0), std::clamp(static_cast<double>(settings_.background_color.b), 0.0, 1.0)};
    const LoadingParts loading = loading_parts(settings_, f, images_.loading.width > 0, images_.status.width > 0);
    const bool moves = f.engine_strip != 0 && strip_.width > 0;
    const StripMap map = moves ? strip_map(engine_.height, strip_.height, images_.strip.row, f.engine_strip) : StripMap{};
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const double px = x + 0.5, py = y + 0.5;
            double rgb[3] = {base[0], base[1], base[2]};
            if (bg != nullptr) {
                double c[4];
                sample(*bg, (px - w * 0.5) / cover + bg->width * 0.5, (py - h * 0.5) / cover + bg->height * 0.5, c);
                for (int i = 0; i < 3; ++i) rgb[i] = c[i] + rgb[i] * (1.0 - c[3]);  // premultiplied
            }
            apply_overlay(settings_.style, static_cast<double>(settings_.overlay_opacity), rgb);
            if (shown) {
                if (f.logo.visible && f.logo.logo >= 0 && static_cast<std::size_t>(f.logo.logo) < logos_.size()) draw_logo(logos_[static_cast<std::size_t>(f.logo.logo)], f.logo, px, py, rgb);
                draw_logo(engine_, f.engine, px, py, rgb, moves ? &strip_ : nullptr, map);
            }
            std::uint8_t* o = &out[(static_cast<std::size_t>(y) * w + x) * 4];
            for (int i = 0; i < 3; ++i) {
                // the splash is quantised to its 8-bit display value, then blended with the scene's
                const double q = static_cast<double>(jage::core::saturate_cast<long>(std::round(std::clamp(rgb[i], 0.0, 1.0) * 255.0))) / 255.0;
                const double s = scene != nullptr ? (*scene)[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(i)] / 255.0 : 0.0;
                o[i] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(q + (s - q) * f.scene_weight, 0.0, 1.0) * 255.0)));
            }
            o[3] = 255;
            if (loading.any()) draw_loading(loading, loading_, images_.status, w, h, px, py, o);
        }
}

}  // namespace jage::splash
