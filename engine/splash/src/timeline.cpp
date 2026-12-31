// source: own, manual 16 "Timing and layout"
#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/splash/splash.hpp"

namespace jage::splash {

namespace {
constexpr double kMaxBlurRadius = 127;
constexpr double kBlurExtent = 3;

double ramp(double u) noexcept {
    const double x = std::clamp(u, 0.0, 1.0);
    const double tail = 1.0 - x;
    return x < 0.5 ? 2.0 * x * x : 1.0 - 2.0 * tail * tail;
}
}  // namespace

double logo_alpha(double tau, double d) noexcept {
    return ramp(std::min(tau, d - tau) / kLogoFadeSeconds);
}

double final_fade_weight(double u) noexcept { return ramp(u); }

double logo_zoom_rate(const SplashSettings& s) noexcept {
    switch (s.animation) {
        case SplashAnimation::Static: return 0;
        case SplashAnimation::Dolly: return kDollyLogoRate;
        case SplashAnimation::Custom: return kCustomZoomRate * std::clamp(static_cast<double>(s.logo_zoom), 0.0, 1.0);
    }
    return 0;
}

double background_zoom_rate(const SplashSettings& s) noexcept {
    switch (s.animation) {
        case SplashAnimation::Static: return 0;
        case SplashAnimation::Dolly: return kDollyBackgroundRate;
        case SplashAnimation::Custom: return kCustomZoomRate * std::clamp(static_cast<double>(s.background_zoom), 0.0, 1.0);
    }
    return 0;
}

double logo_scale(double tau, double d, double rate) noexcept {
    return d > 0 ? 1.0 - rate * ramp(1.0 - tau / d) : 1.0;
}

double background_scale(double t, double total, double rate) noexcept {
    return total > 0 ? 1.0 + rate * ramp(t / total) : 1.0;
}

double strip_place(double seconds, double fade_start) noexcept {
    const double since = seconds - kStripFirstSeconds;
    if (since < 0) return 0;
    const double begun = std::floor(since / kStripAgainSeconds) * kStripAgainSeconds;
    if (fade_start >= 0 && kStripFirstSeconds + begun >= fade_start) return 0;
    const double step = std::floor((since - begun) / kStripStepSeconds);
    return step < static_cast<double>(kStripPlaces.size()) ? kStripPlaces[jage::core::saturate_cast<std::size_t>(step)] : 0;
}

StripMap strip_map(std::uint32_t logo_height, std::uint32_t strip_height, std::uint32_t row, double place) noexcept {
    // half a texel inside both ends the rows are the logo's own, so the change from one picture to the other shows nowhere
    const double h = strip_height;
    return {logo_height / h, -static_cast<double>(row) / h, 0.5 / h, place / platform::kSplashLogoUnits};
}

Box logo_box(double w, double h, bool below) noexcept {
    const double cell = std::min(w, h) / 16;
    const double width = std::min(0.75 * w, 24 * cell);
    if (below) return {width, 6 * cell, w / 2, h / 2 - 4 * cell};
    return {width, std::min(0.75 * h, 24 * cell), w / 2, h / 2};
}

double engine_logo_fraction(const SplashSettings& s) noexcept {
    // Restore the decimal setting before rounding up to a pixel.
    return std::clamp(std::round(static_cast<double>(s.engine_logo_height) * 1e6) / 1e6, 0.05, 0.4);
}

Box engine_slot(double w, double h, bool centred, double height) noexcept {
    const double m = std::min(w, h);
    const double offset = centred ? 0.0 : 3 * (m / 16);
    return {kEngineSlotWidth * m, height * m, w / 2, h / 2 + offset};
}

Rect fit_rect(const Box& box, double iw, double ih, double scale) noexcept {
    if (iw <= 0 || ih <= 0) return Rect{box.centre_x, box.centre_y, box.centre_x, box.centre_y};
    const double k = std::min(box.width / iw, box.height / ih) * scale;
    const double hw = iw * k * 0.5, hh = ih * k * 0.5;
    return Rect{box.centre_x - hw, box.centre_y - hh, box.centre_x + hw, box.centre_y + hh};
}

double cover_scale(double w, double h, double iw, double ih) noexcept {
    if (iw <= 0 || ih <= 0) return 1;
    return std::max(w / iw, h / ih);
}

// source: own, manual 16 "Drawing"
void blur_sigma(double iw, double ih, double& sx, double& sy) noexcept {
    sx = sy = std::clamp(std::min(iw, ih) / 128, 0.0, kMaxBlurRadius / kBlurExtent);
}

int blur_radius(double sigma) noexcept {
    return jage::core::saturate_cast<int>(std::ceil(std::clamp(kBlurExtent * sigma, 0.0, kMaxBlurRadius)));
}

double overlay_strength(double opacity) noexcept {
    const double remaining = 1.0 - std::clamp(opacity, 0.0, 1.0);
    return 1.0 - remaining * remaining;
}

void apply_overlay(SplashStyle style, double opacity, double c[3]) noexcept {
    const double pole = style == SplashStyle::LightOnDark ? 0.0 : 1.0;
    const double distance = std::max({std::abs(c[0] - pole), std::abs(c[1] - pole), std::abs(c[2] - pole)});
    if (distance <= 0.5) return;
    const double correction = overlay_strength(opacity) * (distance - 0.5) / distance;
    for (int i = 0; i < 3; ++i) c[i] += (pole - c[i]) * correction;
}

std::array<std::uint8_t, 3> apply_overlay8(SplashStyle style, double opacity, std::array<std::uint8_t, 3> rgb) noexcept {
    double c[3] = {rgb[0] / 255.0, rgb[1] / 255.0, rgb[2] / 255.0};
    apply_overlay(style, opacity, c);
    std::array<std::uint8_t, 3> out{};
    for (int i = 0; i < 3; ++i) out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(c[i], 0.0, 1.0) * 255.0)));
    return out;
}

