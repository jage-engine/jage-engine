// source: own, manual 15 "Runtime materials"
#include "jage/renderer/runtime_material.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <initializer_list>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/shadergraph/material.hpp"

#include "material_slots.hpp"

namespace jage::renderer {

namespace {
bool refuse(const std::string& why) { core::emit(core::Severity::Error, "renderer", "runtime material: " + why); return false; }

bool write_number(void* p, const schema::Field& f, double v) {
    switch (f.kind) {
        case schema::Kind::F32: { const float x = static_cast<float>(v); std::memcpy(p, &x, 4); return true; }
        case schema::Kind::F64: std::memcpy(p, &v, 8); return true;
        case schema::Kind::Bool: *static_cast<bool*>(p) = v != 0; return true;
        case schema::Kind::I8: case schema::Kind::U8: case schema::Kind::I16: case schema::Kind::U16: case schema::Kind::I32: case schema::Kind::U32: case schema::Kind::I64: case schema::Kind::U64: case schema::Kind::Enum: {
            const auto i = static_cast<std::int64_t>(v);
            std::memcpy(p, &i, std::min<std::size_t>(f.size, 8));  // little-endian: the low bytes
            return true;
        }
        default: return false;
    }
}
bool read_number(const void* p, const schema::Field& f, float& out) {
    switch (f.kind) {
        case schema::Kind::F32: std::memcpy(&out, p, 4); return true;
        case schema::Kind::F64: { double d; std::memcpy(&d, p, 8); out = static_cast<float>(d); return true; }
        case schema::Kind::Bool: out = *static_cast<const bool*>(p) ? 1.0f : 0.0f; return true;
        case schema::Kind::I8: out = static_cast<float>(*static_cast<const std::int8_t*>(p)); return true;
        case schema::Kind::U8: out = static_cast<float>(*static_cast<const std::uint8_t*>(p)); return true;
        case schema::Kind::I16: { std::int16_t i; std::memcpy(&i, p, 2); out = static_cast<float>(i); return true; }
        case schema::Kind::U16: { std::uint16_t i; std::memcpy(&i, p, 2); out = static_cast<float>(i); return true; }
        case schema::Kind::I32: { std::int32_t i; std::memcpy(&i, p, 4); out = static_cast<float>(i); return true; }
        case schema::Kind::U32: { std::uint32_t i; std::memcpy(&i, p, 4); out = static_cast<float>(i); return true; }
        case schema::Kind::Enum: { std::uint64_t i = 0; std::memcpy(&i, p, std::min<std::size_t>(f.size, 8)); out = static_cast<float>(i); return true; }
        default: return false;
    }
}
bool library_shader(std::string_view shader) {
    const std::span<const std::string_view> all = material_shaders();
    return std::find(all.begin(), all.end(), shader) != all.end() && material_family(shader) != MaterialFamily::Decal;
}

bool skybox_has_float(std::string_view shader, std::string_view name) noexcept {
    const SkyValue* value = find_sky_value(name);
    return value != nullptr && !value->color && sky_value_in(*value, shader);
}

bool skybox_set_float(SkyboxMaterial& sky, std::string_view name, float v) {
    if (!skybox_has_float(sky.shader, name)) return false;
    sky.floats[std::string(name)] = v;
    return true;
}

bool skybox_get_float(const SkyboxMaterial& sky, std::string_view name, float& out) {
    if (!skybox_has_float(sky.shader, name)) return false;
    out = sky.number(name);
    return true;
}

bool skybox_has_color(std::string_view shader, std::string_view name) noexcept {
    const SkyValue* value = find_sky_value(name);
    return value != nullptr && value->color && sky_value_in(*value, shader);
}

bool skybox_set_color(SkyboxMaterial& sky, std::string_view name, const schema::Color& c) {
    if (!skybox_has_color(sky.shader, name)) return false;
    sky.colors[std::string(name)] = {c.r, c.g, c.b, c.a};
    return true;
}

bool skybox_get_color(const SkyboxMaterial& sky, std::string_view name, schema::Color& out) {
    if (!skybox_has_color(sky.shader, name)) return false;
    const auto c = sky.color(name);
    out = {c[0], c[1], c[2], c[3]};
    return true;
}

std::string_view skybox_texture_slot(std::string_view shader, std::string_view property) noexcept {
    const MaterialTextureSlot* slot = find_texture_slot(MaterialFamily::Skybox, property);
    return slot != nullptr && slot_shows_in(*slot, shader) ? slot->name : std::string_view{};
}
}  // namespace

std::string texture_st_field(std::string_view property) {
    return std::string(property) + "_ST";
}

RuntimeMaterial::RuntimeMaterial(std::string_view shader) { if (!set_shader(shader)) asset_.shader = "Lit"; }
RuntimeMaterial::RuntimeMaterial(const MaterialAsset& from) : asset_(from) {}
RuntimeMaterial::RuntimeMaterial(const SkyboxMaterial& from) {
    asset_.name = from.name;
    asset_.shader = from.shader;
    asset_.skybox = from;
    asset_.textures = from.textures;
}
std::atomic<std::uint64_t>& graph_material_bytes() noexcept {
    static constinit std::atomic<std::uint64_t> bytes{0};
    return bytes;
}
JAGE_MEMORY_POOL("graph-materials", "renderer", "the graph, every copy of the material text and the generated shader of the shader graph materials", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return graph_material_bytes().load(std::memory_order_relaxed); });

