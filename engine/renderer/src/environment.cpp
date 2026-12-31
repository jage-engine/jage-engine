// source: own, manual 15 "Environment"
#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/material_types.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "material_slots.hpp"

namespace jage::renderer {
using core::json::Array;
using core::json::Object;
using core::json::Value;

bool SkyboxMaterial::is_skybox_shader(std::string_view shader) noexcept {
    for (const EngineShader& s : engine_shaders()) if (s.kind == EngineShaderKind::Skybox && s.name == shader) return true;
    return false;
}

float SkyboxMaterial::number(std::string_view key) const {
    const auto it = floats.find(std::string(key));
    if (it != floats.end()) return it->second;
    const SkyValue* value = find_sky_value(key);
    return value != nullptr && !value->color ? value->fallback[0] : 0;  // 0: the presenter's _StarAngle, _CloudMode, _CirrusVolume, _CloudsOff, _Seed
}

std::array<float, 4> SkyboxMaterial::color(std::string_view key) const {
    const auto it = colors.find(std::string(key));
    if (it != colors.end()) return it->second;
    const SkyValue* value = find_sky_value(key);
    return value != nullptr && value->color ? value->fallback : std::array<float, 4>{1, 1, 1, 1};
}

Value SkyboxMaterial::to_json() const {
    Object o;
    o.emplace_back("format", Value("jage-material"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(name));
    o.emplace_back("shader", Value(shader));
    Object props;
    for (const auto& [k, v] : floats) props.emplace_back(k, Value(static_cast<double>(v)));
    for (const auto& [k, c] : colors) { Array a; for (const float f : c) a.emplace_back(static_cast<double>(f)); props.emplace_back(k, Value(std::move(a))); }
    o.emplace_back("properties", Value(std::move(props)));
    Object tex;
    for (const auto& [k, v] : textures) tex.emplace_back(k, Value(v));
    o.emplace_back("textures", Value(std::move(tex)));
    return Value(std::move(o));
}

bool SkyboxMaterial::from_json(const Value& v, std::string& error) {
    if (v.type() != core::json::Type::Object) { error = "material: not an object"; return false; }
    if (const Value* f = v.find("format"); f == nullptr || f->type() != core::json::Type::String || f->as_string() != "jage-material") { error = "material: format is not jage-material"; return false; }
    if (core::newer_format(v, "jage-material", error)) return false;
    if (const Value* n = v.find("name"); n != nullptr && n->type() == core::json::Type::String) name = n->as_string();
    if (const Value* s = v.find("shader"); s != nullptr && s->type() == core::json::Type::String) shader = s->as_string();
    if (!is_skybox_shader(shader)) { error = "material: " + shader + " is not a skybox shader"; return false; }
    if (const Value* props = v.find("properties"); props != nullptr && props->type() == core::json::Type::Object) {
        for (const auto& [k, p] : props->as_object()) {
            if (p.type() == core::json::Type::Array) {
                std::array<float, 4> c{0, 0, 0, 1};
                const Array& a = p.as_array();
                for (std::size_t i = 0; i < 4 && i < a.size(); ++i) c[i] = static_cast<float>(a[i].as_double());
                colors[k] = c;
            } else if (p.type() == core::json::Type::Int || p.type() == core::json::Type::Double) {
                floats[k] = static_cast<float>(p.as_double());
            } else if (p.type() == core::json::Type::Bool) {
                floats[k] = p.as_bool() ? 1.0f : 0.0f;
            }
        }
    }
    if (const Value* tex = v.find("textures"); tex != nullptr && tex->type() == core::json::Type::Object)
        for (const auto& [k, t] : tex->as_object()) if (t.type() == core::json::Type::String) textures[k] = t.as_string();
    return true;
}

SkyboxMaterial default_sky() {
    SkyboxMaterial m;
    m.name = "Default-Sky";
    m.shader = std::string(kPhysicalSky);
    return m;
}

namespace {
void copy4(float* out, const std::array<float, 4>& c) { for (int i = 0; i < 4; ++i) out[i] = c[static_cast<std::size_t>(i)]; }
std::uint32_t whole(float v) { return static_cast<std::uint32_t>(std::max(0L, jage::core::saturate_cast<long>(std::round(v)))); }

// the left eye's frame of a stereo image and the six-frame net its aspect names
void panorama_layout(const SkyboxMaterial& m, const SkyInputs& in, GpuSkyParams& p) {
    const std::uint32_t stereo = whole(m.number("stereo"));
    p.shape[0] = 0; p.shape[1] = 0;
    p.shape[2] = stereo == 1 ? 0.5f : 1.0f;  // side by side: the left half
    p.shape[3] = stereo == 2 ? 0.5f : 1.0f;  // over and under: the top half
    if (m.number("span") < 270) p.flags |= kSkyHalf;
    if (m.number("mirror_back") > 0.5f) p.flags |= kSkyMirrorBack;
    p.layout = kSkyLatLong;
    if (m.number("layout") < 0.5f) return;
    float aspect = 6;
    if (const auto it = in.sizes.find("panorama"); it != in.sizes.end() && it->second[1] != 0)
        aspect = static_cast<float>(it->second[0]) * p.shape[2] / (static_cast<float>(it->second[1]) * p.shape[3]);
    if (aspect >= 3.0f) p.layout = kSkyStripAcross;        // 6 by 1
    else if (aspect >= 1.1f) p.layout = kSkyCrossAcross;   // 4 by 3
    else if (aspect >= 0.45f) p.layout = kSkyCrossDown;    // 3 by 4
    else p.layout = kSkyStripDown;                          // 1 by 6
}
}  // namespace

RainShowers::Rows RainShowers::rows(double x, double y, double z) const noexcept {
    constexpr double kExtent = 98304, kPeriod = 24000;  // m, the weather map's window and what the folds repeat after (rain_clouds.slang)
    const auto wrapped = [](double v) { return static_cast<float>(v - kPeriod * std::floor(v / kPeriod)); };
    return {{static_cast<float>(corner[0] - drift[0] - x), static_cast<float>(corner[1] - drift[1] - z), static_cast<float>(1.0 / kExtent), coverage},
            {trail[0], trail[1], static_cast<float>(static_cast<double>(base) - y), from_clouds},
            {wrapped(x + drift[0]), wrapped(z + drift[1]), static_cast<float>(seed), at_camera},
            {0, most_coverage, static_cast<float>(static_cast<double>(highest_base) - y), 0}};
}

GpuSkyParams sky_params(const SkyboxMaterial* m, const SkyInputs& in) {
    GpuSkyParams p;
    p.sun_direction[0] = in.sun_direction[0]; p.sun_direction[1] = in.sun_direction[1]; p.sun_direction[2] = in.sun_direction[2];
    p.sun_direction[3] = in.has_sun ? 1.0f : 0.0f;
    p.sun_irradiance[0] = in.sun_color[0]; p.sun_irradiance[1] = in.sun_color[1]; p.sun_irradiance[2] = in.sun_color[2];
    for (std::uint32_t& s : p.sampler) s = in.sampler;
    if (m == nullptr) {
        for (int i = 0; i < 4; ++i) p.tint[i] = in.clear_color[i];
        return p;
    }
    auto bind = [&](std::size_t at, const MaterialTextureSlot& slot) {
        const std::string name(slot.name);
        const auto t = in.textures.find(name);
        const auto s = in.samplers.find(name);
        p.texture[at] = t == in.textures.end() ? 0u : t->second;
        p.sampler[at] = s == in.samplers.end() ? in.sampler : s->second;
    };
    if (m->shader == kPhysicalSky && m->textures.contains("_SkyView")) {
        // presented by the weather renderer (manual 38, "Rendering"): its vectors by property, all display units
        p.kind = kSkyPhysical;
        bind(0, texture_slot("_SkyView", MaterialFamily::Skybox));
        bind(1, texture_slot("_MilkyWay", MaterialFamily::Skybox));
        auto vec = [&](const char* k, float* out) { const auto it = m->colors.find(k); for (int i = 0; i < 4; ++i) out[i] = it == m->colors.end() ? 0.0f : it->second[static_cast<std::size_t>(i)]; };
        vec("_SunDirection", p.sun_direction);
        p.sun_direction[3] = 1;
        vec("_SunIrradiance", p.sun_irradiance);
        vec("_GroundAlbedo", p.ground);
        vec("_LutSunDirection", p.physical[0]);
        vec("_Camera", p.physical[1]);
        vec("_RenderOrigin", p.render_origin);
        vec("_Cloud", p.physical[2]);
        vec("_CloudShape", p.physical[3]);
        vec("_MoonDirection", p.physical[4]);
        vec("_MoonIrradiance", p.physical[5]);
        vec("_FogLayer", p.physical[6]);
        p.physical[6][2] = m->number("_MoonLit");
        p.physical[6][3] = m->number("_Earthshine");
        vec("_FogLayerView", p.physical[7]);
        vec("_SunDisc", p.physical[8]);
        vec("_Night", p.physical[9]);
        vec("_StarAxis", p.shape);
        if (p.shape[0] == 0 && p.shape[1] == 0 && p.shape[2] == 0) p.shape[1] = 1;
        p.shape[3] = m->number("_StarAngle");
        p.flags = kSkySunDisc | (m->number("_CloudMode") > 0.5f ? kSkyCloudLayer : 0u) | (m->number("_CirrusVolume") > 0.5f ? kSkyCirrusVolume : 0u) |
                  (m->number("_CloudsOff") > 0.5f ? kSkyCloudsOff : 0u);
        if (m->number("_NightSky") > 0.5f) p.flags |= kSkyNight | (m->number("_MilkyWay") > 0.5f ? kSkyMilkyWay : 0u);
        p.seed = whole(m->number("_Seed"));
        // the layer's cells: the weather map the volumetric clouds read (manual 38, "The layer tier")
        bind(2, texture_slot("_CloudMap", MaterialFamily::Skybox));
        vec("_CloudWindow", p.cloud_map);
        if (p.texture[2] == 0 && p.cloud_map[3] < 1.5f) p.cloud_map[3] = 0;
        if (p.cloud_map[3] == 1.0f) {
            vec("_RainPlace", p.rain[0]);
            vec("_RainFall", p.rain[1]);
            vec("_RainFold", p.rain[2]);
            vec("_RainEven", p.rain[3]);
        }
        bind(3, texture_slot("_CloudTile", MaterialFamily::Skybox));
        // the moon's face (manual 38, "The moon apart from its light"): drawn once its texture is in the store
        bind(4, texture_slot("_MoonFace", MaterialFamily::Skybox));
        if (const auto size = in.sizes.find("_MoonFace"); p.texture[4] != 0 && size != in.sizes.end() && size->second[0] != 0) {
            p.flags |= kSkyMoonFace;
            p.layout = size->second[0];
        }
        // the land under the layer and the second layer (manual 38)
        constexpr const char* kLand[7] = {"_CloudLand0", "_CloudLand1", "_CloudLand2", "_CloudLand3", "_CloudLand4", "_CloudLand5", "_CloudLand6"};
        for (std::size_t i = 0; i < 7; ++i) vec(kLand[i], p.cloud_land[i]);
        bind(5, texture_slot("_CloudGround", MaterialFamily::Skybox));
        p.texture[6] = in.cloud_deck;
        p.sampler[6] = in.cloud_deck_sampler;
        p.exposure = m->number("exposure");
        // the presenter's display units to scene units for the bodies, the stars, the band and the layer's light as for the table
        const float k = p.exposure;
        for (int i = 0; i < 3; ++i) { p.sun_irradiance[i] *= k; p.physical[5][i] *= k; p.physical[8][i] *= k; }
        p.physical[3][2] *= k;
        p.physical[9][3] *= k;
        p.physical[7][1] = in.cloud_deck != 0 ? in.cloud_deck_scale * k : 0.0f;
        return p;
    }
    if (m->shader == kPhysicalSky) {
        // authored: the renderer's table for this material and the frame's sun, no clouds, moon or stars
        p.kind = kSkyPhysical;
        p.texture[0] = in.physical_table;
        p.sampler[0] = in.physical_sampler;
        p.physical[0][0] = in.physical_sun[0]; p.physical[0][1] = in.physical_sun[1]; p.physical[0][2] = in.physical_sun[2]; p.physical[0][3] = in.physical_horizon;
        p.physical[1][3] = 1500;
        const float radius = std::clamp(m->number("sun_diameter"), 0.0f, 20.0f) * 3.14159265f / 360.0f;
        p.physical[3][3] = radius;
        for (int i = 0; i < 3; ++i) p.physical[4][i] = -in.physical_sun[i];
        p.physical[4][3] = radius;
        copy4(p.tint, m->color("tint"));
        copy4(p.ground, m->color("ground_albedo"));
        p.shape[1] = 1;
        p.exposure = std::max(m->number("exposure"), 0.0f) * in.physical_illuminance;
        if (in.has_sun && m->number("sun_disc") > 0.5f && radius > 0) p.flags |= kSkySunDisc;
        if (!in.has_sun) {
            for (int i = 0; i < 3; ++i) { p.sun_direction[i] = in.physical_sun[i]; p.sun_irradiance[i] = 0; }
        }
        for (int i = 0; i < 3; ++i) p.physical[8][i] = p.sun_irradiance[i];
        return p;
    }
    copy4(p.tint, m->color("tint"));
    p.exposure = std::max(m->number("exposure"), 0.0f);
    p.rotation = m->number("rotation");
    if (m->shader == kFaceSky) {
        p.kind = kSkyFaces;
        std::size_t face = 0;  // the table's order: +x, -x, +y, -y, +z, -z
        for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.family == MaterialFamily::Skybox && slot_shows_in(s, kFaceSky)) bind(face++, s);
    } else if (m->shader == kCubeSky) {
        p.kind = kSkyCube;
        bind(0, texture_slot("cube", MaterialFamily::Skybox));
    } else if (m->shader == kPanoramaSky) {
        p.kind = kSkyPanorama;
        bind(0, texture_slot("panorama", MaterialFamily::Skybox));
        panorama_layout(*m, in, p);
    } else {
        for (int i = 0; i < 4; ++i) p.tint[i] = in.clear_color[i];
    }
    return p;
}

std::array<float, 3> evaluate_sh(const float sh[7][4], float x, float y, float z) noexcept {
    std::array<float, 3> out{};
    const float b[4] = {x * y, y * z, z * z, z * x};
    for (int c = 0; c < 3; ++c) {
        const float* a = sh[c];
        const float* bb = sh[3 + c];
        const float v = a[0] * x + a[1] * y + a[2] * z + a[3] + bb[0] * b[0] + bb[1] * b[1] + bb[2] * b[2] + bb[3] * b[3] + sh[6][c] * (x * x - y * y);
        out[static_cast<std::size_t>(c)] = std::max(v, 0.0f);
    }
    return out;
}

}  // namespace jage::renderer
