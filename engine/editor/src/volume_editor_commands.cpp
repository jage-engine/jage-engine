// Post-processing volume profile commands: volume.effects, volume.get, volume.inspect, volume.effect.add/remove, volume.set.
#include "jage/editor/volume_editor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr VolumeEnumChoice kTonemappingModes[] = {{"None", 0}, {"Neutral", 1}, {"ACES", 2}, {"Filmic", 3}, {"AgX", 4}};
constexpr VolumeEnumChoice kBloomFilters[] = {{"Gaussian", 0}, {"Dual", 1}, {"Kawase", 2}};
constexpr VolumeEnumChoice kBloomDownscales[] = {{"Half", 0}, {"Quarter", 1}};
constexpr VolumeEnumChoice kFilmGrainTypes[] = {
    {"Thin1", 0}, {"Thin2", 1}, {"Medium1", 2}, {"Medium2", 3}, {"Medium3", 4}, {"Medium4", 5},
    {"Medium5", 6}, {"Medium6", 7}, {"Large01", 8}, {"Large02", 9}, {"Custom", 10},
};
constexpr VolumeEnumChoice kDofModes[] = {{"Off", 0}, {"Gaussian", 1}, {"Bokeh", 2}};
constexpr VolumeEnumChoice kMotionBlurModes[] = {{"CameraOnly", 0}, {"CameraAndObjects", 1}};
constexpr VolumeEnumChoice kMotionBlurQualities[] = {{"Low", 0}, {"Medium", 1}, {"High", 2}};
constexpr VolumeEnumChoice kLensFlareResolutions[] = {{"Full", 1}, {"Half", 2}, {"Quarter", 4}, {"Eighth", 8}};