bool GraphMaterialSource::load(std::string_view path, std::string& error) {
    if (!shadergraph::load_graph(path, graph, error)) return false;
    count();
    return true;
}

RuntimeMaterial::RuntimeMaterial(std::shared_ptr<const GraphMaterialSource> graph, core::json::Value material) : graph_(std::move(graph)), graph_material_(std::move(material)) {
    if (graph_material_.type() != core::json::Type::Object) graph_material_ = core::json::Value(core::json::Object{});
    if (const core::json::Value* p = graph_material_.find("properties"); p == nullptr || p->type() != core::json::Type::Object) graph_material_.set("properties", core::json::Value(core::json::Object{}));
    if (const core::json::Value* t = graph_material_.find("textures"); t == nullptr || t->type() != core::json::Type::Object) graph_material_.set("textures", core::json::Value(core::json::Object{}));
    graph_held_.set(graph_material_.held_bytes());
}

bool RuntimeMaterial::set_shader(std::string_view shader) {
    if (!library_shader(shader)) return refuse("shader " + std::string(shader) + " is not in the material library (or is Decal)");
    graph_.reset();
    graph_material_ = core::json::Value();
    graph_held_.set(0);
    asset_.shader = std::string(shader);
    if (asset_.family() == MaterialFamily::Skybox) {
        asset_.skybox = SkyboxMaterial{};
        asset_.skybox.name = asset_.name;
        asset_.skybox.shader = asset_.shader;
        asset_.textures.clear();
    }
    changed();
    return true;
}

std::int32_t RuntimeMaterial::render_queue() const noexcept {
    if (queue_ >= 0) return queue_;
    if (graph_ == nullptr) return asset_.render_queue();
    // a graph material's own queue, else its surface's
    if (const core::json::Value* q = graph_material_.find("render_queue"); q != nullptr && q->is_number() && q->as_int() > 0) return static_cast<std::int32_t>(q->as_int());
    return shadergraph::material_options(graph_->graph, *graph_material_.find("properties")).surface == shadergraph::SurfaceType::Transparent ? 3000 : 2000;
}

const shadergraph::Property* RuntimeMaterial::graph_property(std::string_view reference) const {
    if (graph_ == nullptr) return nullptr;
    for (const shadergraph::Property& p : graph_->graph.properties) if (p.reference == reference) return &p;
    return nullptr;
}

std::uint64_t RuntimeMaterial::next_record() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool RuntimeMaterial::set_graph_value(std::string_view name, core::json::Value value, bool record) {
    graph_material_.find("properties")->set(name, std::move(value));
    changed(record);
    return true;
}

namespace {
core::json::Value numbers(const float* v, std::size_t n) {
    core::json::Array a;
    for (std::size_t i = 0; i < n; ++i) a.emplace_back(static_cast<double>(v[i]));
    return core::json::Value(std::move(a));
}
std::size_t components(shadergraph::PropertyType t) {
    switch (t) {
        case shadergraph::PropertyType::Vector2: return 2;
        case shadergraph::PropertyType::Vector3: return 3;
        case shadergraph::PropertyType::Vector4: case shadergraph::PropertyType::Color: return 4;
        default: return 0;
    }
}
}  // namespace

const schema::Field* RuntimeMaterial::field(std::string_view name) const {
    const schema::Type* t = schema::find_type(asset_.schema_type());
    if (t == nullptr) return nullptr;
    name = property_field(name);
    for (const schema::Field& f : t->fields) if (f.name == name) return &f;
    return nullptr;
}

namespace {
std::string_view canonical_stencil_name(std::string_view name) noexcept {
    const std::string_view field = property_field(name);
    for (const PropertyAlias& a : kPropertyAliases) if (a.field == field && field.starts_with("stencil_")) return field;
    return {};
}
}  // namespace

void RuntimeMaterial::set_temporal_response(TemporalResponse response) {
    if (graph_ != nullptr) {
        if (response == TemporalResponse::Auto) (void)graph_material_.erase("temporal_response");
        else graph_material_.set("temporal_response", core::json::Value(std::string(temporal_response_name(response))));
    } else {
        asset_.temporal_response = response;
    }
    changed();
}

TemporalResponse RuntimeMaterial::temporal_response() const noexcept {
    if (graph_ == nullptr) return asset_.temporal_response;
    TemporalResponse r = TemporalResponse::Auto;
    if (const core::json::Value* v = graph_material_.find("temporal_response"); v != nullptr && v->type() == core::json::Type::String) (void)parse_temporal_response(v->as_string(), r);
    return r;
}

void RuntimeMaterial::set_reactive_scale(float scale) {
    if (!std::isfinite(scale)) { (void)refuse("reactive_scale must be finite"); return; }
    const float clamped = std::clamp(scale, 0.0f, 1.0f);
    if (graph_ != nullptr) {
        if (clamped == 1.0f) (void)graph_material_.erase("reactive_scale");
        else graph_material_.set("reactive_scale", core::json::Value(static_cast<double>(clamped)));
    } else {
        asset_.reactive_scale = clamped;
    }
    changed();
}

float RuntimeMaterial::reactive_scale() const noexcept {
    if (graph_ == nullptr) return asset_.reactive_scale;
    if (const core::json::Value* v = graph_material_.find("reactive_scale"); v != nullptr && v->is_number()) return std::clamp(static_cast<float>(v->as_double()), 0.0f, 1.0f);
    return 1.0f;
}

