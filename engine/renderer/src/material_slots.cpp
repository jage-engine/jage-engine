// source: own, manual 15 "Texture slots"
#include "material_slots.hpp"

#include <algorithm>
#include <cstdio>

#include "jage/core/docs.hpp"

namespace jage::renderer {
namespace {
bool layer_number(std::string_view text) noexcept {
    if (text.empty() || text.size() > 4 || (text.size() > 1 && text[0] == '0')) return false;
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool names_slot(const MaterialTextureSlot& slot, std::string_view key) noexcept {
    if (slot.count == SlotCount::One) return key == slot.name;
    if (!key.starts_with(slot.name)) return false;
    const std::string_view number = key.substr(slot.name.size());
    if (slot.count == SlotCount::PerGroup) return number.empty() || (number != "0" && layer_number(number));
    return layer_number(number);
}
}  // namespace

const MaterialTextureSlot* find_texture_slot(MaterialFamily family, std::string_view key) noexcept {
    for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.family == family && names_slot(s, key)) return &s;
    return nullptr;
}

const MaterialTextureSlot* find_texture_slot(std::string_view key) noexcept {
    for (const MaterialFamily family : {MaterialFamily::Surface, MaterialFamily::Particles, MaterialFamily::Terrain})
        if (const MaterialTextureSlot* s = find_texture_slot(family, key); s != nullptr) return s;
    return nullptr;
}

std::string slot_key(const MaterialTextureSlot& slot, std::size_t index) {
    const bool bare = slot.count == SlotCount::One || (slot.count == SlotCount::PerGroup && index == 0);
    return bare ? std::string(slot.name) : std::string(slot.name) + std::to_string(index);
}

bool slot_shows_in(const MaterialTextureSlot& slot, std::string_view shader) noexcept {
    return !shader.empty() && std::find(slot.shaders.begin(), slot.shaders.end(), shader) != slot.shaders.end();
}

bool slot_in_use(const MaterialTextureSlot& slot, const MaterialAsset& asset, std::uint32_t flags) noexcept {
    if (slot.family == MaterialFamily::Skybox) return slot_shows_in(slot, asset.shader);
    const bool specular = (flags & (kSpecularWorkflow | kSimpleLit)) != 0;
    switch (slot.use) {
        case SlotUse::Always: return true;
        case SlotUse::MetallicWorkflow: return !specular;
        case SlotUse::SpecularWorkflow: return specular;
        case SlotUse::ClearCoat: return (flags & kClearCoat) != 0;
        case SlotUse::Skin: return asset.surface.skin;
        case SlotUse::OpaqueLit: return (flags & (kUnlit | kTransparent)) == 0;
        case SlotUse::SixWay: return asset.shader == "ParticlesLit" && asset.particle.six_way;
    }
    return false;
}

const SkyValue* find_sky_value(std::string_view name) noexcept {
    for (const SkyValue& v : kSkyValues) if (v.name == name) return &v;
    return nullptr;
}

bool sky_value_in(const SkyValue& value, std::string_view shader) noexcept {
    if (value.shaders[0].empty()) return SkyboxMaterial::is_skybox_shader(shader);
    return !shader.empty() && std::find(value.shaders.begin(), value.shaders.end(), shader) != value.shaders.end();
}

std::string_view property_field(std::string_view name) noexcept {
    for (const PropertyAlias& a : kPropertyAliases) if (a.alias == name) return a.field;
    return name;
}

namespace {
void append_code(std::string& out, std::string_view text) { out += "`"; out += text; out += "`"; }

template <std::size_t N>
void append_names(std::string& out, const std::array<std::string_view, N>& names) {
    bool first = true;
    for (const std::string_view n : names) {
        if (n.empty()) break;
        if (!first) out += ", ";
        append_code(out, n);
        first = false;
    }
}

// "_BaseMap"; "_Splat0", "_Splat1", ..; "_Control", "_Control1", ..
void append_keys(std::string& out, const MaterialTextureSlot& slot) {
    append_code(out, slot_key(slot, 0));
    if (slot.count == SlotCount::One) return;
    out += ", ";
    append_code(out, slot_key(slot, 1));
    out += ", ..";
}

void append_slots(std::string& out, MaterialFamily family) {
    out += "| Texture slot | Shaders | Holds | Channels | Colour space | Without a texture |\n|---|---|---|---|---|---|\n";
    for (const MaterialTextureSlot& s : kMaterialTextureSlots) {
        if (s.family != family) continue;
        out += "| ";
        append_keys(out, s);
        out += " | ";
        append_names(out, s.shaders);
        for (const std::string_view text : {s.holds, s.channels, s.srgb ? std::string_view("sRGB") : std::string_view("linear"), s.without}) { out += " | "; out += text; }
        out += " |\n";
    }
}

std::string number_text(float v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", static_cast<double>(v));
    return text;
}

void append_sky_values(std::string& out) {
    out += "| Property | Shaders | Default | What it does |\n|---|---|---|---|\n";
    for (const SkyValue& v : kSkyValues) {
        out += "| ";
        append_code(out, v.name);
        out += " | ";
        if (v.shaders[0].empty()) out += "every sky"; else append_names(out, v.shaders);
        out += " | " + number_text(v.fallback[0]);
        if (v.color) for (std::size_t i = 1; i < v.fallback.size(); ++i) out += ", " + number_text(v.fallback[i]);
        out += " | ";
        out += v.doc;
        out += " |\n";
    }
}

void append_materials(std::string& out) {
    out += "# Material reference\n\n"
           "Generated by `jage docs` from the tables the renderer reads; do not edit.\n\n"
           "A material file names its shader and holds its values under `properties` and its textures under `textures`. `jage assets scan` names every key the shader does not know.\n\n"
           "The colour space of a slot counts for a texture whose import settings do not state `srgb`. A terrain layer and a decal always read the one of the table, and a sky picture of more than 8 bits a channel is linear.\n\n"
           "## Shaders\n\n| Shader | Properties | Texture slots |\n|---|---|---|\n";
    for (const std::string_view shader : material_shaders()) {
        const MaterialFamily family = material_family(shader);
        out += "| ";
        append_code(out, shader);
        const std::string type(material_schema_type(family));
        if (family == MaterialFamily::Skybox) out += " | [The skies](#the-skies) | ";
        else {
            std::string anchor = type;
            std::transform(anchor.begin(), anchor.end(), anchor.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
            out += " | [" + type + "](components.md#" + anchor + ") | ";
        }
        bool any = false;
        for (const MaterialTextureSlot& s : kMaterialTextureSlots) {
            if (s.family != family || !slot_shows_in(s, shader)) continue;
            if (any) out += ", ";
            append_keys(out, s);
            any = true;
        }
        out += any ? " |\n" : "none |\n";
    }
    const std::pair<MaterialFamily, std::string_view> sections[] = {{MaterialFamily::Surface, "Surfaces"}, {MaterialFamily::Particles, "Particles"}, {MaterialFamily::Terrain, "The terrain"},
                                                                    {MaterialFamily::Decal, "The decal"}, {MaterialFamily::Skybox, "The skies"}};
    for (const auto& [family, title] : sections) {
        out += "\n## " + std::string(title) + "\n\n";
        if (family == MaterialFamily::Skybox) { append_sky_values(out); out += "\n"; }
        append_slots(out, family);
    }
}
}  // namespace

JAGE_DOCS_SECTION("materials.md", &append_materials);

}  // namespace jage::renderer
