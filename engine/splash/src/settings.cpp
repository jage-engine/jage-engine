// The splash project setting: schema, project.json reading and writing, per-profile merge, dotted-path edit.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "jage/core/project_keys.hpp"
#include "jage/splash/splash.hpp"

using SplashStyle = jage::splash::SplashStyle;
using SplashAnimation = jage::splash::SplashAnimation;
using SplashDrawMode = jage::splash::SplashDrawMode;
using SplashLogo = jage::splash::SplashLogo;
using SplashSettings = jage::splash::SplashSettings;
JAGE_ENUM(SplashStyle, {"LightOnDark", 0}, {"DarkOnLight", 1});
JAGE_ENUM(SplashAnimation, {"Static", 0}, {"Dolly", 1}, {"Custom", 2});
JAGE_ENUM(SplashDrawMode, {"EngineLogoBelow", 0}, {"AllSequential", 1});
JAGE_STRUCT_IMPL(SplashLogo, 1) {
    JAGE_FIELD(image).doc("logo image relative to the project folder; empty: a pause");
    JAGE_FIELD(duration).range(2, 10).step(0.1).doc("seconds on screen including fades between entries");
    JAGE_FIELD(engine_logo).doc("AllSequential: this entry shows JAGE's engine logo alone in the centre");
}
JAGE_STRUCT_IMPL(SplashSettings, 1) {
    JAGE_FIELD(show_splash).doc("show the splash from the first frame; off: the background colour until the first scene is ready");
    JAGE_FIELD(style).doc("LightOnDark darkens the background, DarkOnLight lightens it (with the overlay opacity)");
    JAGE_FIELD(animation).doc("Static (nothing moves, JAGE's logo stands still too), Dolly (1/16 per logo, 1/32 per sequence for the background) or Custom (up to 1/8 each)");
    JAGE_FIELD(logo_zoom).range(0, 1).step(0.01).doc("Custom: logo zoom");
    JAGE_FIELD(background_zoom).range(0, 1).step(0.01).doc("Custom: background zoom");
    JAGE_FIELD(show_engine_logo).doc("show the JAGE Engine logo; it moves briefly 0.7 s after it came, again every 6 s of a longer load, and stands still with animation Static");
    JAGE_FIELD(engine_logo_height).range(0.05, 0.4).step(0.01).doc("engine logo height as a fraction of the screen's smaller side (0.25 by default)");
    JAGE_FIELD(draw_mode).doc("EngineLogoBelow: under every logo for the whole sequence; AllSequential: its own list entry");
    JAGE_FIELD(logos).doc("logos in order, 2 to 10 s each; entries without an image are pauses");
    JAGE_FIELD(overlay_opacity).range(0, 1).step(0.01).doc("strength of the style's overlay on the background");
    JAGE_FIELD(background_color).doc("background colour (display-encoded sRGB, no HDR)");
    JAGE_FIELD(background_image).doc("background image, scaled to cover the screen");
    JAGE_FIELD(background_portrait).doc("background image for screens taller than wide (the landscape image otherwise)");
    JAGE_FIELD(blur_background).doc("Gaussian blur of the background image");
    JAGE_FIELD(show_progress).doc("an activity indicator and a progress bar while the load outlasts the logos");
    JAGE_FIELD(progress_color).doc("colour of indicator, bar and status line; alpha 0: the style's (white on dark, dark on light)");
    JAGE_FIELD(loading_image).doc("the game's loading screen after the logos, scaled to cover the screen; empty: the splash background");
    JAGE_FIELD(loading_text).doc("the status line under the bar (the game's Application.LoadingStatus; the engine's step words only with show_engine_status)");
    JAGE_FIELD(show_engine_status).doc("the start's status line shows the engine's step words (Loading game, Preparing shaders ...) while the game sets no LoadingStatus; off: the game's text only");
    JAGE_FIELD(loading_font).doc("TTF or OTF of the status line, relative to the project folder; empty: the engine's default font");
    JAGE_FIELD(loading_audio).doc("the game's audio plays under the splash and the loading screen; off: it waits for the fade");
    JAGE_FIELD(start_status).doc("the start: a calm status line under the logo while the load outlasts the logos");
    JAGE_FIELD(start_line).doc("the start: a thin progress line under the logo while the load outlasts the logos");
    JAGE_FIELD(minimum_seconds).range(0, 30).step(0.1).doc("the logos stay at least this long; 0: the logos' own durations");
}