void RuntimeMaterial::set_lying_snow(bool on) {
    if (graph_ == nullptr) asset_.lying_snow = on;
    else if (on) (void)graph_material_.erase("lying_snow");
    else graph_material_.set("lying_snow", core::json::Value(false));
    changed();
}

bool RuntimeMaterial::lying_snow() const noexcept {
    if (graph_ == nullptr) return asset_.lying_snow;
    const core::json::Value* v = graph_material_.find("lying_snow");
    return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool();
}

void RuntimeMaterial::set_rain_wetness(RainWetness w) {
    if (graph_ == nullptr) asset_.rain_wetness = w;
    else if (w == RainWetness::Full) (void)graph_material_.erase("rain_wetness");
    else graph_material_.set("rain_wetness", core::json::Value(std::string(rain_wetness_name(w))));
    changed();
}

RainWetness RuntimeMaterial::rain_wetness() const noexcept {
    if (graph_ == nullptr) return asset_.rain_wetness;
    const core::json::Value* v = graph_material_.find("rain_wetness");
    return v == nullptr || v->type() != core::json::Type::String ? RainWetness::Full : rain_wetness_from_name(v->as_string()).value_or(RainWetness::Full);
}

bool RuntimeMaterial::set_float(std::string_view name, float value) {
    if (name == "rain_wetness") {
        if (value != 0.0f && value != 1.0f && value != 2.0f) return refuse("rain_wetness takes 0 (none), 1 (film) or 2 (full)");
        set_rain_wetness(value == 0.0f ? RainWetness::None : value == 1.0f ? RainWetness::Film : RainWetness::Full);
        return true;
    }
    if (name == "lying_snow") {
        if (value != 0.0f && value != 1.0f) return refuse("lying_snow takes 0 or 1");
        set_lying_snow(value != 0.0f);
        return true;
    }
    if (name == "temporal_response") {
        const int stated = std::isfinite(value) ? core::saturate_cast<int>(value) : -1;
        if (static_cast<float>(stated) != value || (stated != 0 && stated != 1 && stated != 2 && stated != 4 && stated != 5)) return refuse("temporal_response takes 0 (auto), 1 (surface), 2 (reactive), 4 (none) or 5 (surface_reactive)");
        set_temporal_response(static_cast<TemporalResponse>(stated));
        return true;
    }
    if (name == "reactive_scale") {
        if (!std::isfinite(value)) return refuse("reactive_scale must be finite");
        set_reactive_scale(value);
        return true;
    }
    if (graph_ != nullptr) {
        if (name == "gi_albedo") {
            if (!std::isfinite(value) || value < 0 || value > 1) return refuse("gi_albedo takes a number in 0..1");
            return set_graph_value(name, core::json::Value(static_cast<double>(value)), true);
        }
        if (name == "fog_max" && graph_->graph.target.material == shadergraph::TargetMaterial::Lit) {
            if (!std::isfinite(value)) return refuse("fog_max must be finite");
            const float clamped = std::clamp(value, 0.0f, 1.0f);
            return set_graph_value("fog_max", core::json::Value(static_cast<double>(clamped == 0.0f ? 0.0f : clamped)), true);
        }
        if (const shadergraph::Property* p = graph_property(name); p != nullptr && (p->type == shadergraph::PropertyType::Float || p->type == shadergraph::PropertyType::Boolean))
            return set_graph_value(name, p->type == shadergraph::PropertyType::Boolean ? core::json::Value(value != 0) : core::json::Value(static_cast<double>(value)), false);
        for (const shadergraph::Keyword& k : graph_->graph.keywords) if (k.reference == name) return set_graph_value(name, core::json::Value(static_cast<int>(value)), true);
        if (const std::string_view st = canonical_stencil_name(name); !st.empty())
            return set_graph_value(st, core::json::Value(static_cast<int>(value)), true);
        return refuse("the shader graph " + graph_->graph.name + " has no number property " + std::string(name));
    }
    if (is_skybox()) {
        if (!skybox_set_float(asset_.skybox, name, value)) return refuse(std::string(asset_.shader) + " has no number property " + std::string(name));
        changed();
        return true;
    }
    const schema::Field* f = field(name);
    if (f == nullptr || !write_number(schema::field_ptr(asset_.properties(), *f), *f, static_cast<double>(value))) return refuse(std::string(asset_.shader) + " has no number property " + std::string(name));
    changed();
    return true;
}

bool RuntimeMaterial::set_color(std::string_view name, const schema::Color& value) {
    if (graph_ != nullptr) {
        const shadergraph::Property* p = graph_property(name);
        if (p == nullptr || components(p->type) != 4) return refuse("the shader graph " + graph_->graph.name + " has no colour property " + std::string(name));
        const float v[4] = {value.r, value.g, value.b, value.a};
        return set_graph_value(name, numbers(v, 4), false);
    }
    if (is_skybox()) {
        if (!skybox_set_color(asset_.skybox, name, value)) return refuse(std::string(asset_.shader) + " has no colour property " + std::string(name));
        changed();
        return true;
    }
    const schema::Field* f = field(name);
    if (f == nullptr || f->kind != schema::Kind::Color) return refuse(std::string(asset_.shader) + " has no colour property " + std::string(name));
    std::memcpy(schema::field_ptr(asset_.properties(), *f), &value, sizeof value);
    changed();
    return true;
}

