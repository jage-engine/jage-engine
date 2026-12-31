// source: own, manual 15 "Light cookies"

// Light cookies and IES profiles (manual 15): the second record of a light that reads one, behind the light table's lights.
#include "jage/renderer/light_functions.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

#include "shader_internal.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {

bool light_functions_capable(const rhi::Device& device) noexcept {
    return device.capabilities().binding != rhi::BindingModel::TextureSlots && !shaders::profile_rules(shaders::default_profile()).low_variant;
}

namespace {
// an asset reference that names something: hex digits that are not all 0
bool names_asset(const core::json::Value* ref) {
    return ref != nullptr && ref->type() == core::json::Type::String && ref->as_string().find_first_not_of('0') != std::string::npos;
}
bool shaped_lamp(const core::json::Value& light) {
    const core::json::Value* kind = light.find("kind");
    const std::string_view k = kind != nullptr && kind->type() == core::json::Type::String ? std::string_view(kind->as_string()) : std::string_view("Point");
    return (k == "Spot" && names_asset(light.find("cookie"))) || (k != "Directional" && names_asset(light.find("profile")));
}
bool shaping_override(std::string_view path, const core::json::Value& value) { return (path.ends_with("Light/cookie") || path.ends_with("Light/profile")) && names_asset(&value); }
}  // namespace

bool has_shaped_lamps(const core::json::Value& document) {
    if (document.type() == core::json::Type::Array) return std::ranges::any_of(document.as_array(), [](const core::json::Value& v) { return has_shaped_lamps(v); });
    if (document.type() != core::json::Type::Object) return false;
    return std::ranges::any_of(document.as_object(), [](const auto& member) {
        const auto& [name, value] = member;
        return (name == "Light" && value.type() == core::json::Type::Object && shaped_lamp(value)) || shaping_override(name, value) || has_shaped_lamps(value);
    });
}

bool has_shaped_lamps(const scene::Document& document) {
    for (const scene::LocalId id : document.all()) {
        const scene::Entity* e = document.find(id);
        if (e == nullptr) continue;
        if (const auto light = e->components.find("Light"); light != e->components.end() && shaped_lamp(light->second)) return true;
    }
    return false;
}

std::string plain_lamps_text(std::span<const std::string> documents, std::string_view targets) {
    std::string named;
    for (std::size_t i = 0; i < std::min<std::size_t>(documents.size(), 3); ++i) named += (named.empty() ? "" : ", ") + documents[i];
    if (documents.size() > 3) named += " and " + std::to_string(documents.size() - 3) + " more";
    return "lamps in " + named + " carry a light cookie or an IES profile. Not drawn with " + std::string(targets) + ": they shine there as plain lamps of their intensity (manual 15)";
}

std::uint32_t light_function_record(float kind_word) noexcept {
    const float fraction = kind_word - std::floor(kind_word);
    return static_cast<std::uint32_t>(fraction * kLightFunctionSteps + 0.5f);
}

bool decode_light_cookie(std::span<const std::uint8_t> file, std::vector<assets::Image>& mips, std::string& error) {
    assets::Image image;
    if (!assets::decode_image_rgba8(file, image, error)) return false;
    if (image.width == 0 || image.height == 0) { error = "the image holds no texel"; return false; }
    image.srgb = false;
    mips = assets::build_mips(image, assets::TextureRole::Mask, kLightCookieMaxSide);
    if (mips.empty()) { error = "the image gave no mip chain"; return false; }
    return true;
}

std::string light_cookie_key(std::string_view path) { return "light-cookie:" + std::string(path); }

bool bind_light_cookie(Renderer& renderer, std::uint64_t asset_id, std::string_view path, std::span<const assets::Image> mips, Renderer::AssetOwner owner) {
    if (asset_id == 0) return false;
    const std::string key = light_cookie_key(path);
    TextureStore::TouchLog touched;
    renderer.textures().set_touch_log(&touched);
    const bool held = renderer.textures().find_offered(key) != 0 || (!mips.empty() && renderer.textures().add_mips(key, mips, rhi::BindlessResidency::Global) != 0);
    renderer.textures().set_touch_log(nullptr);
    if (!held) return false;
    renderer.bind_light_cookie(asset_id, key);
    renderer.own_asset(asset_id, owner);
    renderer.own_asset_textures(asset_id, touched, owner);
    return true;
}

std::string light_profile_key(std::string_view path) { return "light-profile:" + std::string(path); }