LoadingLayout loading_layout(double w, double h) noexcept {
    LoadingLayout l;
    const double m = std::min(w, h);
    const double bar_w = std::round(std::min(0.6 * w, 0.25 * (w + h))), bar_h = std::max(2.0, std::round(0.008 * m));
    l.bar.x0 = std::round(0.5 * (w - bar_w));
    l.bar.y0 = std::round(kLoadingLine * h - 0.5 * bar_h);
    l.bar.x1 = l.bar.x0 + bar_w;
    l.bar.y1 = l.bar.y0 + bar_h;
    const double line = 0.5 * (l.bar.y0 + l.bar.y1);
    l.indicator_x = 0.5 * w;
    l.indicator_y = line - 0.07 * m;
    l.indicator_radius = 0.03 * m;
    l.indicator_half_width = std::max(1.0, 0.004 * m);
    l.text_centre_x = 0.5 * w;
    l.text_centre_y = line + 0.045 * m;
    l.text_height = std::max(10.0, std::round(0.03 * m));
    l.text_max_width = 0.9 * w;
    l.start_text_height = std::max(9.0, std::round(kStartTextHeight * m));
    return l;
}

double ease_progress(double shown, double target, double dt) noexcept {
    if (target < 0) return target;
    if (shown < 0) shown = 0;
    const double k = 1.0 - std::exp(-std::clamp(dt, 0.0, 1.0) / kStartLineEaseSeconds);
    return std::clamp(std::max(shown, shown + (std::min(target, 1.0) - shown) * k), 0.0, 1.0);
}

std::array<double, 3> background_rgb(const SplashSettings& s) noexcept {
    double c[3] = {std::clamp(static_cast<double>(s.background_color.r), 0.0, 1.0),
                   std::clamp(static_cast<double>(s.background_color.g), 0.0, 1.0),
                   std::clamp(static_cast<double>(s.background_color.b), 0.0, 1.0)};
    apply_overlay(s.style, static_cast<double>(s.overlay_opacity), c);
    return {c[0], c[1], c[2]};
}

std::array<double, 3> progress_rgb(const SplashSettings& s) noexcept {
    if (s.progress_color.a > 0) return {std::clamp(static_cast<double>(s.progress_color.r), 0.0, 1.0), std::clamp(static_cast<double>(s.progress_color.g), 0.0, 1.0), std::clamp(static_cast<double>(s.progress_color.b), 0.0, 1.0)};
    if (s.style == SplashStyle::DarkOnLight) return {kLightOnDarkBackground[0] / 255.0, kLightOnDarkBackground[1] / 255.0, kLightOnDarkBackground[2] / 255.0};
    return {1.0, 1.0, 1.0};
}