bool RuntimeMaterial::set_vector(std::string_view name, const schema::Vec4& value) {
    if (graph_ != nullptr) {
        const float v[4] = {value.x, value.y, value.z, value.w};
        if (const shadergraph::Property* p = graph_property(name); p != nullptr && components(p->type) != 0) return set_graph_value(name, numbers(v, components(p->type)), false);
        // a texture's tiling and offset (<texture>_ST)
        if (name.ends_with("_ST") && graph_property(name.substr(0, name.size() - 3)) != nullptr) return set_graph_value(name, numbers(v, 4), false);
        return refuse("the shader graph " + graph_->graph.name + " has no vector property " + std::string(name));
    }
    if (is_skybox()) return refuse(std::string(asset_.shader) + " has no vector property " + std::string(name));
    const schema::Field* f = field(name);
    if (f == nullptr || (f->kind != schema::Kind::Vec4 && f->kind != schema::Kind::Vec2 && f->kind != schema::Kind::Vec3)) return refuse(std::string(asset_.shader) + " has no vector property " + std::string(name));
    std::memcpy(schema::field_ptr(asset_.properties(), *f), &value, f->size);  // Vec2 and Vec3 take the leading components
    changed();
    return true;
}

bool RuntimeMaterial::get_float(std::string_view name, float& out) const {
    if (name == "temporal_response") { out = static_cast<float>(static_cast<int>(temporal_response())); return true; }
    if (name == "reactive_scale") { out = reactive_scale(); return true; }
    if (name == "lying_snow") { out = lying_snow() ? 1.0f : 0.0f; return true; }
    if (name == "rain_wetness") { out = static_cast<float>(static_cast<int>(rain_wetness())); return true; }
    if (graph_ != nullptr) {
        if (name == "gi_albedo") {
            out = shadergraph::material_options(graph_->graph, *graph_material_.find("properties")).gi_albedo;
            return true;
        }
        if (name == "fog_max") {
            if (graph_->graph.target.material != shadergraph::TargetMaterial::Lit) return false;
            out = shadergraph::material_options(graph_->graph, *graph_material_.find("properties")).fog_max;
            return true;
        }
        if (const shadergraph::Property* p = graph_property(name)) { out = shadergraph::material_property_value(*p, *graph_material_.find("properties"))[0]; return true; }
        for (const shadergraph::Keyword& k : graph_->graph.keywords) if (k.reference == name) { out = static_cast<float>(shadergraph::material_keywords(graph_->graph, *graph_material_.find("properties"))[k.reference]); return true; }
        if (const std::string_view st = canonical_stencil_name(name); !st.empty()) {
            const shadergraph::MaterialOptions o = shadergraph::material_options(graph_->graph, *graph_material_.find("properties"));
            if (st == "stencil_compare") out = static_cast<float>(static_cast<int>(o.stencil_compare));
            else if (st == "stencil_ref") out = static_cast<float>(o.stencil_ref);
            else if (st == "stencil_read_mask") out = static_cast<float>(o.stencil_read_mask);
            else if (st == "stencil_write_mask") out = static_cast<float>(o.stencil_write_mask);
            else if (st == "stencil_pass") out = static_cast<float>(static_cast<int>(o.stencil_pass));
            else if (st == "stencil_fail") out = static_cast<float>(static_cast<int>(o.stencil_fail));
            else out = static_cast<float>(static_cast<int>(o.stencil_depth_fail));
            return true;
        }
        return false;
    }
    if (is_skybox()) return skybox_get_float(asset_.skybox, name, out);
    const schema::Field* f = field(name);
    return f != nullptr && read_number(schema::field_ptr(asset_.properties(), *f), *f, out);
}

bool RuntimeMaterial::get_color(std::string_view name, schema::Color& out) const {
    if (graph_ != nullptr) {
        const shadergraph::Property* p = graph_property(name);
        if (p == nullptr || components(p->type) != 4) return false;
        const std::array<float, 16> v = shadergraph::material_property_value(*p, *graph_material_.find("properties"));
        out = schema::Color{v[0], v[1], v[2], v[3]};
        return true;
    }
    if (is_skybox()) return skybox_get_color(asset_.skybox, name, out);
    const schema::Field* f = field(name);
    if (f == nullptr || f->kind != schema::Kind::Color) return false;
    std::memcpy(&out, schema::field_ptr(asset_.properties(), *f), sizeof out);
    return true;
}

bool RuntimeMaterial::get_vector(std::string_view name, schema::Vec4& out) const {
    if (graph_ != nullptr) {
        const core::json::Value& props = *graph_material_.find("properties");
        if (const shadergraph::Property* p = graph_property(name); p != nullptr && components(p->type) != 0) {
            const std::array<float, 16> v = shadergraph::material_property_value(*p, props);
            out = schema::Vec4{v[0], v[1], v[2], v[3]};
            return true;
        }
        if (!name.ends_with("_ST") || graph_property(name.substr(0, name.size() - 3)) == nullptr) return false;
        out = schema::Vec4{1, 1, 0, 0};
        if (const core::json::Value* st = props.find(name); st != nullptr && st->type() == core::json::Type::Array && st->as_array().size() >= 4)
            out = schema::Vec4{static_cast<float>(st->as_array()[0].as_double()), static_cast<float>(st->as_array()[1].as_double()), static_cast<float>(st->as_array()[2].as_double()), static_cast<float>(st->as_array()[3].as_double())};
        return true;
    }
    if (is_skybox()) return false;
    const schema::Field* f = field(name);
    if (f == nullptr || (f->kind != schema::Kind::Vec4 && f->kind != schema::Kind::Vec2 && f->kind != schema::Kind::Vec3)) return false;
    out = {};
    std::memcpy(&out, schema::field_ptr(asset_.properties(), *f), f->size);
    return true;
}