assets::Image light_profile_table(const assets::LightProfile& profile) {
    assets::Image table;
    table.width = profile.columns;
    table.height = profile.rows;
    table.format = assets::PixelFormat::RGBA32F;
    table.srgb = false;
    table.channels = 1;
    table.pixels.resize(profile.shape.size() * 16);
    for (std::size_t i = 0; i < profile.shape.size(); ++i) {
        const float texel[4] = {profile.shape[i], profile.shape[i], profile.shape[i], 1.0f};
        std::memcpy(table.pixels.data() + i * 16, texel, 16);
    }
    return table;
}

bool bind_light_profile(Renderer& renderer, std::uint64_t asset_id, std::string_view path, const assets::LightProfile& profile, Renderer::AssetOwner owner) {
    if (asset_id == 0 || profile.columns == 0 || profile.rows != assets::kLightProfileRows || profile.shape.size() != static_cast<std::size_t>(profile.columns) * profile.rows) return false;
    const std::string key = light_profile_key(path);
    TextureStore::TouchLog touched;
    renderer.textures().set_touch_log(&touched);
    std::uint32_t index = renderer.textures().find_offered(key);
    if (index == 0) index = renderer.textures().add_image(key, light_profile_table(profile), true, rhi::BindlessResidency::Global);
    renderer.textures().set_touch_log(nullptr);
    if (index == 0) return false;
    renderer.bind_light_profile(asset_id, key, profile.columns, profile.integral);
    renderer.own_asset(asset_id, owner);
    renderer.own_asset_textures(asset_id, touched, owner);
    return true;
}

bool load_light_profile(Renderer& renderer, std::uint64_t asset_id, std::string_view path, std::span<const std::uint8_t> file, Renderer::AssetOwner owner, std::string& error) {
    assets::LightProfile profile;
    if (!assets::parse_light_profile(std::string_view(reinterpret_cast<const char*>(file.data()), file.size()), path, profile, error)) return false;
    if (bind_light_profile(renderer, asset_id, path, profile, owner)) return true;
    error = std::string(path) + ": the profile's table did not upload";
    return false;
}

Renderer::LightSource Renderer::light_source(std::string_view key) const {
    LightSource out;
    const std::uint32_t index = textures_->find(key);
    const rhi::TextureHandle texture = index != 0 ? textures_->texture(key) : rhi::TextureHandle{};
    if (!texture.valid()) return out;
    const std::uint32_t alias = device_.bindless_alias(index, rhi::kBindlessGlobalWindow);
    if (alias == rhi::kInvalidBindless) return out;
    const rhi::TextureDesc desc = device_.texture_desc(texture);
    out.texture = texture;
    out.index = alias;
    out.width = std::max(desc.width, 1u); out.height = std::max(desc.height, 1u); out.levels = std::max(desc.mips, 1u);
    return out;
}

Renderer::LightProfileTable Renderer::light_profile(std::uint64_t id) {
    LightProfileTable out;
    if (id == 0) return out;
    const auto it = light_profiles_.find(id);
    if (it == light_profiles_.end() || textures_->find(it->second.key) == 0) {
        if (asset_binder_) note_missed(id, MissedAsset::LightProfile);
        else note_missing_part(id, kLightProfilePart);
        return out;
    }
    out.source = light_source(it->second.key);
    out.columns = static_cast<float>(it->second.columns);
    out.integral = it->second.integral;
    return out;
}

Renderer::LightSource Renderer::light_cookie(std::uint64_t id) {
    if (id == 0) return LightSource{};
    std::string key;
    if (const auto it = light_cookies_.find(id); it != light_cookies_.end()) key = it->second;
    if (key.empty() || textures_->find(key) == 0) key = asset_texture_key(id);
    if (key.empty() || textures_->find(key) == 0) key = texture_reference(id);
    if (textures_->find(key) == 0) {
        if (asset_binder_) note_missed(id, MissedAsset::LightCookie);
        else note_missing_part(id, kLightCookiePart);
        return LightSource{};
    }
    LightSource out = light_source(key);
    if (const auto it = runtime_textures_.find(id); it != runtime_textures_.end()) { out.revision = it->second.uploads; out.live = it->second.drawable; }
    out.live = out.live || render_textures_.contains(id);
    return out;
}

