// source: own, manual 15 "Names a shader does not know"
#include "jage/renderer/material_names.hpp"

#include <algorithm>
#include <limits>
#include <span>

#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/material.hpp"

#include "material_slots.hpp"

namespace jage::renderer {
namespace {
using core::json::Type;
using core::json::Value;
namespace sg = shadergraph;

enum class Side : std::uint8_t { Property, Texture };

// What one shader reads. The names of a struct inside the properties are asked of its own type.
struct Shader {
    std::string label;  // "shader Lit", "shader graph shaders/water.shadergraph.json"
    std::string name;   // a built-in shader's name, empty for a graph
    std::vector<std::string> properties, textures;
};

struct Unknown {
    std::string name;
    Side side = Side::Property;
    const schema::Type* inside = nullptr;  // the struct that lacks it, null for the shader itself
};

const schema::Field* field_of(const schema::Type& type, std::string_view name) {
    for (const schema::Field& f : type.fields) if (f.name == name) return &f;
    return nullptr;
}

Shader built_in(std::string_view name) {
    Shader s;
    s.label = "shader " + std::string(name);
    s.name = std::string(name);
    const MaterialFamily family = material_family(name);
    if (const schema::Type* t = material_property_type(family); t != nullptr) for (const schema::Field& f : t->fields) s.properties.emplace_back(f.name);
    if (family == MaterialFamily::Skybox) for (const SkyValue& v : kSkyValues) if (sky_value_in(v, name)) s.properties.emplace_back(v.name);
    for (const MaterialTextureSlot& t : kMaterialTextureSlots)
        if (t.family == family && (family != MaterialFamily::Skybox || slot_shows_in(t, name))) s.textures.push_back(slot_key(t, 0));
    return s;
}

bool has_property(const Shader& s, std::string_view name) { return std::find(s.properties.begin(), s.properties.end(), name) != s.properties.end(); }

bool has_texture(const Shader& s, std::string_view name) {
    if (std::find(s.textures.begin(), s.textures.end(), name) != s.textures.end()) return true;
    if (s.name.empty()) return false;
    const MaterialTextureSlot* slot = find_texture_slot(material_family(s.name), name);
    return slot != nullptr && slot->count != SlotCount::One;
}

bool has(const Shader& s, Side side, std::string_view name) { return side == Side::Property ? has_property(s, name) : has_texture(s, name); }

Shader of_graph(const sg::Graph& graph, const std::string& reference) {
    Shader s;
    s.label = "shader graph " + reference;
    for (const sg::Property& p : graph.properties) {
        const bool texture = p.type == sg::PropertyType::Texture2D || p.type == sg::PropertyType::Texture2DArray || p.type == sg::PropertyType::Texture3D || p.type == sg::PropertyType::Cubemap;
        (texture ? s.textures : s.properties).push_back(p.reference);
        if (texture) s.properties.push_back(p.reference + "_ST");
    }
    for (const sg::Keyword& k : graph.keywords) s.properties.push_back(k.reference);
    for (const std::string_view option : sg::material_option_names()) s.properties.emplace_back(option);
    return s;
}

struct Nearest { std::string name; std::size_t distance = std::numeric_limits<std::size_t>::max(); };

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return out;
}

// A name that is part of a known one ("_Color" in "_BaseColor") is one step away, else the edit distance without case.
template <typename Names>
Nearest closest(std::string_view name, const Names& known) {
    Nearest best;
    const std::string key = lower(name);
    const std::string_view stem = std::string_view(key).substr(std::min(key.find_first_not_of('_'), key.size()));
    for (const auto& k : known) {
        const std::string candidate = lower(k);
        const std::size_t d = candidate == key ? 0 : stem.size() >= 4 && candidate.find(stem) != std::string::npos ? 1 : core::edit_distance(key, candidate);
        if (d < best.distance) best = Nearest{std::string(k), d};
    }
    return best;
}

Nearest closest(const Shader& s, const Unknown& u) {
    if (u.inside != nullptr) {
        std::vector<std::string_view> fields;
        for (const schema::Field& f : u.inside->fields) fields.push_back(f.name);
        return closest(u.name, fields);
    }
    if (u.side == Side::Property) {
        if (const std::string_view field = property_field(u.name); field != u.name && has_property(s, field)) return Nearest{std::string(field), 1};
        return closest(u.name, s.properties);
    }
    // "_Splt3" is near "_Splat3", not "_Splat0"
    const std::size_t digits = u.name.find_last_not_of("0123456789") + 1;
    if (s.name.empty() || digits == u.name.size()) return closest(u.name, s.textures);
    std::vector<std::string> keys;
    for (const MaterialTextureSlot& t : kMaterialTextureSlots) {
        if (t.family != material_family(s.name)) continue;
        std::string key(t.name);
        if (t.count != SlotCount::One) key += u.name.substr(digits);
        keys.push_back(find_texture_slot(t.family, key) != nullptr ? std::move(key) : slot_key(t, 0));
    }
    return closest(u.name, keys);
}

// the first built-in shader that has the name
std::string_view other_shader(const Unknown& u) {
    if (u.inside != nullptr) return {};
    for (const std::string_view name : material_shaders()) if (has(built_in(name), u.side, u.name)) return name;
    return {};
}

void note(std::vector<Unknown>& out, std::string_view name, Side side, const schema::Type* inside) {
    if (std::none_of(out.begin(), out.end(), [&](const Unknown& u) { return u.name == name && u.side == side; })) out.push_back(Unknown{std::string(name), side, inside});
}

// the fields of a struct among the properties: one object, or a list of them
void inner_names(const schema::Type& type, const Value& value, std::vector<Unknown>& out) {
    if (value.type() == Type::Array) { for (const Value& element : value.as_array()) inner_names(type, element, out); return; }
    if (value.type() != Type::Object) return;
    for (const auto& [key, inner] : value.as_object()) {
        const schema::Field* f = field_of(type, key);
        if (f == nullptr) { if (key != "$v") note(out, key, Side::Property, &type); continue; }
        if (const schema::Type* t = material_property_type(f->type); t != nullptr) inner_names(*t, inner, out);
    }
}

std::vector<Unknown> unknown_names(const Shader& s, const Value& material) {
    std::vector<Unknown> out;
    const schema::Type* type = s.name.empty() ? nullptr : material_property_type(material_family(s.name));
    if (const Value* properties = material.find("properties"); properties != nullptr && properties->type() == Type::Object)
        for (const auto& [key, value] : properties->as_object()) {
            if (!has_property(s, key)) { if (key != "$v") note(out, key, Side::Property, nullptr); continue; }
            const schema::Field* f = type != nullptr ? field_of(*type, key) : nullptr;
            if (const schema::Type* inner = f != nullptr ? material_property_type(f->type) : nullptr; inner != nullptr) inner_names(*inner, value, out);
        }
    if (const Value* textures = material.find("textures"); textures != nullptr && textures->type() == Type::Object)
        for (const auto& [key, value] : textures->as_object()) if (!has_texture(s, key)) note(out, key, Side::Texture, nullptr);
    return out;
}

std::vector<std::string> issues_of(const Shader& s, const Value& material) {
    std::vector<std::string> out;
    std::string elsewhere;
    for (const Unknown& u : unknown_names(s, material)) {
        const bool property = u.side == Side::Property;
        const std::string quoted = "\"" + u.name + "\"";
        const std::string head = std::string(property ? "unknown property " : "unknown texture slot ") + quoted + " of " + s.label + ", ignored: ";
        if (!s.name.empty() && material_family(s.name) == MaterialFamily::Skybox) {
            std::string names = head + "properties:";
            for (const auto& name : s.properties) names += " " + name;
            names += ", textures:";
            for (const auto& name : s.textures) names += " " + name;
            out.push_back(std::move(names));
            continue;
        }
        if (u.inside == nullptr && has(s, property ? Side::Texture : Side::Property, u.name)) {
            out.push_back(head + (property ? "it is a texture slot and belongs under \"textures\"" : "it is a property and belongs under \"properties\""));
            continue;
        }
        const Nearest nearest = closest(s, u);
        if (nearest.distance > 2)
            if (const std::string_view other = other_shader(u); !other.empty()) { elsewhere += (elsewhere.empty() ? "" : ", ") + quoted + " (" + std::string(other) + ")"; continue; }
        out.push_back(head + (nearest.name.empty() ? std::string(property ? "it has no properties" : "it has no texture slots") : "the closest known name is \"" + nearest.name + "\""));
    }
    // what a change of the shader left behind: one line, however many they are
    if (!elsewhere.empty()) out.push_back("names of other shaders, ignored by " + s.label + ": " + elsewhere);
    return out;
}

std::string graph_of(const Value& material) {
    const Value* ref = material.find("graph");
    return ref != nullptr && ref->type() == Type::String ? ref->as_string() : std::string();
}

std::string_view folder_of(const assets::ImportInput& in) { return std::string_view(in.path).substr(0, in.path.size() - std::min(in.path.size(), in.relative.size())); }

// The import of a material file: the names, and the graph it read as a dependency, there or not.
void check_material_file(const Value& material, const assets::ImportInput& in, assets::ImportOutput& out) {
    const std::string_view assets_dir = folder_of(in);
    if (material_json_kind(material) == MaterialJsonKind::Graph) {
        const std::string reference = graph_of(material);
        std::string folded, path, why;
        if (!reference.empty() && platform::fold_relative(reference, folded, why)) {
            std::vector<std::uint8_t> bytes;
            const bool there = resolve_material_graph_path(assets_dir, reference, path, why) && platform::read_file(path, bytes);
            out.dependencies.push_back(folded);
            out.dependency_hashes.push_back({folded, assets::DependencyObservation::Mode::Content, there, there ? core::sha256(bytes) : core::Sha256{}});
        }
    }
    for (std::string& issue : material_name_issues(material, assets_dir)) out.warnings.push_back(std::move(issue));
}

void add_fields(const schema::Type& type, std::uint64_t& h) {
    h = core::hash_combine(h, core::fnv1a64(type.name));
    for (const schema::Field& f : type.fields) {
        h = core::hash_combine(h, core::fnv1a64(f.name));
        if (const schema::Type* inner = material_property_type(f.type); inner != nullptr) add_fields(*inner, h);
    }
}

// The names of this binary: an engine that learns one reads the material files of a project again.
std::uint32_t material_names_version() {
    static const std::uint32_t version = [] {
        std::uint64_t h = core::fnv1a64("material names 2");
        for (const std::string_view name : material_shaders()) {
            const Shader s = built_in(name);
            h = core::hash_combine(h, core::fnv1a64(s.name));
            for (const auto* names : {&s.properties, &s.textures}) for (const std::string& n : *names) h = core::hash_combine(h, core::fnv1a64(n));
            if (const schema::Type* type = material_property_type(material_family(name)); type != nullptr) add_fields(*type, h);
        }
        for (const std::string_view option : sg::material_option_names()) h = core::hash_combine(h, core::fnv1a64(option));
        return static_cast<std::uint32_t>(h ^ (h >> 32)) | 1u;
    }();
    return version;
}

[[maybe_unused]] const bool kCheckRegistered = (assets::register_material_file_check(&check_material_file, &material_names_version), true);
}  // namespace

std::vector<std::string> material_name_issues(const Value& material, std::string_view assets_dir) {
    const MaterialJsonKind kind = material_json_kind(material);
    if (kind == MaterialJsonKind::None) return {};
    if (kind == MaterialJsonKind::Graph) {
        const std::string reference = graph_of(material);
        sg::Graph graph;
        std::string path, error;
        if (reference.empty() || !resolve_material_graph_path(assets_dir, reference, path, error) || !sg::load_graph(path, graph, error))
            return {"shader graph " + (reference.empty() ? std::string("(none)") : reference) + " did not load" + (error.empty() ? std::string() : ": " + error)};
        return issues_of(of_graph(graph, reference), material);
    }
    const Value* named = material.find("shader");
    const std::string_view shader = named != nullptr && named->type() == Type::String ? std::string_view(named->as_string()) : std::string_view("Lit");
    const std::span<const std::string_view> all = material_shaders();
    if (std::find(all.begin(), all.end(), shader) == all.end()) return {};  // the load says so
    return issues_of(built_in(shader), material);
}

}  // namespace jage::renderer