bool RuntimeMaterial::set_string(std::string_view name, std::string_view value) {
    if (graph_ != nullptr || is_skybox()) return refuse(std::string(asset_.shader) + " has no string property " + std::string(name));
    const schema::Field* f = field(name);
    if (f == nullptr || f->kind != schema::Kind::StringId) return refuse(std::string(asset_.shader) + " has no string property " + std::string(name));
    schema::StringId id{};
    if (!value.empty() && !schema::try_intern(value, id)) return refuse("string property " + std::string(name) + " failed to intern");
    std::memcpy(schema::field_ptr(asset_.properties(), *f), &id, sizeof id);
    if (f->name == "thickness_map") {
        if (value.empty()) asset_.textures.erase("_ThicknessMap");
        else asset_.textures["_ThicknessMap"] = std::string(value);
    }
    changed();
    return true;
}

bool RuntimeMaterial::get_string(std::string_view name, std::string& out) const {
    if (graph_ != nullptr || is_skybox()) return false;
    const schema::Field* f = field(name);
    if (f == nullptr || f->kind != schema::Kind::StringId) return false;
    schema::StringId id{};
    std::memcpy(&id, schema::field_ptr(asset_.properties(), *f), sizeof id);
    out = std::string(schema::intern_text(id));
    if (out.empty() && f->name == "thickness_map") {
        if (const auto it = asset_.textures.find("_ThicknessMap"); it != asset_.textures.end()) out = it->second;
    }
    return true;
}

bool RuntimeMaterial::set_texture(std::string_view property, std::string_view reference) {
    if (graph_ != nullptr) {
        if (graph_property(property) == nullptr) return refuse("the shader graph " + graph_->graph.name + " has no texture " + std::string(property));
        core::json::Value* t = graph_material_.find("textures");
        if (reference.empty()) t->erase(property);
        else t->set(property, core::json::Value(reference));
        changed();
        return true;
    }
    if (is_skybox()) {
        const std::string_view slot = skybox_texture_slot(asset_.shader, property);
        if (slot.empty()) return refuse(std::string(asset_.shader) + " has no texture slot " + std::string(property));
        if (reference.empty()) { asset_.skybox.textures.erase(std::string(slot)); asset_.textures.erase(std::string(slot)); }
        else { asset_.skybox.textures[std::string(slot)] = std::string(reference); asset_.textures[std::string(slot)] = std::string(reference); }
        changed();
        return true;
    }
    if (property.empty() || property[0] != '_') return refuse("texture slot " + std::string(property) + ": slots are the asset's names (_BaseMap, _BumpMap, ...)");
    if (reference.empty()) asset_.textures.erase(std::string(property));
    else asset_.textures[std::string(property)] = std::string(reference);
    if (property == "_ThicknessMap" && asset_.family() == MaterialFamily::Surface) {
        schema::StringId id{};
        if (!reference.empty()) (void)schema::try_intern(reference, id);
        asset_.surface.thickness_map = id;
    }
    changed();
    return true;
}

std::string_view RuntimeMaterial::texture(std::string_view property) const JAGE_LIFETIMEBOUND {
    if (graph_ != nullptr) {
        const core::json::Value* t = graph_material_.find("textures")->find(property);
        return t != nullptr && t->type() == core::json::Type::String ? std::string_view(t->as_string()) : std::string_view{};
    }
    if (is_skybox()) {
        const std::string_view slot = skybox_texture_slot(asset_.shader, property);
        if (slot.empty()) return {};
        const auto it = asset_.skybox.textures.find(std::string(slot));
        return it == asset_.skybox.textures.end() ? std::string_view{} : std::string_view(it->second);
    }
    const auto it = asset_.textures.find(std::string(property));
    return it == asset_.textures.end() ? std::string_view{} : std::string_view(it->second);
}

bool RuntimeMaterial::set_texture_scale(std::string_view property, const schema::Vec2& scale) {
    schema::Vec4 st;
    if (!get_vector(texture_st_field(property), st)) return refuse(std::string(asset_.shader) + " has no tiling for " + std::string(property));
    st.x = scale.x; st.y = scale.y;
    return set_vector(texture_st_field(property), st);
}

bool RuntimeMaterial::set_texture_offset(std::string_view property, const schema::Vec2& offset) {
    schema::Vec4 st;
    if (!get_vector(texture_st_field(property), st)) return refuse(std::string(asset_.shader) + " has no offset for " + std::string(property));
    st.z = offset.x; st.w = offset.y;
    return set_vector(texture_st_field(property), st);
}