namespace jage::splash {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

const schema::Type& settings_type() { return *schema::find_type("SplashSettings"); }
const schema::Type& logo_type() { return *schema::find_type("SplashLogo"); }

Value colour_json(std::array<std::uint8_t, 3> c) { Array a; for (const std::uint8_t v : c) a.emplace_back(static_cast<double>(v) / 255.0); a.emplace_back(1.0); return Value(std::move(a)); }
bool colour_equals(const Value* v, std::array<std::uint8_t, 3> c) {
    if (v == nullptr) return c == kLightOnDarkBackground;  // absent: the schema default
    if (v->type() != Type::Array || v->as_array().size() < 3) return false;
    for (std::size_t i = 0; i < 3; ++i) if (std::fabs(v->as_array()[i].as_double() * 255.0 - c[i]) > 0.5) return false;
    return true;
}
bool is_index(std::string_view s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); }
}  // namespace

Value settings_to_json(const SplashSettings& s) { return schema::to_json(settings_type(), &s); }

namespace {
bool validate_splash_color(const Value& section, const char* field, schema::Color& dst, const schema::Color& fallback, std::vector<std::string>& issues) {
    const Value* raw = section.find(field);
    if (raw == nullptr) return true;
    if (raw->type() != Type::Array || raw->as_array().size() != 4) {
        dst = fallback;
        std::string msg = std::string("splash: ") + field + ": expected 4 numbers in 0..1 [r, g, b, a]";
        if (raw->type() == Type::Array) msg += " (got " + std::to_string(raw->as_array().size()) + ")";
        issues.push_back(std::move(msg));
        return false;
    }
    bool all_numbers = true, out_of_range = false, over_one = false;
    for (const Value& el : raw->as_array()) {
        if (!el.is_number() || !std::isfinite(el.as_double())) { all_numbers = false; break; }
        const double c = el.as_double();
        if (c < 0.0 || c > 1.0) { out_of_range = true; if (c > 1.0) over_one = true; }
    }
    if (!all_numbers) {
        dst = fallback;
        issues.push_back(std::string("splash: ") + field + ": expected 4 finite numbers in 0..1 [r, g, b, a]");
        return false;
    }
    if (out_of_range) {
        dst = fallback;
        const Array& a = raw->as_array();
        char buf[128];
        std::snprintf(buf, sizeof buf, "[%.6g, %.6g, %.6g, %.6g]", a[0].as_double(), a[1].as_double(), a[2].as_double(), a[3].as_double());
        issues.push_back(std::string("splash: ") + field + ": colour channels must be in 0..1 (got " + buf +
                         (over_one ? "; divide 0..255 values by 255)" : ")"));
        return false;
    }
    return true;
}
}  // namespace

bool settings_from_json(const Value& v, SplashSettings& out, std::vector<std::string>& issues) {
    out = SplashSettings{};
    if (v.is_null()) return true;
    if (v.type() != Type::Object) { issues.emplace_back("splash: expected an object"); return false; }
    const SplashSettings defaults;
    std::vector<schema::Issue> si;
    bool ok = schema::from_json(settings_type(), v, &out, si);
    if (v.find("background_color") == nullptr && out.style == SplashStyle::DarkOnLight) {
        const auto& c = kDarkOnLightBackground;
        out.background_color = schema::Color{c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1.0f};
    }
    std::vector<std::string> color_issues;
    const bool bg_ok = validate_splash_color(v, "background_color", out.background_color, defaults.background_color, color_issues);
    const bool prog_ok = validate_splash_color(v, "progress_color", out.progress_color, defaults.progress_color, color_issues);
    for (const schema::Issue& i : si) {
        if ((!bg_ok && i.field == "background_color") || (!prog_ok && i.field == "progress_color")) continue;
        issues.push_back(std::string(i.error ? "splash: " : "splash (warning): ") + (i.field.empty() ? std::string() : i.field + ": ") + i.message);
    }
    for (std::string& ci : color_issues) issues.push_back(std::move(ci));
    return ok && bg_ok && prog_ok;
}