constexpr VolumeParamDesc kTonemappingParams[] = {
    {"mode", "Mode", VolumeParamKind::Enum, 0, 4, false, false, kTonemappingModes},
    {"filmicShoulderStrength", "Shoulder Strength", VolumeParamKind::Float, 0.0, 2.0, true, false, {}},
    {"filmicLinearStrength", "Linear Strength", VolumeParamKind::Float, 0.0, 2.0, true, false, {}},
    {"filmicLinearAngle", "Linear Angle", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"filmicToeStrength", "Toe Strength", VolumeParamKind::Float, 0.0, 2.0, true, false, {}},
    {"filmicToeNumerator", "Toe Numerator", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"filmicToeDenominator", "Toe Denominator", VolumeParamKind::Float, 0.01, 2.0, true, false, {}},
    {"filmicWhitePoint", "White Point", VolumeParamKind::Float, 1.0, 20.0, true, false, {}},
    {"filmicExposureBias", "Exposure Bias", VolumeParamKind::Float, 0.1, 8.0, true, false, {}},
};
constexpr VolumeParamDesc kBloomParams[] = {
    {"threshold", "Threshold", VolumeParamKind::Float, 0.0, 10.0, false, false, {}},
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 10.0, false, false, {}},
    {"scatter", "Scatter", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"tint", "Tint", VolumeParamKind::Color, 0.0, 1.0, false, true, {}},
    {"clamp", "Clamp", VolumeParamKind::Float, 0.0, 65472.0, false, false, {}},
    {"highQualityFiltering", "High Quality Filtering", VolumeParamKind::Bool, 0, 1, false, false, {}},
    {"filter", "Filter", VolumeParamKind::Enum, 0, 2, false, false, kBloomFilters},
    {"downscale", "Downscale", VolumeParamKind::Enum, 0, 1, false, false, kBloomDownscales},
    {"maxIterations", "Max Iterations", VolumeParamKind::Int, 2, 8, true, false, {}},
    {"dirtTexture", "Dirt Texture", VolumeParamKind::Texture, 0, 0, false, false, {}},
    {"dirtIntensity", "Dirt Intensity", VolumeParamKind::Float, 0.0, 10.0, false, false, {}},
};
constexpr VolumeParamDesc kColorAdjustmentsParams[] = {
    {"postExposure", "Post Exposure", VolumeParamKind::Float, -10.0, 10.0, false, false, {}},
    {"contrast", "Contrast", VolumeParamKind::Float, -100.0, 100.0, true, false, {}},
    {"colorFilter", "Color Filter", VolumeParamKind::Color, 0.0, 1.0, false, true, {}},
    {"hueShift", "Hue Shift", VolumeParamKind::Float, -180.0, 180.0, true, false, {}},
    {"saturation", "Saturation", VolumeParamKind::Float, -100.0, 100.0, true, false, {}},
};
constexpr VolumeParamDesc kVignetteParams[] = {
    {"color", "Color", VolumeParamKind::Color, 0.0, 1.0, false, false, {}},
    {"center", "Center", VolumeParamKind::Vec2, 0.0, 1.0, false, false, {}},
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"smoothness", "Smoothness", VolumeParamKind::Float, 0.01, 1.0, true, false, {}},
    {"rounded", "Rounded", VolumeParamKind::Bool, 0, 1, false, false, {}},
};
constexpr VolumeParamDesc kChromaticAberrationParams[] = {
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kFilmGrainParams[] = {
    {"type", "Type", VolumeParamKind::Enum, 0, 10, false, false, kFilmGrainTypes},
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"response", "Response", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"texture", "Texture", VolumeParamKind::Texture, 0, 0, false, false, {}},
};
constexpr VolumeParamDesc kLensDistortionParams[] = {
    {"intensity", "Intensity", VolumeParamKind::Float, -1.0, 1.0, true, false, {}},
    {"xMultiplier", "X Multiplier", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"yMultiplier", "Y Multiplier", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"center", "Center", VolumeParamKind::Vec2, 0.0, 1.0, false, false, {}},
    {"scale", "Scale", VolumeParamKind::Float, 0.01, 5.0, true, false, {}},
};
constexpr VolumeParamDesc kWhiteBalanceParams[] = {
    {"temperature", "Temperature", VolumeParamKind::Float, -100.0, 100.0, true, false, {}},
    {"tint", "Tint", VolumeParamKind::Float, -100.0, 100.0, true, false, {}},
};
constexpr VolumeParamDesc kSmhParams[] = {
    {"shadows", "Shadows", VolumeParamKind::Vec4, 0.0, 2.0, false, false, {}},
    {"midtones", "Midtones", VolumeParamKind::Vec4, 0.0, 2.0, false, false, {}},
    {"highlights", "Highlights", VolumeParamKind::Vec4, 0.0, 2.0, false, false, {}},
    {"shadowsStart", "Shadows Start", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"shadowsEnd", "Shadows End", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"highlightsStart", "Highlights Start", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"highlightsEnd", "Highlights End", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kLggParams[] = {
    {"lift", "Lift", VolumeParamKind::Vec4, -1.0, 1.0, false, false, {}},
    {"gamma", "Gamma", VolumeParamKind::Vec4, -1.0, 1.0, false, false, {}},
    {"gain", "Gain", VolumeParamKind::Vec4, -1.0, 1.0, false, false, {}},
};
constexpr VolumeParamDesc kSplitToningParams[] = {
    {"shadows", "Shadows", VolumeParamKind::Color, 0.0, 1.0, false, false, {}},
    {"highlights", "Highlights", VolumeParamKind::Color, 0.0, 1.0, false, false, {}},
    {"balance", "Balance", VolumeParamKind::Float, -100.0, 100.0, true, false, {}},
};
constexpr VolumeParamDesc kChannelMixerParams[] = {
    {"redOutRedIn", "Red Out Red In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"redOutGreenIn", "Red Out Green In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"redOutBlueIn", "Red Out Blue In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"greenOutRedIn", "Green Out Red In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"greenOutGreenIn", "Green Out Green In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"greenOutBlueIn", "Green Out Blue In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"blueOutRedIn", "Blue Out Red In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"blueOutGreenIn", "Blue Out Green In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
    {"blueOutBlueIn", "Blue Out Blue In", VolumeParamKind::Float, -200.0, 200.0, true, false, {}},
};
constexpr VolumeCurveDesc kColorCurves[] = {
    {"master", "Master"}, {"red", "Red"}, {"green", "Green"}, {"blue", "Blue"},
    {"hueVsHue", "Hue vs Hue"}, {"hueVsSat", "Hue vs Sat"}, {"satVsSat", "Sat vs Sat"}, {"lumVsSat", "Lum vs Sat"},
};
constexpr VolumeParamDesc kDofParams[] = {
    {"mode", "Mode", VolumeParamKind::Enum, 0, 2, false, false, kDofModes},
    {"gaussianStart", "Gaussian Start", VolumeParamKind::Float, 0.0, 500.0, false, false, {}},
    {"gaussianEnd", "Gaussian End", VolumeParamKind::Float, 0.0, 500.0, false, false, {}},
    {"gaussianMaxRadius", "Gaussian Max Radius", VolumeParamKind::Float, 0.5, 1.5, true, false, {}},
    {"highQualitySampling", "High Quality Sampling", VolumeParamKind::Bool, 0, 1, false, false, {}},
    {"focusDistance", "Focus Distance", VolumeParamKind::Float, 0.1, 500.0, false, false, {}},
    {"aperture", "Aperture", VolumeParamKind::Float, 1.0, 32.0, true, false, {}},
    {"focalLength", "Focal Length", VolumeParamKind::Float, 1.0, 300.0, true, false, {}},
    {"bladeCount", "Blade Count", VolumeParamKind::Int, 3, 9, true, false, {}},
    {"bladeCurvature", "Blade Curvature", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"bladeRotation", "Blade Rotation", VolumeParamKind::Float, -180.0, 180.0, true, false, {}},
};
constexpr VolumeParamDesc kMotionBlurParams[] = {
    {"mode", "Mode", VolumeParamKind::Enum, 0, 1, false, false, kMotionBlurModes},
    {"quality", "Quality", VolumeParamKind::Enum, 0, 2, false, false, kMotionBlurQualities},
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"clamp", "Clamp", VolumeParamKind::Float, 0.0, 0.2, true, false, {}},
};
constexpr VolumeParamDesc kColorLookupParams[] = {
    {"texture", "Lookup Texture", VolumeParamKind::Texture, 0, 0, false, false, {}},
    {"contribution", "Contribution", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kLensFlareParams[] = {
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 5.0, false, false, {}},
    {"tintColor", "Tint Color", VolumeParamKind::Color, 0.0, 1.0, false, true, {}},
    {"bloomMip", "Bloom Mip", VolumeParamKind::Int, 0, 5, true, false, {}},
    {"firstFlareIntensity", "First Flare Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"secondaryFlareIntensity", "Secondary Flare Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"warpedFlareIntensity", "Warped Flare Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"warpedFlareScale", "Warped Flare Scale", VolumeParamKind::Vec2, 0.0, 5.0, false, false, {}},
    {"samples", "Samples", VolumeParamKind::Int, 1, 3, true, false, {}},
    {"sampleDimmer", "Sample Dimmer", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"vignetteEffect", "Vignette Effect", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"startingPosition", "Starting Position", VolumeParamKind::Float, 0.0, 5.0, false, false, {}},
    {"scale", "Scale", VolumeParamKind::Float, 0.0, 5.0, false, false, {}},
    {"streaksIntensity", "Streaks Intensity", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"streaksLength", "Streaks Length", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"streaksOrientation", "Streaks Orientation", VolumeParamKind::Float, -180.0, 180.0, true, false, {}},
    {"streaksThreshold", "Streaks Threshold", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"resolution", "Resolution", VolumeParamKind::Enum, 1, 8, false, false, kLensFlareResolutions},
    {"chromaticAbberationIntensity", "Chromatic Aberration", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kPaniniParams[] = {
    {"distance", "Distance", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"cropToFit", "Crop to Fit", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kExposureParams[] = {
    {"compensation", "Compensation (EV)", VolumeParamKind::Float, -10.0, 10.0, true, false, {}},
    {"minEv100", "Min EV100", VolumeParamKind::Float, -10.0, 20.0, true, false, {}},
    {"maxEv100", "Max EV100", VolumeParamKind::Float, -10.0, 20.0, true, false, {}},
    {"adaptBrighter", "Adapt Brighter (s)", VolumeParamKind::Float, 0.01, 10.0, true, false, {}},
    {"adaptDarker", "Adapt Darker (s)", VolumeParamKind::Float, 0.01, 10.0, true, false, {}},
    {"lowPercent", "Low Percent", VolumeParamKind::Float, 0.0, 99.0, true, false, {}},
    {"highPercent", "High Percent", VolumeParamKind::Float, 1.0, 100.0, true, false, {}},
    {"skyWeight", "Sky Weight", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
};
constexpr VolumeParamDesc kAoParams[] = {
    {"intensity", "Intensity", VolumeParamKind::Float, 0.0, 4.0, true, false, {}},
    {"radius", "Radius", VolumeParamKind::Float, 0.0, 4.0, true, false, {}},
};
constexpr VolumeParamDesc kReflectionParams[] = {
    {"strength", "Strength", VolumeParamKind::Float, 0.0, 1.0, true, false, {}},
    {"roughness", "Roughness", VolumeParamKind::Float, 0.0, 2.0, true, false, {}},
};

constexpr VolumeEffectDesc kEffects[] = {
    {"Tonemapping", "Tonemapping", kTonemappingParams, {}},
    {"Bloom", "Bloom", kBloomParams, {}},
    {"ColorAdjustments", "Color Adjustments", kColorAdjustmentsParams, {}},
    {"Vignette", "Vignette", kVignetteParams, {}},
    {"ChromaticAberration", "Chromatic Aberration", kChromaticAberrationParams, {}},
    {"FilmGrain", "Film Grain", kFilmGrainParams, {}},
    {"LensDistortion", "Lens Distortion", kLensDistortionParams, {}},
    {"WhiteBalance", "White Balance", kWhiteBalanceParams, {}},
    {"ShadowsMidtonesHighlights", "Shadows, Midtones, Highlights", kSmhParams, {}},
    {"LiftGammaGain", "Lift, Gamma, Gain", kLggParams, {}},
    {"SplitToning", "Split Toning", kSplitToningParams, {}},
    {"ChannelMixer", "Channel Mixer", kChannelMixerParams, {}},
    {"ColorCurves", "Color Curves", {}, kColorCurves},
    {"DepthOfField", "Depth of Field", kDofParams, {}},
    {"MotionBlur", "Motion Blur", kMotionBlurParams, {}},
    {"ColorLookup", "Color Lookup", kColorLookupParams, {}},
    {"ScreenSpaceLensFlare", "Screen Space Lens Flare", kLensFlareParams, {}},
    {"PaniniProjection", "Panini Projection", kPaniniParams, {}},
    {"Exposure", "Exposure", kExposureParams, {}},
    {"AmbientOcclusion", "Ambient Occlusion", kAoParams, {}},
    {"Reflections", "Traced Reflections", kReflectionParams, {}},
};

std::string_view kind_name(VolumeParamKind k) noexcept {
    switch (k) {
        case VolumeParamKind::Float: return "float";
        case VolumeParamKind::Int: return "int";
        case VolumeParamKind::Bool: return "bool";
        case VolumeParamKind::Enum: return "enum";
        case VolumeParamKind::Color: return "color";
        case VolumeParamKind::Vec2: return "vec2";
        case VolumeParamKind::Vec4: return "vec4";
        case VolumeParamKind::Texture: return "texture";
    }
    return "float";
}

const VolumeParamDesc* find_param(const VolumeEffectDesc& e, std::string_view name) noexcept {
    for (const VolumeParamDesc& p : e.params) if (p.name == name) return &p;
    return nullptr;
}
const VolumeCurveDesc* find_curve(const VolumeEffectDesc& e, std::string_view name) noexcept {
    for (const VolumeCurveDesc& c : e.curves) if (c.name == name) return &c;
    return nullptr;
}

const Value& default_effects_json() {
    static const Value full = renderer::VolumeProfile{}.to_json();
    static const Value empty(Object{});
    const Value* eff = full.find("effects");
    return eff != nullptr ? *eff : empty;
}

Value default_param_entry(std::string_view effect, std::string_view param) {
    if (const Value* e = default_effects_json().find(effect))
        if (const Value* p = e->find(param)) return *p;
    return Value(Object{{"value", Value(0.0)}, {"override", Value(false)}});
}

Value default_curve_entry(std::string_view curve) {
    if (const Value* e = default_effects_json().find("ColorCurves"))
        if (const Value* c = e->find(curve)) return *c;
    return Value(Object{{"override", Value(false)}, {"keys", Value(Array{})}});
}

bool read_volume_file(Session& s, const std::string& path, bool for_write, std::string& full, Value& doc, std::string& error) {
    if (path.empty() || !path.ends_with(".volume.json")) { error = "path must name a .volume.json file below assets/"; return false; }
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "no asset database"; return false; }
    if (for_write && db->package_asset(path)) { error = "assets/" + path + " belongs to a package and is read-only"; return false; }
    if (!assets::project_file(db->project(), path, full, error)) { error = "assets/" + path + " is refused: " + error; return false; }
    std::string text;
    if (!platform::read_text(full, text)) { error = "cannot read volume profile " + path; return false; }
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe) || doc.type() != Type::Object) { error = "volume profile " + path + " is not JSON"; return false; }
    renderer::VolumeProfile probe;
    if (!probe.from_json(doc, error)) return false;
    return true;
}

ValueChange make_change(std::string ptr, std::optional<Value> before, std::optional<Value> after) {
    ValueChange c;
    c.pointer = std::move(ptr);
    c.before = std::move(before);
    c.after = std::move(after);
    return c;
}

// Diffs up to depth 3 (/effects/<Effect>/<param>) so undo preserves sibling edits in other effects or parameters.
void volume_changes(const Value& before, const Value& after, const std::string& at, int depth, std::vector<ValueChange>& out) {
    const bool objects = before.type() == Type::Object && after.type() == Type::Object;
    if (!objects || depth == 3) {
        if (core::json::write_line(before) != core::json::write_line(after)) out.push_back(make_change(at, before, after));
        return;
    }
    for (const auto& [k, v] : before.as_object()) {
        const Value* now = after.find(k);
        if (now == nullptr) out.push_back(make_change(at + pointer_part(k), v, std::nullopt));
        else volume_changes(v, *now, at + pointer_part(k), depth + 1, out);
    }
    for (const auto& [k, v] : after.as_object())
        if (before.find(k) == nullptr) out.push_back(make_change(at + pointer_part(k), std::nullopt, v));
}

bool coerce_param_value(const VolumeParamDesc& desc, const Value& in, Value& out, std::string& error) {
    switch (desc.kind) {
        case VolumeParamKind::Float:
            if (!in.is_number() || !std::isfinite(in.as_double())) { error = std::string(desc.name) + " expects a finite number"; return false; }
            out = Value(in.as_double());
            return true;
        case VolumeParamKind::Int: {
            if (!in.is_number() || !std::isfinite(in.as_double())) { error = std::string(desc.name) + " expects an integer"; return false; }
            const auto iv = core::saturate_cast<std::int64_t>(std::round(in.as_double()));
            out = Value(iv);
            return true;
        }
        case VolumeParamKind::Bool:
            if (in.type() != Type::Bool) { error = std::string(desc.name) + " expects a boolean"; return false; }
            out = in;
            return true;
        case VolumeParamKind::Enum: {
            if (in.type() == Type::String) {
                for (const VolumeEnumChoice& c : desc.choices) if (c.name == in.as_string()) { out = Value(c.value); return true; }
                error = "unknown " + std::string(desc.name) + " choice '" + in.as_string() + "'";
                return false;
            }
            if (in.is_number() && std::isfinite(in.as_double())) {
                const auto iv = core::saturate_cast<std::int64_t>(std::round(in.as_double()));
                for (const VolumeEnumChoice& c : desc.choices) if (c.value == iv) { out = Value(iv); return true; }
                error = std::string(desc.name) + " value " + std::to_string(iv) + " is out of range";
                return false;
            }
            error = std::string(desc.name) + " expects a choice name or integer";
            return false;
        }
        case VolumeParamKind::Color:
        case VolumeParamKind::Vec4: {
            if (in.type() != Type::Array || (in.as_array().size() != 4 && !(desc.kind == VolumeParamKind::Color && in.as_array().size() == 3))) {
                error = std::string(desc.name) + " expects an array of 4 numbers";
                return false;
            }
            Array a;
            for (const Value& x : in.as_array()) {
                if (!x.is_number() || !std::isfinite(x.as_double())) { error = std::string(desc.name) + " components must be finite numbers"; return false; }
                a.emplace_back(x.as_double());
            }
            if (a.size() == 3) a.emplace_back(1.0);
            out = Value(std::move(a));
            return true;
        }
        case VolumeParamKind::Vec2: {
            if (in.type() != Type::Array || in.as_array().size() != 2) { error = std::string(desc.name) + " expects an array of 2 numbers"; return false; }
            Array a;
            for (const Value& x : in.as_array()) {
                if (!x.is_number() || !std::isfinite(x.as_double())) { error = std::string(desc.name) + " components must be finite numbers"; return false; }
                a.emplace_back(x.as_double());
            }
            out = Value(std::move(a));
            return true;
        }
        case VolumeParamKind::Texture:
            if (in.type() != Type::String) { error = std::string(desc.name) + " expects a texture path or asset id"; return false; }
            out = in;
            return true;
    }
    return false;
}

bool coerce_curve_keys(std::string_view name, const Value& in, Value& out, std::string& error) {
    if (in.type() != Type::Array) { error = std::string(name) + " expects an array of [time, value, inTangent, outTangent] keys"; return false; }
    struct KeyRow { double t, v, in_t, out_t; };
    std::vector<KeyRow> rows;
    for (const Value& k : in.as_array()) {
        if (k.type() != Type::Array || k.as_array().size() < 2) { error = std::string(name) + " key needs at least [time, value]"; return false; }
        const Array& ka = k.as_array();
        for (const Value& n : ka) if (!n.is_number() || !std::isfinite(n.as_double())) { error = std::string(name) + " key values must be finite numbers"; return false; }
        rows.push_back({ka[0].as_double(), ka[1].as_double(), ka.size() > 2 ? ka[2].as_double() : 0.0, ka.size() > 3 ? ka[3].as_double() : 0.0});
    }
    std::sort(rows.begin(), rows.end(), [](const KeyRow& a, const KeyRow& b) { return a.t < b.t; });
    Array keys;
    for (const KeyRow& r : rows) {
        Array e;
        e.emplace_back(r.t);
        e.emplace_back(r.v);
        e.emplace_back(r.in_t);
        e.emplace_back(r.out_t);
        keys.emplace_back(std::move(e));
    }
    out = Value(std::move(keys));
    return true;
}

// Notifies SceneView, GameView and Inspector on both apply and undo/redo of any volume edit.
class VolumeEditParticipant final : public FileParticipant {
public:
    explicit VolumeEditParticipant(Session& session) : s_(session) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool follows_files() const noexcept override { return true; }
    bool turn(bool, OnChange, std::string&) override {
        s_.touch("volume");
        s_.touch("assets");
        return true;
    }

private:
    Session& s_;
};

struct VolumeStepMark {
    const void* doc = nullptr;
    std::string path, key;
    std::size_t mark = 0, steps = 0;
};
VolumeStepMark& volume_step_mark() { static VolumeStepMark m; return m; }

CommandResult apply_volume_change(Session& s, std::string_view command, const CommandArgs& a, const std::string& path, const Value& original, const Value& edited, const std::string& title,
                                  const std::string& merge_key, bool merge, Object out_fields) {
    std::vector<ValueChange> changes;
    volume_changes(original, edited, "", 0, changes);
    if (changes.empty()) {
        out_fields.emplace_back("undoable", Value(false));
        return CommandResult::success(Value(std::move(out_fields)));
    }
    FilePlan plan(title);
    plan.change("assets/" + path, std::move(changes));
    plan.with(std::make_shared<VolumeEditParticipant>(s));
    const bool follows = merge && !merge_key.empty() && !s.playing() && s.active() != nullptr && s.active()->undo->redo_count() == 0;
    return files_first(s, command, a, std::move(plan), [o = std::move(out_fields), follows, path, merge_key](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason.empty() ? "cannot write " + path : r.reason);
        const OpenDocument* const d = to.playing() ? nullptr : to.active();
        const std::size_t steps = to.undo_mark();
        VolumeStepMark& mark = volume_step_mark();
        // the values of one drag are one step, unless another edit came between
        if (d != nullptr && steps > 0) {
            const bool join = follows && mark.doc == d->doc.get() && mark.path == path && mark.key == merge_key && mark.steps + 1 == steps;
            const std::size_t at = join ? mark.mark : steps - 1;
            if (join) to.join_undo(at);
            mark = VolumeStepMark{d->doc.get(), path, merge_key, at, to.undo_mark()};
        }
        Object out(o);
        out.emplace_back("undoable", Value(d == nullptr || steps > 0));
        return CommandResult::success(Value(std::move(out)));
    });
}

CommandResult volume_effects_cmd(Session&, const CommandArgs&) {
    Array list;
    for (const VolumeEffectDesc& e : kEffects) {
        Object eo;
        eo.emplace_back("name", Value(std::string(e.name)));
        eo.emplace_back("title", Value(std::string(e.title)));
        Array ps;
        for (const VolumeParamDesc& p : e.params) {
            Object po;
            po.emplace_back("name", Value(std::string(p.name)));
            po.emplace_back("label", Value(std::string(p.label)));
            po.emplace_back("kind", Value(std::string(kind_name(p.kind))));
            if (p.has_range) { po.emplace_back("min", Value(p.min)); po.emplace_back("max", Value(p.max)); }
            if (p.hdr) po.emplace_back("hdr", Value(true));
            if (!p.choices.empty()) {
                Array ch;
                for (const VolumeEnumChoice& c : p.choices) ch.emplace_back(Object{{"name", Value(std::string(c.name))}, {"value", Value(c.value)}});
                po.emplace_back("choices", Value(std::move(ch)));
            }
            ps.emplace_back(std::move(po));
        }
        eo.emplace_back("params", Value(std::move(ps)));
        Array cs;
        for (const VolumeCurveDesc& c : e.curves) cs.emplace_back(Object{{"name", Value(std::string(c.name))}, {"label", Value(std::string(c.label))}});
        eo.emplace_back("curves", Value(std::move(cs)));
        list.emplace_back(std::move(eo));
    }
    return CommandResult::success(Value(Object{{"effects", Value(std::move(list))}}));
}

CommandResult volume_get_cmd(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    std::string full, error;
    Value doc;
    if (!read_volume_file(s, path, false, full, doc, error)) return CommandResult::fail(error);
    renderer::VolumeProfile profile;
    if (!profile.from_json(doc, error)) return CommandResult::fail(error);
    const Value canonical = profile.to_json();
    const Value* raw_effects = doc.find("effects");
    const Value* canon_effects = canonical.find("effects");
    Array active;
    Object eff_out;
    for (const VolumeEffectDesc& e : kEffects) {
        const Value* raw_e = raw_effects != nullptr && raw_effects->type() == Type::Object ? raw_effects->find(e.name) : nullptr;
        if (raw_e == nullptr) continue;
        active.emplace_back(std::string(e.name));
        if (const Value* ce = canon_effects != nullptr ? canon_effects->find(e.name) : nullptr) eff_out.emplace_back(std::string(e.name), *ce);
        else eff_out.emplace_back(std::string(e.name), Value(Object{}));
    }
    Object out;
    out.emplace_back("path", Value(path));
    out.emplace_back("name", Value(profile.name));
    out.emplace_back("active_effects", Value(std::move(active)));
    out.emplace_back("effects", Value(std::move(eff_out)));
    return CommandResult::success(Value(std::move(out)));
}

CommandResult volume_inspect_cmd(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    std::string full, error;
    Value doc;
    if (!read_volume_file(s, path, false, full, doc, error)) return CommandResult::fail(error);
    s.clear_selection();
    s.inspected_material.clear();
    s.inspected_materials.clear();
    s.inspected_volume = path;
    s.graph_choice.shown = false;
    s.inspected_content.clear();
    s.asset_selection = path;
    s.touch("selection");
    return CommandResult::success(Value(Object{{"inspected", Value(path)}}));
}

CommandResult volume_effect_add_cmd(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path"), effect = a.str("effect");
    const VolumeEffectDesc* desc = find_volume_effect(effect);
    if (desc == nullptr) return CommandResult::fail("unknown volume effect '" + effect + "'");
    std::string full, error;
    Value doc;
    if (!read_volume_file(s, path, true, full, doc, error)) return CommandResult::fail(error);
    const Value original = doc;
    Value effects = doc.find("effects") != nullptr && doc.find("effects")->type() == Type::Object ? *doc.find("effects") : Value(Object{});
    if (effects.find(effect) == nullptr) {
        const Value* def_e = default_effects_json().find(effect);
        effects.set(effect, def_e != nullptr ? *def_e : Value(Object{}));
        doc.set("effects", std::move(effects));
    }
    return apply_volume_change(s, "volume.effect.add", a, path, original, doc, "Add " + std::string(desc->title) + " to " + path, "", false,
                               Object{{"path", Value(path)}, {"effect", Value(effect)}});
}

CommandResult volume_effect_remove_cmd(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path"), effect = a.str("effect");
    const VolumeEffectDesc* desc = find_volume_effect(effect);
    if (desc == nullptr) return CommandResult::fail("unknown volume effect '" + effect + "'");
    std::string full, error;
    Value doc;
    if (!read_volume_file(s, path, true, full, doc, error)) return CommandResult::fail(error);
    const Value original = doc;
    Value effects = doc.find("effects") != nullptr && doc.find("effects")->type() == Type::Object ? *doc.find("effects") : Value(Object{});
    (void)effects.erase(effect);
    doc.set("effects", std::move(effects));
    return apply_volume_change(s, "volume.effect.remove", a, path, original, doc, "Remove " + std::string(desc->title) + " from " + path, "", false,
                               Object{{"path", Value(path)}, {"effect", Value(effect)}});
}

CommandResult volume_set_cmd(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path"), effect = a.str("effect"), param = a.str("param");
    const VolumeEffectDesc* desc = find_volume_effect(effect);
    if (desc == nullptr) return CommandResult::fail("unknown volume effect '" + effect + "'");
    std::string full, error;
    Value doc;
    if (!read_volume_file(s, path, true, full, doc, error)) return CommandResult::fail(error);
    const Value original = doc;
    Value effects = doc.find("effects") != nullptr && doc.find("effects")->type() == Type::Object ? *doc.find("effects") : Value(Object{});
    Value eff_obj = effects.find(effect) != nullptr && effects.find(effect)->type() == Type::Object ? *effects.find(effect) : Value(Object{});

    // Bulk All/None override toggle across every parameter/curve of an effect.
    if (const Value* all_ov = a.get("all_overrides"); all_ov != nullptr && param.empty()) {
        if (all_ov->type() != Type::Bool) return CommandResult::fail("all_overrides expects a boolean");
        const bool on = all_ov->as_bool();
        for (const VolumeParamDesc& p : desc->params) {
            Value entry = eff_obj.find(p.name) != nullptr && eff_obj.find(p.name)->type() == Type::Object ? *eff_obj.find(p.name) : default_param_entry(effect, p.name);
            entry.set("override", Value(on));
            eff_obj.set(p.name, std::move(entry));
        }
        for (const VolumeCurveDesc& c : desc->curves) {
            Value entry = eff_obj.find(c.name) != nullptr && eff_obj.find(c.name)->type() == Type::Object ? *eff_obj.find(c.name) : default_curve_entry(c.name);
            entry.set("override", Value(on));
            eff_obj.set(c.name, std::move(entry));
        }
        effects.set(effect, std::move(eff_obj));
        doc.set("effects", std::move(effects));
        return apply_volume_change(s, "volume.set", a, path, original, doc, "Set " + effect + " overrides of " + path, "", false,
                                   Object{{"path", Value(path)}, {"effect", Value(effect)}, {"all_overrides", Value(on)}});
    }

    if (param.empty()) return CommandResult::fail("param or all_overrides is required");
    const Value* val = a.get("value");
    const Value* ov = a.get("override");
    if (val == nullptr && ov == nullptr) return CommandResult::fail("value or override is required");
    if (ov != nullptr && ov->type() != Type::Bool) return CommandResult::fail("override expects a boolean");

    if (const VolumeParamDesc* pdesc = find_param(*desc, param)) {
        Value entry = eff_obj.find(param) != nullptr && eff_obj.find(param)->type() == Type::Object ? *eff_obj.find(param) : default_param_entry(effect, param);
        if (val != nullptr) {
            Value coerced;
            if (!coerce_param_value(*pdesc, *val, coerced, error)) return CommandResult::fail(error);
            entry.set("value", std::move(coerced));
            entry.set("override", Value(ov != nullptr ? ov->as_bool() : true));
        } else {
            entry.set("override", Value(ov->as_bool()));
        }
        eff_obj.set(param, std::move(entry));
    } else if (const VolumeCurveDesc* cdesc = find_curve(*desc, param)) {
        Value entry = eff_obj.find(param) != nullptr && eff_obj.find(param)->type() == Type::Object ? *eff_obj.find(param) : default_curve_entry(cdesc->name);
        if (val != nullptr) {
            Value coerced;
            if (!coerce_curve_keys(cdesc->name, *val, coerced, error)) return CommandResult::fail(error);
            entry.set("keys", std::move(coerced));
            entry.set("override", Value(ov != nullptr ? ov->as_bool() : true));
        } else {
            entry.set("override", Value(ov->as_bool()));
        }
        eff_obj.set(param, std::move(entry));
    } else {
        return CommandResult::fail(effect + " has no parameter '" + param + "'");
    }

    effects.set(effect, std::move(eff_obj));
    doc.set("effects", std::move(effects));
    renderer::VolumeProfile check;
    if (!check.from_json(doc, error)) return CommandResult::fail(error);
    Object out{{"path", Value(path)}, {"effect", Value(effect)}, {"param", Value(param)}};
    if (val != nullptr) out.emplace_back("value", *val);
    if (ov != nullptr) out.emplace_back("override", *ov);
    return apply_volume_change(s, "volume.set", a, path, original, doc, "Set " + effect + "." + param + " of " + path, effect + "." + param, a.flag("merge"), std::move(out));
}

constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kVolumePath[] = {{"path", "string", "volume profile path relative to assets/ (<name>.volume.json)", true}};
constexpr CommandParam kVolumeEffect[] = {
    {"path", "string", "volume profile path relative to assets/ (<name>.volume.json)", true},
    {"effect", "string", "post-processing effect name (see volume.effects)", true},
};
constexpr CommandParam kVolumeSet[] = {
    {"path", "string", "volume profile path relative to assets/ (<name>.volume.json)", true},
    {"effect", "string", "post-processing effect name (see volume.effects)", true},
    {"param", "string", "parameter or curve name inside the effect", false},
    {"value", "any", "new parameter value (or curve keys array [[t, v, in, out], ...])", false},
    {"override", "bool", "whether the parameter overrides lower-priority volumes (defaults to true when value is set)", false},
    {"all_overrides", "bool", "set every parameter override of the effect at once when param is omitted", false},
    {"merge", "bool", "join consecutive edits of the same parameter into one undo step", false},
};
}  // namespace

std::span<const VolumeEffectDesc> volume_effect_descs() noexcept { return kEffects; }

const VolumeEffectDesc* find_volume_effect(std::string_view name) noexcept {
    for (const VolumeEffectDesc& e : kEffects) if (e.name == name) return &e;
    return nullptr;
}

namespace {
constexpr std::string_view kVolumeReads = "volume.read";

bool read_profile(const std::string& full, renderer::VolumeProfile& out) {
    std::string text, why;
    Value v;
    core::json::ParseError pe;
    return platform::read_text(full, text) && core::json::parse(text, v, pe) && out.from_json(v, why);
}

// What the views of a window name of the project's profiles, and those as a job read them last.
struct VolumeReads final : CommandState {
    std::map<std::uint64_t, std::string> wanted;
    std::map<std::uint64_t, std::optional<renderer::VolumeProfile>> read;  // none: it did not read
    std::uint64_t project = ~std::uint64_t{0};
    std::uint64_t edits = 0;  // volumes_revision when that job began, and one
};
}  // namespace

bool rebind_project_volumes(Session& s, renderer::Renderer& renderer, std::uint64_t& seen) {
    assets::Database* db = s.assets();
    if (db == nullptr) { seen = s.volumes_revision(); return true; }
    const auto lock = s.asset_lock();
    // with a streamer the shown scene's profiles come with its document: one under way may hold what stood before the edit
    const bool shown_only = renderer.awaiting_documents() && renderer.documents_awaited() == 0;
    std::vector<std::pair<std::uint64_t, std::string>> named;
    const auto name = [&](assets::AssetId id, const std::string& path) {
        if (!path.ends_with(".volume.json") || (shown_only && renderer.volumes().profile(id.value) == nullptr && !renderer.document_names_profile(id.value))) return;
        std::string full, why;
        if (assets::project_file(db->project(), path, full, why)) named.emplace_back(id.value, std::move(full));
    };
    const auto manifest = db->manifest_snapshot();
    for (const assets::AssetRecord& rec : db->records()) name(rec.id, rec.path);
    for (const assets::ManifestEntry& e : manifest->entries()) if (db->find(e.id) == nullptr) name(e.id, e.path);
    if (!s.in_window() || named.empty()) {
        for (const auto& [id, full] : named)
            if (renderer::VolumeProfile profile; read_profile(full, profile)) renderer.volumes().bind_profile(id, profile);
        seen = s.volumes_revision();
        return true;
    }
    std::unique_ptr<CommandState>& slot = s.command_state(kVolumeReads);
    if (slot == nullptr) slot = std::make_unique<VolumeReads>();
    auto& reads = static_cast<VolumeReads&>(*slot);
    if (reads.project != s.project_revision()) { reads = VolumeReads{}; reads.project = s.project_revision(); }
    bool all = true;
    for (const auto& [id, full] : named) {
        reads.wanted.insert_or_assign(id, full);
        all = all && reads.read.contains(id);
    }
    // a drag edits faster than the job reads: each read shows, not only the last
    if (all && reads.edits > (seen == ~std::uint64_t{0} ? 0 : seen + 1)) {
        for (const auto& [id, full] : named) if (const auto& profile = reads.read.at(id)) renderer.volumes().bind_profile(id, *profile);
        seen = reads.edits - 1;
    }
    if (seen == s.volumes_revision() || s.background_running(kVolumeReads)) return seen == s.volumes_revision();
    const auto job = std::make_shared<VolumeReads>();
    job->wanted = reads.wanted;
    job->project = reads.project;
    job->edits = s.volumes_revision() + 1;
    std::string refused;
    (void)s.start_background(kVolumeReads, "", [job] {
            for (const auto& [id, full] : job->wanted) {
                renderer::VolumeProfile profile;
                job->read.emplace(id, read_profile(full, profile) ? std::optional(std::move(profile)) : std::nullopt);
            }
        }, [job](Session& now) {
            auto* const kept = static_cast<VolumeReads*>(now.command_state(kVolumeReads).get());
            if (kept == nullptr || kept->project != job->project) return;
            kept->read = std::move(job->read);
            kept->edits = job->edits;
        }, refused);  // refused: the next frame asks again
    return false;
}

JAGE_EDITOR_COMMAND("volume.effects", "Volume Effects", "Asset", "", "lists all post-processing volume effects with their parameters, ranges, enum choices and curves", kNone, &volume_effects_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("volume.get", "Volume Profile Properties", "Asset", "", "reads a volume profile asset (.volume.json) and its active post-processing effects", kVolumePath, &volume_get_cmd, true, false, false, None);
JAGE_EDITOR_COMMAND("volume.inspect", "Inspect Volume Profile", "Asset", "", "shows a post-processing volume profile asset in the Inspector (clears entity selection)", kVolumePath, &volume_inspect_cmd, true, false, false, None);
JAGE_EDITOR_COMMAND("volume.effect.add", "Add Volume Effect", "Asset", "", "adds a post-processing effect override to a volume profile asset as one undo step", kVolumeEffect, &volume_effect_add_cmd, true, false, true, None);
JAGE_EDITOR_COMMAND("volume.effect.remove", "Remove Volume Effect", "Asset", "", "removes a post-processing effect override from a volume profile asset as one undo step", kVolumeEffect, &volume_effect_remove_cmd, true, false, true, None);
JAGE_EDITOR_COMMAND("volume.set", "Set Volume Parameter", "Asset", "", "sets one parameter value, override flag, curve keys or all_overrides on a volume profile asset as one undo step", kVolumeSet, &volume_set_cmd, true, false, true, None);

}  // namespace jage::editor