namespace {
// Keyword names for migrated materials map to property values. An empty property marks a standalone flag.
struct KeywordRule { std::string_view keyword, property; float on, off; };
constexpr KeywordRule kKeywords[] = {
    {"_ALPHATEST_ON", "_AlphaClip", 1, 0}, {"_SURFACE_TYPE_TRANSPARENT", "_Surface", 1, 0}, {"_SPECULAR_SETUP", "_WorkflowMode", 0, 1},
    {"_RECEIVE_SHADOWS_OFF", "_ReceiveShadows", 0, 1}, {"_SPECULARHIGHLIGHTS_OFF", "_SpecularHighlights", 0, 1}, {"_ENVIRONMENTREFLECTIONS_OFF", "_EnvironmentReflections", 0, 1},
    {"_CLEARCOAT", "_ClearCoat", 1, 0}, {"_SKIN", "skin", 1, 0}, {"_SMOOTHNESS_TEXTURE_ALBEDO_CHANNEL_A", "_SmoothnessTextureChannel", 1, 0}, {"_ALPHAPREMULTIPLY_ON", "_Blend", 1, 0}, {"_ALPHAMODULATE_ON", "_Blend", 3, 0},
    {"_FLIPBOOKBLENDING_ON", "_FlipbookBlending", 1, 0}, {"_SOFTPARTICLES_ON", "_SoftParticlesEnabled", 1, 0}, {"_FADING_ON", "_CameraFadingEnabled", 1, 0}, {"_DISTORTION_ON", "_DistortionEnabled", 1, 0},
    {"_EMISSION", "", 1, 0},
};
}  // namespace

bool RuntimeMaterial::set_keyword(std::string_view keyword, bool enabled) {
    if (graph_ != nullptr) {
        for (const shadergraph::Keyword& k : graph_->graph.keywords) if (k.reference == keyword) return set_graph_value(keyword, core::json::Value(enabled ? 1 : 0), true);
        return refuse("the shader graph " + graph_->graph.name + " has no keyword " + std::string(keyword));
    }
    if (is_skybox()) return refuse(std::string(asset_.shader) + " has no keyword " + std::string(keyword));
    for (const KeywordRule& k : kKeywords) {
        if (k.keyword != keyword) continue;
        if (k.property.empty()) { flags_[std::string(keyword)] = enabled; changed(); return true; }
        if (field(k.property) == nullptr) return refuse(std::string(asset_.shader) + " has no keyword " + std::string(keyword));
        return set_float(k.property, enabled ? k.on : k.off);
    }
    return refuse("unknown keyword " + std::string(keyword));
}

bool RuntimeMaterial::has_keyword(std::string_view keyword) const {
    if (graph_ != nullptr) return std::any_of(graph_->graph.keywords.begin(), graph_->graph.keywords.end(), [&](const shadergraph::Keyword& k) { return k.reference == keyword; });
    if (is_skybox()) return false;
    for (const KeywordRule& k : kKeywords) if (k.keyword == keyword) return k.property.empty() || field(k.property) != nullptr;
    return false;
}

bool RuntimeMaterial::keyword(std::string_view keyword) const {
    if (graph_ != nullptr) {
        const std::map<std::string, int> values = shadergraph::material_keywords(graph_->graph, *graph_material_.find("properties"));
        const auto it = values.find(std::string(keyword));
        return it != values.end() && it->second != 0;
    }
    if (is_skybox()) return false;
    for (const KeywordRule& k : kKeywords) {
        if (k.keyword != keyword) continue;
        if (k.property.empty()) { const auto it = flags_.find(keyword); return it == flags_.end() ? true : it->second; }  // _EMISSION: on unless switched off
        float v = 0;
        return get_float(k.property, v) && v == k.on;
    }
    return false;
}

MaterialAsset RuntimeMaterial::resolved() const {
    MaterialAsset a = asset_;
    if (queue_ >= 0) a.queue = queue_;
    if (!keyword("_EMISSION")) {
        if (a.family() == MaterialFamily::Surface) a.surface.emission_color = {0, 0, 0, 1};
        else if (a.family() == MaterialFamily::Particles) a.particle.emission_color = {0, 0, 0, 1};
    }
    return a;
}

bool PropertyBlock::remove(std::string_view name) {
    const auto it = values_.find(name);
    if (it == values_.end()) return false;
    values_.erase(it);
    ++version_;
    return true;
}

std::uint64_t PropertyBlock::content_hash() const noexcept {
    std::uint64_t h = core::fnv1a64("property-block");
    const auto floats = [&h](std::initializer_list<float> v) {
        for (const float f : v) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &f, 4);
            h = core::hash_combine(h, bits);
        }
    };
    for (const auto& [name, value] : values_) {
        h = core::hash_combine(core::hash_combine(h, core::fnv1a64(name)), value.index());
        if (const float* f = std::get_if<float>(&value)) floats({*f});
        else if (const schema::Color* c = std::get_if<schema::Color>(&value)) floats({c->r, c->g, c->b, c->a});
        else if (const schema::Vec4* v = std::get_if<schema::Vec4>(&value)) floats({v->x, v->y, v->z, v->w});
        else if (const std::string* t = std::get_if<std::string>(&value)) h = core::hash_combine(h, core::fnv1a64(*t));
    }
    return h;
}