namespace {
void unknown_splash_members(const Value& section, bool, std::vector<core::UnknownMember>& out) {
    std::vector<std::string_view> names;
    for (const schema::Field& f : settings_type().fields) names.push_back(f.name);
    for (const auto& [key, value] : section.as_object())
        if (std::find(names.begin(), names.end(), key) == names.end()) out.push_back({key, core::nearest_name(key, names)});
}
JAGE_SETTINGS_SECTION_OF_READER("splash", &unknown_splash_members);
}  // namespace

Value project_splash_json(const Value& project_settings, const Value* profile_settings) {
    Object merged;
    auto merge = [&](const Value* src) {
        if (src == nullptr || src->type() != Type::Object) return;
        for (const auto& [k, v] : src->as_object()) {
            bool replaced = false;
            for (auto& [mk, mv] : merged) if (mk == k) { mv = v; replaced = true; }
            if (!replaced) merged.emplace_back(k, v);
        }
    };
    merge(project_settings.type() == Type::Object ? project_settings.find("splash") : nullptr);
    merge(profile_settings != nullptr && profile_settings->type() == Type::Object ? profile_settings->find("splash") : nullptr);
    return Value(std::move(merged));
}

bool set_field(Value& splash, std::string_view path, const Value& value, std::string& error) {
    Value trial = splash.type() == Type::Object ? splash : Value(Object{});
    std::vector<std::string> parts;
    for (std::size_t start = 0; start <= path.size();) {
        std::size_t dot = path.find('.', start);
        if (dot == std::string_view::npos) dot = path.size();
        parts.emplace_back(path.substr(start, dot - start));
        start = dot + 1;
    }
    if (parts.empty() || parts[0].empty()) { error = "empty field path"; return false; }
    bool known = false;
    for (const schema::Field& f : settings_type().fields) if (f.name == parts[0]) known = true;
    if (!known) { error = "unknown splash field " + parts[0]; return false; }
    // a style switch carries an untouched default background colour to the other style's default
    if (parts.size() == 1 && parts[0] == "style" && value.type() == Type::String) {
        const Value* old_style = trial.find("style");
        const std::string from = old_style != nullptr && old_style->type() == Type::String ? old_style->as_string() : "LightOnDark";
        const Value* colour = trial.find("background_color");
        if (from != value.as_string()) {
            if (value.as_string() == "DarkOnLight" && colour_equals(colour, kLightOnDarkBackground)) trial.set("background_color", colour_json(kDarkOnLightBackground));
            else if (value.as_string() == "LightOnDark" && colour_equals(colour, kDarkOnLightBackground)) trial.set("background_color", colour_json(kLightOnDarkBackground));
        }
    }
    Value normalised = value;
    // the inspector's "+" appends null: a new list entry takes the schema defaults
    if (parts.size() == 1 && parts[0] == "logos" && normalised.type() == Type::Array)
        for (Value& item : normalised.as_array()) if (item.is_null()) item = schema::to_json(logo_type(), logo_type().defaults);
    Value* node = &trial;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string& key = parts[i];
        if (node->type() == Type::Array) {
            if (!is_index(key)) { error = "expected an index at " + key; return false; }
            const std::size_t idx = static_cast<std::size_t>(std::strtoul(key.c_str(), nullptr, 10));
            if (idx >= node->as_array().size()) { error = "index " + key + " out of range"; return false; }
            node = &node->as_array()[idx];
            continue;
        }
        if (node->type() != Type::Object) { error = "not an object at " + key; return false; }
        Value* next = node->find(key);
        if (next == nullptr) {
            // absent fields hold the defaults: materialise the default value of a list before indexing into it
            const SplashSettings defaults;
            const Value d = settings_to_json(defaults);
            const Value* dv = i == 0 ? d.find(key) : nullptr;
            next = &node->set(key, dv != nullptr ? *dv : Value(Object{}));
        }
        node = next;
    }
    const std::string& last = parts.back();
    if (node->type() == Type::Array) {
        if (!is_index(last)) { error = "expected an index at " + last; return false; }
        const std::size_t idx = static_cast<std::size_t>(std::strtoul(last.c_str(), nullptr, 10));
        if (idx >= node->as_array().size()) { error = "index " + last + " out of range"; return false; }
        node->as_array()[idx] = normalised;
    } else if (node->type() == Type::Object) {
        node->set(last, normalised);
    } else {
        error = "not an object at " + last;
        return false;
    }
    SplashSettings check;
    std::vector<std::string> issues;
    if (!settings_from_json(trial, check, issues)) { error = issues.empty() ? "invalid splash settings" : issues.front(); return false; }
    splash = std::move(trial);
    return true;
}