void Renderer::append_light_functions() {
    stats_.light_functions = stats_.light_functions_plain = stats_.light_layers_drawn = 0;
    light_arrays_word_ = 0;
    if (!light_functions_capable(device_)) return;
    struct Lamp { std::size_t light; LightSource cookie; LightProfileTable profile; std::uint32_t wanted[2]; };
    std::vector<Lamp> lamps;
    const std::size_t count = std::min<std::size_t>(lights_.size(), stats_.lights);
    for (std::size_t i = 0; i < count; ++i) {
        const ExtractedLight& l = lights_[i];
        light_records_[i * 16 + 7] = static_cast<float>(l.light.kind);
        if (l.light.kind == LightKind::Directional) continue;
        Lamp lamp{i, l.light.kind == LightKind::Spot ? light_cookie(l.light.cookie.id) : LightSource{}, light_profile(l.light.profile.id), {kNoLightLayer, kNoLightLayer}};
        if (lamp.cookie.index != 0 || lamp.profile.source.index != 0) lamps.push_back(std::move(lamp));
    }
    if (lamps.empty() || !light_layers_ready()) { stats_.light_functions_plain = static_cast<std::uint32_t>(lamps.size()); return; }
    LightLayers& s = *light_layers_;
    ++s.serial;
    s.cookies.wanted.clear(); s.profiles.wanted.clear();
    for (Lamp& lamp : lamps) { lamp.wanted[0] = want_light_layer(s.cookies, lamp.cookie); lamp.wanted[1] = want_light_layer(s.profiles, lamp.profile.source); }
    settle_light_layers(s.cookies, true, s.serial);
    settle_light_layers(s.profiles, false, s.serial);
    light_arrays_word_ = s.cookies.index | s.profiles.index << 16;
    const auto layer_of = [](const LightArray& a, std::uint32_t wanted) { return wanted != kNoLightLayer ? a.layers[wanted] : kNoLightLayer; };
    for (const Lamp& lamp : lamps) {
        const ExtractedLight& l = lights_[lamp.light];
        const std::uint32_t cookie = layer_of(s.cookies, lamp.wanted[0]), profile = layer_of(s.profiles, lamp.wanted[1]);
        const std::size_t at = light_records_.size() / 16;
        if ((lamp.cookie.index != 0 && cookie == kNoLightLayer) || (lamp.profile.source.index != 0 && profile == kNoLightLayer) || at >= kLightTableRecords) ++stats_.light_functions_plain;
        if ((cookie == kNoLightLayer && profile == kNoLightLayer) || at >= kLightTableRecords) continue;
        const schema::Vec3 right = scene::normalize(scene::cross(l.direction, l.up));
        const double half = static_cast<double>(std::clamp(l.light.spot_angle, 1.0f, 179.0f)) * 3.14159265358979323846 / 360.0;
        const float size = std::isfinite(l.light.cookie_size) ? std::clamp(l.light.cookie_size, 0.01f, 100.0f) : 1.0f;
        // light_function in common.slang; the last word of the third row only names the cookie's texture for the lamps in the fog, which redraw what changed
        const float rec[16] = {right.x, right.y, right.z, static_cast<float>(0.5 / (core::detmath::tan(half) * static_cast<double>(size))), l.up.x, l.up.y, l.up.z, 0.0f,
                               cookie != kNoLightLayer ? static_cast<float>(cookie + 1) : 0.0f, static_cast<float>(light_layer_first_level(s.cookies.shape.width, std::max(lamp.cookie.width, lamp.cookie.height))),
                               static_cast<float>(s.cookies.shape.width), static_cast<float>(lamp.cookie.index),
                               profile != kNoLightLayer ? static_cast<float>(profile + 1) : 0.0f, profile != kNoLightLayer ? 1.0f / static_cast<float>(s.profiles.shape.width) : 1.0f, lamp.profile.columns,
                               profile != kNoLightLayer ? static_cast<float>(light_profile_factor(l.light, lamp.profile.integral)) : 1.0f};
        light_records_.insert(light_records_.end(), rec, rec + 16);
        light_records_[lamp.light * 16 + 7] += static_cast<float>(at) / kLightFunctionSteps;
        ++stats_.light_functions;
    }
    if (stats_.light_functions_plain == 0 || std::exchange(s.said, true)) return;
    core::emit(core::Severity::Warning, "renderer", std::to_string(stats_.light_functions_plain) + " lamps shine without their cookie or IES profile: a camera reads at most " + std::to_string(kLightArrayLayers) +
                                                        " cookies, as many profiles and " + std::to_string(kLightTableRecords) + " light records (manual 15)");
}

}  // namespace jage::renderer