LoadingParts loading_parts(const SplashSettings& s, const FrameParams& f, bool has_image, bool has_status) noexcept {
    LoadingParts p;
    p.visible = std::clamp(f.loading.alpha, 0.0, 1.0) * (1.0 - std::clamp(f.scene_weight, 0.0, 1.0));
    if (p.visible <= 0) return p;
    p.layout = loading_layout(f.width, f.height);
    p.progress = std::clamp(f.loading.progress, 0.0, 1.0);
    const bool has_text = has_status && f.loading.text_width > 0 && f.loading.text_height > 0;
    double text_top = 0;
    if (f.loading.start) {
        // one phase: the parts sit under the held logo, nothing replaces it
        const double m = std::min<double>(f.width, f.height);
        double bottom = 0.5 * f.height;
        if (f.engine.visible) bottom = f.engine.rect.y1;
        else if (f.logo.visible) bottom = f.logo.rect.y1;
        double y = bottom + kStartGap * m;
        p.bar = s.start_line && f.loading.progress >= 0;
        if (p.bar) {
            const double lw = std::round(kStartLineWidth * m), lh = std::max(1.0, std::round(kStartLineHeight * m));
            p.layout.bar.x0 = std::round(0.5 * (f.width - lw));
            p.layout.bar.y0 = std::round(y);
            p.layout.bar.x1 = p.layout.bar.x0 + lw;
            p.layout.bar.y1 = p.layout.bar.y0 + lh;
            y = p.layout.bar.y1 + 0.5 * kStartGap * m;
        }
        p.bar_alpha = kStartLineAlpha;
        p.text = s.start_status && has_text;
        p.text_alpha = kStartTextAlpha;
        text_top = y;
    } else {
        p.image = has_image;
        p.indicator = s.show_progress;
        p.bar = s.show_progress && f.loading.progress >= 0;
        p.text = s.loading_text && has_text;
    }
    if (p.text) {
        const double k = std::min(1.0, p.layout.text_max_width / f.loading.text_width);
        const double tw = std::max(1.0, std::round(f.loading.text_width * k)), th = std::max(1.0, std::round(f.loading.text_height * k));
        p.text_rect.x0 = std::round(p.layout.text_centre_x - 0.5 * tw);
        p.text_rect.y0 = f.loading.start ? std::round(text_top) : std::round(p.layout.text_centre_y - 0.5 * th);
        p.text_rect.x1 = p.text_rect.x0 + tw;
        p.text_rect.y1 = p.text_rect.y0 + th;
    }
    const double turn = 6.283185307179586 * f.loading.time / kIndicatorTurnSeconds;
    p.head_cos = std::cos(turn);
    p.head_sin = std::sin(turn);
    p.rgb = progress_rgb(s);
    return p;
}

Timeline build_timeline(const SplashSettings& s, const std::vector<bool>* image_present) {
    Timeline tl;
    tl.shown = s.show_splash;
    if (!tl.shown) return tl;
    const bool sequential = s.draw_mode == SplashDrawMode::AllSequential;
    bool has_engine = false;
    for (std::size_t i = 0; i < s.logos.size(); ++i) {
        const SplashLogo& l = s.logos[i];
        TimelineEntry e;
        e.duration = std::clamp(static_cast<double>(l.duration), kMinLogoSeconds, kMaxLogoSeconds);
        e.logo = static_cast<std::int32_t>(i);
        if (l.engine_logo) {
            if (!(sequential && s.show_engine_logo)) continue;
            e.kind = EntryKind::Engine;
            has_engine = true;
        } else {
            const bool present = !l.image.empty() && (image_present == nullptr || (i < image_present->size() && (*image_present)[i]));
            e.kind = present ? EntryKind::Image : EntryKind::Pause;
        }
        tl.entries.push_back(e);
    }
    if (s.show_engine_logo) {
        if (sequential && !has_engine) tl.entries.insert(tl.entries.begin(), TimelineEntry{EntryKind::Engine, 0, kDefaultLogoSeconds, -1});
        else if (!sequential) {
            if (tl.entries.empty()) tl.entries.push_back(TimelineEntry{EntryKind::Engine, 0, kDefaultLogoSeconds, -1});
            else tl.engine_below = true;
        }
    }
    double t = 0;
    for (TimelineEntry& e : tl.entries) { e.start = t; t += e.duration; }
    const double minimum = std::clamp(static_cast<double>(s.minimum_seconds), 0.0, kMaxMinimumSeconds);
    // the last entry holds past its own duration (one phase), so a longer minimum only moves D; an empty list gets a pause
    if (t < minimum) {
        if (tl.entries.empty()) tl.entries.push_back(TimelineEntry{EntryKind::Pause, 0, minimum, -1});
        t = minimum;
    }
    tl.total = t;
    return tl;
}