Value timeline_to_json(const Timeline& t) {
    Object o;
    o.emplace_back("shown", Value(t.shown));
    o.emplace_back("engine_below", Value(t.engine_below));
    o.emplace_back("total", Value(t.total));
    Array entries;
    for (const TimelineEntry& e : t.entries) {
        Object eo;
        eo.emplace_back("kind", Value(e.kind == EntryKind::Image ? "image" : e.kind == EntryKind::Engine ? "engine" : "pause"));
        eo.emplace_back("start", Value(e.start));
        eo.emplace_back("duration", Value(e.duration));
        eo.emplace_back("logo", Value(static_cast<std::int64_t>(e.logo)));
        entries.emplace_back(Value(std::move(eo)));
    }
    o.emplace_back("entries", Value(std::move(entries)));
    return Value(std::move(o));
}

Value frame_to_json(const FrameParams& f) {
    auto draw = [](const LogoDraw& d) {
        Object o;
        o.emplace_back("visible", Value(d.visible));
        if (d.visible) {
            o.emplace_back("logo", Value(static_cast<std::int64_t>(d.logo)));
            Array r;
            for (const double v : {d.rect.x0, d.rect.y0, d.rect.x1, d.rect.y1}) r.emplace_back(v);
            o.emplace_back("rect", Value(std::move(r)));
            o.emplace_back("alpha", Value(d.alpha));
        }
        return Value(std::move(o));
    };
    Object o;
    o.emplace_back("time", Value(f.time));
    o.emplace_back("phase", Value(f.phase == Phase::Logos ? "logos" : f.phase == Phase::Holding ? "holding" : f.phase == Phase::Fading ? "fading" : "done"));
    o.emplace_back("width", Value(static_cast<std::int64_t>(f.width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(f.height)));
    o.emplace_back("portrait", Value(f.portrait));
    o.emplace_back("background_time", Value(f.background_time));
    o.emplace_back("background_scale", Value(f.background_scale));
    o.emplace_back("logo", draw(f.logo));
    Value engine = draw(f.engine);
    if (f.engine.visible) engine.as_object().emplace_back("strip", Value(f.engine_strip));
    o.emplace_back("engine", std::move(engine));
    o.emplace_back("fade_start", Value(f.fade_start));
    o.emplace_back("scene_weight", Value(f.scene_weight));
    Object l;
    l.emplace_back("alpha", Value(f.loading.alpha));
    l.emplace_back("time", Value(f.loading.time));
    l.emplace_back("progress", Value(f.loading.progress));
    l.emplace_back("start", Value(f.loading.start));
    l.emplace_back("text_width", Value(static_cast<std::int64_t>(f.loading.text_width)));
    l.emplace_back("text_height", Value(static_cast<std::int64_t>(f.loading.text_height)));
    o.emplace_back("loading", Value(std::move(l)));
    return Value(std::move(o));
}

}  // namespace jage::splash
