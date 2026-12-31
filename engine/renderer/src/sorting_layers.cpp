// source: own, manual 46 "Sorting layers"
#include "jage/renderer/sorting_layers.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/project_keys.hpp"

namespace jage::renderer {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kSpriteKeys[] = {"sorting_layers", "next_sorting_layer_id", "transparency_sort", "transparency_sort_axis", "new_pictures"};
JAGE_SETTINGS_SECTION("sprites", kSpriteKeys);

constexpr std::string_view kSortNames[] = {"default", "perspective", "orthographic", "custom_axis"};

bool name_ok(std::string_view name) {
    if (name.empty() || name.size() > kMaxSortingLayerName) return false;
    return std::none_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

}  // namespace

std::uint32_t SpriteSettings::rank_of(std::uint32_t id, bool* known) const noexcept {
    for (std::size_t i = 0; i < sorting_layers.size(); ++i) {
        if (sorting_layers[i].id != id) continue;
        if (known != nullptr) *known = true;
        return static_cast<std::uint32_t>(i);
    }
    if (known != nullptr) *known = false;
    return id == 0 ? 0u : rank_of(0);
}

const SortingLayer* SpriteSettings::find(std::uint32_t id) const noexcept {
    for (const SortingLayer& l : sorting_layers) if (l.id == id) return &l;
    return nullptr;
}

std::string_view transparency_sort_name(TransparencySort sort) noexcept { return kSortNames[static_cast<std::size_t>(sort) & 3u]; }

bool parse_sprite_settings(const Value* sprites, SpriteSettings& out, std::string& error) {
    out = SpriteSettings{};
    if (sprites == nullptr || sprites->type() == Type::Null) return true;
    if (sprites->type() != Type::Object) { error = "settings.sprites: an object"; return false; }
    SpriteSettings s;
    if (const Value* layers = sprites->find("sorting_layers")) {
        if (layers->type() != Type::Array) { error = "settings.sprites.sorting_layers: an array of {id, name}"; return false; }
        if (layers->as_array().size() > kMaxSortingLayers) { error = "settings.sprites.sorting_layers: at most 255 layers"; return false; }
        s.sorting_layers.clear();
        for (std::size_t i = 0; i < layers->as_array().size(); ++i) {
            const Value& l = layers->as_array()[i];
            const std::string at = "settings.sprites.sorting_layers[" + std::to_string(i) + "]";
            const Value* id = l.type() == Type::Object ? l.find("id") : nullptr;
            const Value* name = l.type() == Type::Object ? l.find("name") : nullptr;
            if (id == nullptr || id->type() != Type::Int || id->is_unsigned_int() || id->as_int() < 0 || id->as_int() > 0xFFFFFFFFll) { error = at + ".id: a whole number 0 to 4294967295"; return false; }
            if (name == nullptr || name->type() != Type::String || !name_ok(name->as_string())) { error = at + ".name: 1 to 64 bytes without control characters"; return false; }
            SortingLayer layer{static_cast<std::uint32_t>(id->as_int()), name->as_string()};
            for (const SortingLayer& o : s.sorting_layers) {
                if (o.id == layer.id) { error = at + ".id: " + std::to_string(layer.id) + " is listed twice"; return false; }
                if (o.name == layer.name) { error = at + ".name: \"" + layer.name + "\" is listed twice"; return false; }
            }
            s.sorting_layers.push_back(std::move(layer));
        }
        const SortingLayer* def = s.find(0);
        if (def == nullptr) { error = "settings.sprites.sorting_layers: Default (id 0) is always listed"; return false; }
        if (def->name != "Default") { error = "settings.sprites.sorting_layers: id 0 is named Default"; return false; }
    }
    std::uint64_t top = 0;
    for (const SortingLayer& l : s.sorting_layers) top = std::max<std::uint64_t>(top, l.id);
    s.next_sorting_layer_id = top + 1;
    if (const Value* next = sprites->find("next_sorting_layer_id")) {
        if (next->type() != Type::Int || next->is_unsigned_int() || next->as_int() < 1 || next->as_int() > 0x100000000ll) { error = "settings.sprites.next_sorting_layer_id: a whole number 1 to 4294967296"; return false; }
        s.next_sorting_layer_id = std::max(s.next_sorting_layer_id, static_cast<std::uint64_t>(next->as_int()));
    }
    if (const Value* sort = sprites->find("transparency_sort")) {
        const auto it = sort->type() == Type::String ? std::find(std::begin(kSortNames), std::end(kSortNames), sort->as_string()) : std::end(kSortNames);
        if (it == std::end(kSortNames)) { error = "settings.sprites.transparency_sort: default, perspective, orthographic or custom_axis"; return false; }
        s.transparency_sort = static_cast<TransparencySort>(it - std::begin(kSortNames));
    }
    if (const Value* axis = sprites->find("transparency_sort_axis")) {
        float v[3] = {0, 0, 0};
        const bool shaped = axis->type() == Type::Array && axis->as_array().size() == 3;
        for (std::size_t i = 0; shaped && i < 3; ++i) {
            const Value& c = axis->as_array()[i];
            if (!c.is_number() || !std::isfinite(c.as_double()) || std::fabs(c.as_double()) > 1e6) { error = "settings.sprites.transparency_sort_axis: [x, y, z] of finite numbers up to 1e6"; return false; }
            v[i] = static_cast<float>(c.as_double());
        }
        if (!shaped) { error = "settings.sprites.transparency_sort_axis: [x, y, z] of finite numbers up to 1e6"; return false; }
        if (v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f) { error = "settings.sprites.transparency_sort_axis: not [0, 0, 0]"; return false; }
        s.transparency_sort_axis = schema::Vec3{v[0], v[1], v[2]};
    }
    out = std::move(s);
    return true;
}

Value write_sprite_settings(const SpriteSettings& settings) {
    Array layers;
    for (const SortingLayer& l : settings.sorting_layers) {
        Object o;
        o.emplace_back("id", Value(static_cast<std::int64_t>(l.id)));
        o.emplace_back("name", Value(l.name));
        layers.emplace_back(std::move(o));
    }
    Object o;
    o.emplace_back("sorting_layers", Value(std::move(layers)));
    o.emplace_back("next_sorting_layer_id", Value(static_cast<std::int64_t>(settings.next_sorting_layer_id)));
    o.emplace_back("transparency_sort", Value(std::string(transparency_sort_name(settings.transparency_sort))));
    const schema::Vec3& a = settings.transparency_sort_axis;
    o.emplace_back("transparency_sort_axis", Value(Array{Value(static_cast<double>(a.x)), Value(static_cast<double>(a.y)), Value(static_cast<double>(a.z))}));
    return Value(std::move(o));
}

SpriteSettings project_sprite_settings(const Value& project_settings, std::vector<std::string>* issues) {
    SpriteSettings s;
    std::string error;
    const Value* sprites = project_settings.type() == Type::Object ? project_settings.find("sprites") : nullptr;
    if (!parse_sprite_settings(sprites, s, error) && issues != nullptr) issues->push_back("project.json: " + error + "; the default sorting layer and sort apply");
    return s;
}

}  // namespace jage::renderer