void PropertyBlock::apply(GpuMaterial& r, TextureStore& textures, std::vector<std::string>& unknown) const {
    struct FloatSlot { std::string_view name; float GpuMaterial::* field; bool particle_only = false; };
    static constexpr FloatSlot kFloats[] = {{"_Metallic", &GpuMaterial::metallic}, {"_Smoothness", &GpuMaterial::smoothness}, {"_OcclusionStrength", &GpuMaterial::occlusion_strength}, {"_BumpScale", &GpuMaterial::normal_scale},
                                            {"_Cutoff", &GpuMaterial::alpha_cutoff}, {"_Parallax", &GpuMaterial::parallax}, {"_DetailAlbedoMapScale", &GpuMaterial::detail_albedo_scale}, {"_DetailNormalMapScale", &GpuMaterial::detail_normal_scale},
                                            {"_ClearCoatMask", &GpuMaterial::clear_coat_mask}, {"_ClearCoatSmoothness", &GpuMaterial::clear_coat_smoothness}, {"_SixWayAbsorption", &GpuMaterial::detail_albedo_scale, true}, {"_SixWayAmbient", &GpuMaterial::detail_normal_scale, true}};
    const bool is_particle = (r.flags & kParticle) != 0u;
    auto four = [](float* out, const float* in, int n) { for (int i = 0; i < n; ++i) out[i] = in[i]; };
    for (const auto& [name, value] : values_) {
        bool done = false;
        if (const float* f = std::get_if<float>(&value)) {
            for (const FloatSlot& s : kFloats) if (s.name == name && (!s.particle_only || is_particle)) { r.*(s.field) = *f; done = true; }
            if (name == "_ParallaxSurface" && (r.flags & kTerrain) == 0u) { r.set_parallax_place(*f, r.parallax_ratio()); done = true; }
            if (name == "_ParallaxRatio" && (r.flags & kTerrain) == 0u) { r.set_parallax_place(r.parallax_surface(), *f); done = true; }
            // a sprite page's kind (manual 46): 1 a 2D array texture, read with the layer of the sprite's words
            if (name == "_SpriteArray") { r.features = *f != 0.0f ? (r.features | GpuMaterial::kFeatureSpriteArray) : (r.features & ~GpuMaterial::kFeatureSpriteArray); done = true; }
        } else if (const schema::Color* c = std::get_if<schema::Color>(&value)) {
            const float v[4] = {c->r, c->g, c->b, c->a};
            if (name == "_BaseColor" || name == "_Color") { four(r.base_color, v, 4); done = true; }
            else if (name == "_EmissionColor") { four(r.emission_color, v, 3); done = true; }  // the record's w is the emission strength
            else if (name == "_SpecColor") { four(r.specular_color, v, 4); done = true; }
        } else if (const schema::Vec4* q = std::get_if<schema::Vec4>(&value)) {
            const float v[4] = {q->x, q->y, q->z, q->w};
            if (name == "_BaseMap_ST") { four(r.tiling_offset, v, 4); done = true; }
            else if (name == "_DetailAlbedoMap_ST") { four(r.detail_tiling_offset, v, 4); done = true; }
        } else if (const std::string* t = std::get_if<std::string>(&value)) {
            // a particle's and a terrain's own slots first, then the Lit family's
            const MaterialTextureSlot* slot = find_texture_slot(is_particle ? MaterialFamily::Particles : (r.flags & kTerrain) != 0u ? MaterialFamily::Terrain : MaterialFamily::Surface, name);
            if (slot == nullptr || slot->map == nullptr) slot = find_texture_slot(MaterialFamily::Surface, name);
            if (slot != nullptr && slot->map != nullptr) {
                const std::uint32_t index = t->empty() ? 0u : textures.find(*t);
                if (!t->empty() && index == 0) { unknown.push_back(name + ": texture " + *t + " is not loaded"); continue; }
                r.*(slot->map) = index;
                if (index != 0) r.*(slot->sampler) = textures.has_sampler_settings(*t) ? textures.material_sampler(textures.sampler_settings(*t), *t) : textures.sampler();
                if (name == "_BaseMap") {
                    const RenderState rs = material_render_state(r);
                    const bool blends_premul = rs.blend && rs.src_color == rhi::BlendFactor::One && rs.dst_color == rhi::BlendFactor::OneMinusSrcAlpha;
                    if (index != 0 && !blends_premul && textures.premultiplied(*t)) r.features |= GpuMaterial::kFeatureBaseMapPremultiplied;
                    else r.features &= ~GpuMaterial::kFeatureBaseMapPremultiplied;
                }
                if (name == "_BumpMap" && (r.features & GpuMaterial::kFeatureStochastic) != 0) {
                    const TextureMean normal = textures.mean(index);
                    r.stochastic_lean = stochastic_normal_word(index != 0 && normal.known ? normal.rgba : kStochasticFlatNormal);
                }
                const bool from_mask = (r.features & GpuMaterial::kFeatureParallaxMask) != 0;
                if (from_mask && (name == "_ParallaxMap" || name == "_MetallicGlossMap")) { r.parallax_map = r.metallic_gloss_map; r.parallax_sampler = r.metallic_gloss_sampler; }
                if (name == "_ParallaxMap" || (from_mask && name == "_MetallicGlossMap")) {
                    const rhi::Format fmt = r.parallax_map == 0 ? rhi::Format::Unknown : from_mask ? textures.format(textures.key_of(r.parallax_map)) : textures.format(*t);
                    if (texture_format_channels(fmt) == 1) r.features |= GpuMaterial::kFeatureParallaxRed;
                    else r.features &= ~GpuMaterial::kFeatureParallaxRed;
                }
                done = true;
            }
        }
        if (!done) unknown.push_back(name);
    }
}