void end_logos(Timeline& tl, double t) noexcept {
    if (tl.cut < 0 && t < tl.total) tl.cut = std::max(0.0, t);
}
double logos_end(const Timeline& tl) noexcept { return tl.cut >= 0 ? tl.cut : tl.total; }

FrameParams play_loading_frame(const Timeline& tl, const SplashSettings& s, double seconds, std::uint32_t width, std::uint32_t height) {
    FrameParams f;
    f.width = width;
    f.height = height;
    f.portrait = height > width;
    f.time = tl.total + seconds;
    f.phase = Phase::Holding;
    f.background_time = tl.total;
    f.background_scale = tl.shown ? background_scale(tl.total, tl.total, background_zoom_rate(s)) : 1.0;
    f.loading.alpha = 1;
    f.loading.time = seconds;
    return f;
}

FrameParams evaluate(const Timeline& tl, const SplashSettings& s, const ImageSizes& sizes, double t, double scene_ready, std::uint32_t width, std::uint32_t height) {
    FrameParams f;
    f.width = width;
    f.height = height;
    f.time = t;
    f.portrait = height > width;
    const double total = logos_end(tl);
    const double w = width, h = height;
    if (scene_ready >= 0) f.fade_start = std::max(total, scene_ready);
    if (f.fade_start >= 0 && t >= f.fade_start) {
        const double u = (t - f.fade_start) / kFinalFadeSeconds;
        f.phase = u >= 1.0 ? Phase::Done : Phase::Fading;
        f.scene_weight = final_fade_weight(u);
    } else {
        f.phase = t < total ? Phase::Logos : Phase::Holding;
    }
    f.background_time = std::clamp(t, 0.0, total);
    f.background_scale = tl.shown ? background_scale(f.background_time, tl.total, background_zoom_rate(s)) : 1.0;
    // the loading screen comes in once the logos ran out and stays through the final fade, which blends it away with the splash
    const double waited = (f.fade_start >= 0 ? std::min(t, f.fade_start) : t) - total;
    f.loading.alpha = waited > 0 ? std::min(1.0, waited / kLoadingFadeSeconds) : 0.0;
    f.loading.time = std::max(0.0, t - total);
    f.loading.start = true;
    if (!tl.shown || t < 0 || tl.entries.empty()) return f;
    // one phase: the last entry and the engine logo never fade out by themselves; they stay until the final fade takes them
    const TimelineEntry& last = tl.entries.back();
    const double at = f.background_time;
    // the logo's own clock runs on while it is held: it moves again and again until the scene takes it
    const auto strip = [&](double came) { return s.animation == SplashAnimation::Static ? 0.0 : strip_place(t - came, f.fade_start >= 0 ? f.fade_start - came : -1.0); };
    for (const TimelineEntry& e : tl.entries) {
        const bool is_last = &e == &last;
        if (at < e.start || (at >= e.start + e.duration && !is_last)) continue;
        const double tau = std::min(at - e.start, e.duration);
        const double alpha = is_last ? ramp(tau / kLogoFadeSeconds) : logo_alpha(tau, e.duration);
        if (e.kind == EntryKind::Image) {
            const std::size_t i = static_cast<std::size_t>(e.logo);
            const std::array<std::uint32_t, 2> sz = i < sizes.logos.size() ? sizes.logos[i] : std::array<std::uint32_t, 2>{0, 0};
            if (sz[0] == 0 || sz[1] == 0) break;
            f.logo.visible = true;
            f.logo.kind = EntryKind::Image;
            f.logo.logo = e.logo;
            f.logo.rect = fit_rect(logo_box(w, h, tl.engine_below), sz[0], sz[1], logo_scale(tau, e.duration, logo_zoom_rate(s)));
            f.logo.alpha = alpha;
        } else if (e.kind == EntryKind::Engine) {
            f.engine.visible = true;
            f.engine.kind = EntryKind::Engine;
            f.engine.rect = fit_rect(engine_slot(w, h, true, engine_logo_fraction(s)), sizes.engine[0], sizes.engine[1]);
            f.engine.alpha = alpha;
            f.engine_strip = strip(e.start);
        }
        break;
    }
    if (tl.engine_below) {
        f.engine.visible = true;
        f.engine.kind = EntryKind::Engine;
        f.engine.rect = fit_rect(engine_slot(w, h, false, engine_logo_fraction(s)), sizes.engine[0], sizes.engine[1]);
        f.engine.alpha = ramp(at / kLogoFadeSeconds);
        f.engine_strip = strip(0);
    }
    return f;
}

}  // namespace jage::splash
