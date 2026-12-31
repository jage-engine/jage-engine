// A texture's sampler state by its import settings (manual chapter 10, "Sampler settings").
#include <algorithm>
#include <cmath>
#include <string>

#include "jage_texture_keys.hpp"
#include "jage/assets/texture.hpp"

namespace jage::assets {

std::string_view texture_filter_name(TextureFilter f) noexcept {
    switch (f) {
        case TextureFilter::Point: return "point";
        case TextureFilter::Trilinear: return "trilinear";
        default: return "bilinear";
    }
}

std::string_view texture_wrap_name(TextureWrap w) noexcept {
    switch (w) {
        case TextureWrap::Clamp: return "clamp";
        case TextureWrap::Mirror: return "mirror";
        case TextureWrap::MirrorOnce: return "mirror_once";
        default: return "repeat";
    }
}

bool parse_anisotropic_filtering(std::string_view name, AnisotropicFiltering& out) noexcept {
    if (name == "disable") out = AnisotropicFiltering::Disable;
    else if (name == "enable") out = AnisotropicFiltering::Enable;
    else if (name == "force") out = AnisotropicFiltering::ForceEnable;
    else return false;
    return true;
}

std::string_view anisotropic_filtering_name(AnisotropicFiltering a) noexcept {
    switch (a) {
        case AnisotropicFiltering::Disable: return "disable";
        case AnisotropicFiltering::ForceEnable: return "force";
        default: return "enable";
    }
}

std::uint32_t effective_anisotropy(const SamplerSettings& s, AnisotropicFiltering mode) noexcept {
    if (s.filter == TextureFilter::Point) return 1;
    switch (mode) {
        case AnisotropicFiltering::Disable: return 1;
        case AnisotropicFiltering::ForceEnable: return s.aniso == 0 ? 1u : std::clamp<std::uint32_t>(s.aniso, 9, 16);
        default: return std::clamp<std::uint32_t>(s.aniso, 1, 16);
    }
}

bool parse_sampler_settings(const core::json::Value& v, SamplerSettings& out, std::string& error) {
    using core::json::Type;
    if (v.type() != Type::Object) return true;
    if (const core::json::Value* f = v.find(texture_keys::filter_mode)) {
        const std::string name = f->type() == Type::String ? f->as_string() : std::string();
        if (name == "point") out.filter = TextureFilter::Point;
        else if (name == "bilinear") out.filter = TextureFilter::Bilinear;
        else if (name == "trilinear") out.filter = TextureFilter::Trilinear;
        else { error = "filter_mode must be point, bilinear or trilinear"; return false; }
    }
    if (const core::json::Value* a = v.find(texture_keys::aniso_level)) {
        if (!texture_keys::whole_number(*a, 16, out.aniso)) { error = "aniso_level must be an integer 0..16"; return false; }
    }
    if (const core::json::Value* b = v.find(texture_keys::mip_bias)) {
        if ((b->type() != Type::Double && b->type() != Type::Int) || !std::isfinite(b->as_double()) || b->as_double() < -16.0 || b->as_double() > 16.0) { error = "mip_bias must be a number -16..16"; return false; }
        out.mip_bias = static_cast<float>(b->as_double());
    }
    auto wrap = [&](const char* key, TextureWrap& field) {
        const core::json::Value* w = v.find(key);
        if (w == nullptr) return true;
        const std::string name = w->type() == Type::String ? w->as_string() : std::string();
        if (name == "repeat") field = TextureWrap::Repeat;
        else if (name == "clamp") field = TextureWrap::Clamp;
        else if (name == "mirror") field = TextureWrap::Mirror;
        else if (name == "mirror_once") field = TextureWrap::MirrorOnce;
        else { error = std::string(key) + " must be repeat, clamp, mirror or mirror_once"; return false; }
        return true;
    };
    return wrap(texture_keys::wrap_u, out.wrap_u) && wrap(texture_keys::wrap_v, out.wrap_v) && wrap(texture_keys::wrap_w, out.wrap_w);
}

bool parse_alpha_source(const core::json::Value& v, AlphaSource& out, std::string& error) {
    out = AlphaSource::Input;
    if (v.type() != core::json::Type::Object) return true;
    const core::json::Value* a = v.find(texture_keys::alpha_source);
    if (a == nullptr) return true;
    const std::string name = a->type() == core::json::Type::String ? a->as_string() : std::string();
    if (name == "input") out = AlphaSource::Input;
    else if (name == "none") out = AlphaSource::None;
    else if (name == "grayscale") out = AlphaSource::GrayScale;
    else { error = "alpha_source must be input, none or grayscale"; return false; }
    return true;
}

void write_alpha_source(AlphaSource source, core::json::Object& o) {
    std::erase_if(o, [](const auto& kv) { return kv.first == "alpha_source"; });
    if (source == AlphaSource::None) o.emplace_back("alpha_source", core::json::Value(std::string("none")));
    else if (source == AlphaSource::GrayScale) o.emplace_back("alpha_source", core::json::Value(std::string("grayscale")));
}

// source: own, manual 10 "Alpha source"
void apply_alpha_source(Image& img, AlphaSource source) noexcept {
    if (source == AlphaSource::Input || img.format != PixelFormat::RGBA8) return;
    for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) {
        std::uint8_t alpha = 255;
        if (source == AlphaSource::GrayScale) {
            // A grey mask keeps its byte exactly. Round down so a partial step adds no coverage.
            const unsigned total = static_cast<unsigned>(img.pixels[i]) + img.pixels[i + 1] + img.pixels[i + 2];
            alpha = static_cast<std::uint8_t>(total / 3u);
        }
        img.pixels[i + 3] = alpha;
    }
}

void write_sampler_settings(const SamplerSettings& s, core::json::Object& o, bool include_defaults) {
    const SamplerSettings d;
    const std::string_view keys[] = {"filter_mode", "aniso_level", "mip_bias", "wrap_u", "wrap_v", "wrap_w"};
    std::erase_if(o, [&](const auto& kv) { return std::find(std::begin(keys), std::end(keys), kv.first) != std::end(keys); });
    if (include_defaults || s.filter != d.filter) o.emplace_back("filter_mode", core::json::Value(std::string(texture_filter_name(s.filter))));
    if (include_defaults || s.aniso != d.aniso) o.emplace_back("aniso_level", core::json::Value(static_cast<std::int64_t>(s.aniso)));
    if (include_defaults || s.mip_bias != d.mip_bias) o.emplace_back("mip_bias", core::json::Value(static_cast<double>(s.mip_bias)));
    if (include_defaults || s.wrap_u != d.wrap_u) o.emplace_back("wrap_u", core::json::Value(std::string(texture_wrap_name(s.wrap_u))));
    if (include_defaults || s.wrap_v != d.wrap_v) o.emplace_back("wrap_v", core::json::Value(std::string(texture_wrap_name(s.wrap_v))));
    if (include_defaults || s.wrap_w != d.wrap_w) o.emplace_back("wrap_w", core::json::Value(std::string(texture_wrap_name(s.wrap_w))));
}

}  // namespace jage::assets