bool PropertyBlock::has_graph_texture_override(const GraphMaterialLayout& layout) const noexcept {
    for (const auto& [name, value] : values_) {
        const std::string* t = std::get_if<std::string>(&value);
        if (t == nullptr || t->empty()) continue;
        for (const GraphMaterialLayout::Slot& s : layout.textures) if (s.reference == name) return true;
    }
    return false;
}

void PropertyBlock::apply_graph(std::span<std::uint32_t> words, const GraphMaterialLayout& layout, TextureStore& textures, std::vector<std::string>& unknown) const {
    auto bits = [](float f) { std::uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    auto write_vec = [&](std::uint32_t at, const float* v, std::size_t n) {
        if (static_cast<std::size_t>(at) + n > words.size()) return false;
        for (std::size_t i = 0; i < n; ++i) words[at + i] = bits(v[i]);
        return true;
    };
    for (const auto& [name, value] : values_) {
        bool done = false;
        if (const float* f = std::get_if<float>(&value)) {
            for (const GraphMaterialLayout::Slot& s : layout.values) {
                if (s.reference != name) continue;
                if (s.type == shadergraph::PropertyType::Float || s.type == shadergraph::PropertyType::Boolean) {
                    const float v = s.type == shadergraph::PropertyType::Boolean ? (*f != 0.0f ? 1.0f : 0.0f) : *f;
                    done = write_vec(s.word, &v, 1);
                }
            }
        } else if (const schema::Color* c = std::get_if<schema::Color>(&value)) {
            const float v[4] = {c->r, c->g, c->b, c->a};
            for (const GraphMaterialLayout::Slot& s : layout.values) {
                if (s.reference != name) continue;
                if (s.type == shadergraph::PropertyType::Color || s.type == shadergraph::PropertyType::Vector4) done = write_vec(s.word, v, 4);
                else if (s.type == shadergraph::PropertyType::Vector3) done = write_vec(s.word, v, 3);
                else if (s.type == shadergraph::PropertyType::Vector2) done = write_vec(s.word, v, 2);
            }
        } else if (const schema::Vec4* q = std::get_if<schema::Vec4>(&value)) {
            const float v[4] = {q->x, q->y, q->z, q->w};
            for (const GraphMaterialLayout::Slot& s : layout.values) {
                if (s.reference != name) continue;
                if (s.type == shadergraph::PropertyType::Vector4 || s.type == shadergraph::PropertyType::Color) done = write_vec(s.word, v, 4);
                else if (s.type == shadergraph::PropertyType::Vector3) done = write_vec(s.word, v, 3);
                else if (s.type == shadergraph::PropertyType::Vector2) done = write_vec(s.word, v, 2);
            }
            if (!done && name.ends_with("_ST")) {
                const std::string_view base_ref = std::string_view(name).substr(0, name.size() - 3);
                for (const GraphMaterialLayout::Slot& s : layout.tilings) if (s.reference == base_ref) done = write_vec(s.word, v, 4);
            }
        } else if (const std::string* t = std::get_if<std::string>(&value)) {
            for (const GraphMaterialLayout::Slot& s : layout.textures) {
                if (s.reference != name) continue;
                if (t->empty()) { done = true; break; }
                const std::uint32_t index = textures.find(*t);
                if (index == 0) { unknown.push_back(name + ": texture " + *t + " is not loaded"); done = true; break; }
                const rhi::TextureType expected = s.type == shadergraph::PropertyType::Texture2DArray ? rhi::TextureType::Texture2DArray
                    : s.type == shadergraph::PropertyType::Texture3D ? rhi::TextureType::Texture3D
                    : s.type == shadergraph::PropertyType::Cubemap ? rhi::TextureType::TextureCube : rhi::TextureType::Texture2D;
                rhi::TextureType actual = expected;
                if (textures.texture_type(*t, actual) && actual != expected) {
                    const auto label = [](rhi::TextureType tt) {
                        return tt == rhi::TextureType::Texture3D ? "3D" : tt == rhi::TextureType::Texture2DArray ? "2D array" : tt == rhi::TextureType::TextureCube ? "cube" : "2D";
                    };
                    unknown.push_back(name + ": " + *t + " is a " + std::string(label(actual)) + " texture, expected " + std::string(label(expected)));
                    done = true;
                    break;
                }
                if (static_cast<std::size_t>(s.word) + 8 <= words.size()) {
                    words[s.word] = index;
                    words[s.word + 1] = textures.has_sampler_settings(*t) ? textures.material_sampler(textures.sampler_settings(*t), *t) : textures.sampler();
                    words[s.word + 2] = (s.type == shadergraph::PropertyType::Texture2D && textures.premultiplied(*t)) ? 1u : 0u;
                    const std::array<std::uint32_t, 2> sz = textures.size(*t);
                    const std::uint32_t w = sz[0] > 0 ? sz[0] : 1u, h = sz[1] > 0 ? sz[1] : 1u;
                    const float ts[4] = {1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h), static_cast<float>(w), static_cast<float>(h)};
                    (void)write_vec(s.word + 4, ts, 4);
                }
                done = true;
            }
        }
        if (!done) unknown.push_back(name);
    }
}

}  // namespace jage::renderer
