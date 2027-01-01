#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/shadergraph/graph.hpp"

namespace jage::assets { class Manifest; }

// Materials and per-instance overrides built in code (manual chapter 15, "Runtime materials").
namespace jage::renderer {

class Renderer;

[[nodiscard]] std::string runtime_material_key(std::uint64_t id);

[[nodiscard]] std::atomic<std::uint64_t>& graph_material_bytes() noexcept;  // the memory pool "graph-materials"
// A project's asset id and legacy id to file path, for guid: sub-graphs and includes (manual chapter 21).
struct GraphGuidMap : std::map<std::string, std::string> {
    using std::map<std::string, std::string>::map;
    std::map<std::string, assets::PixelSettings, std::less<>> pixels;  // by path below assets/: the pictures whose import makes other pixels than their file holds
};

// One project's shared guid map, built again only for another manifest snapshot or folder; one thread at a time.
class GraphGuidCache {
public:
    [[nodiscard]] std::shared_ptr<const GraphGuidMap> get(std::shared_ptr<const assets::Manifest> manifest, std::string_view assets_dir);

private:
    std::mutex mutex_;  // who asks while another builds the map waits for it
    std::shared_ptr<const assets::Manifest> manifest_;  // held, so a later snapshot never reuses its address
    std::string assets_dir_;
    std::shared_ptr<const GraphGuidMap> map_;
};

// A shader graph material asset's graph (manual chapter 21, "Graph materials"): what a runtime copy of it is built on.
struct GraphMaterialSource {
    std::string assets_dir;                      // the folder its "graph" and texture references resolve below
    shadergraph::Graph graph;                    // the properties and keywords a copy may set
    std::shared_ptr<const GraphGuidMap> guids;   // the project's map, shared; null reads the manifest beside assets_dir
    core::MemoryShare held = core::MemoryShare(graph_material_bytes());
    [[nodiscard]] bool load(std::string_view path, std::string& error);  // reads the graph and counts it for the pool
    void count() { held.set(shadergraph::held_bytes(graph)); }
    bool by_name = false;  // the project menu supplies the graph without a material asset
};

// Where a recorded graph material's own values sit in its property block: what a value write updates in place.
struct GraphMaterialLayout {
    struct Slot { std::string reference; shadergraph::PropertyType type = shadergraph::PropertyType::Float; std::uint32_t word = 0; };
    float gi_albedo = 0.5f;
    std::vector<Slot> gi_globals;
    std::vector<Slot> values;    // numbers, vectors, colours and matrices
    std::vector<Slot> tilings;   // a 2D texture's <reference>_ST
    std::vector<Slot> textures;  // texture slots (handle, sampler, texel size)
    std::vector<std::uint32_t> cutout_words;  // the textures the alpha is made from
};

// Property names are the material asset's, URP's names (_BaseColor, _Smoothness, _BaseMap_ST, ...) of the shader's property block;
// texture slots are the material asset's ("_BaseMap", "_BumpMap", ...).
class RuntimeMaterial {
public:
    explicit RuntimeMaterial(std::string_view shader = "Lit");
    explicit RuntimeMaterial(const MaterialAsset& from);
    explicit RuntimeMaterial(const SkyboxMaterial& from);
    // A copy of a shader graph material: its material JSON, the graph's properties by reference, its textures and keywords.
    RuntimeMaterial(std::shared_ptr<const GraphMaterialSource> graph, core::json::Value material);
    [[nodiscard]] bool is_graph() const noexcept { return graph_ != nullptr; }
    [[nodiscard]] bool is_skybox() const noexcept { return graph_ == nullptr && asset_.family() == MaterialFamily::Skybox; }
    [[nodiscard]] const SkyboxMaterial& skybox() const noexcept JAGE_LIFETIMEBOUND { return asset_.skybox; }
    [[nodiscard]] const GraphMaterialSource* graph() const noexcept { return graph_.get(); }
    [[nodiscard]] const core::json::Value& graph_material() const noexcept JAGE_LIFETIMEBOUND { return graph_material_; }
    // A copy of the material an entity's MeshRenderer names (an asset material bound with bind_material_asset, or a runtime one); Lit when unknown.
    RuntimeMaterial(const Renderer& renderer, ecs::World& world, ecs::Entity entity);
    bool set_shader(std::string_view shader);  // false: not a material library shader, or Decal
    [[nodiscard]] std::string_view shader() const noexcept JAGE_LIFETIMEBOUND { return graph_ != nullptr ? std::string_view("ShaderGraph") : std::string_view(asset_.shader); }
    // Numbers write float, integer, bool and enum fields (Unity's SetFloat on toggles); false: no such field.
    bool set_float(std::string_view name, float value);
    bool set_int(std::string_view name, std::int32_t value) { return set_float(name, static_cast<float>(value)); }
    bool set_color(std::string_view name, const schema::Color& value);
    bool set_vector(std::string_view name, const schema::Vec4& value);
    [[nodiscard]] bool get_float(std::string_view name, float& out) const;
    [[nodiscard]] bool get_color(std::string_view name, schema::Color& out) const;
    [[nodiscard]] bool get_vector(std::string_view name, schema::Vec4& out) const;
    bool set_string(std::string_view name, std::string_view value);
    [[nodiscard]] bool get_string(std::string_view name, std::string& out) const;
    // An asset reference or Renderer::texture_reference of a runtime or render texture; empty clears the slot.
    bool set_texture(std::string_view property, std::string_view reference);
    [[nodiscard]] std::string_view texture(std::string_view property) const JAGE_LIFETIMEBOUND;
    bool set_texture_scale(std::string_view property, const schema::Vec2& scale);    // the slot's _ST field: "_BaseMap" is _BaseMap_ST
    bool set_texture_offset(std::string_view property, const schema::Vec2& offset);
    // The keywords of the library shaders (_ALPHATEST_ON, _EMISSION, ...): each sets its property or flag.
    bool set_keyword(std::string_view keyword, bool enabled);
    [[nodiscard]] bool keyword(std::string_view keyword) const;
    [[nodiscard]] bool has_keyword(std::string_view keyword) const;  // whether set_keyword takes it for this material's shader
    void set_render_queue(std::int32_t queue) { queue_ = queue; changed(); }  // -1: the shader's queue
    [[nodiscard]] std::int32_t render_queue() const noexcept;
    [[nodiscard]] bool has_render_queue() const noexcept { return queue_ >= 0; }
    // What the material gives the temporal method (manual 15, "Temporal anti-aliasing"); set_float and get_float take both by name too.
    void set_temporal_response(TemporalResponse response);
    [[nodiscard]] TemporalResponse temporal_response() const noexcept;
    void set_reactive_scale(float scale);  // 0 to 1; a value outside is clamped, a non-finite one refused
    [[nodiscard]] float reactive_scale() const noexcept;
    // Whether the lying snow lies on it (manual 38, "Lying snow"); set_float and get_float take it as lying_snow, 0 or 1.
    void set_lying_snow(bool on);
    [[nodiscard]] bool lying_snow() const noexcept;
    // What the rain leaves on it (manual 38, "Wetness"); set_float and get_float take it as rain_wetness, 0 none, 1 film, 2 full.
    void set_rain_wetness(RainWetness w);
    [[nodiscard]] RainWetness rain_wetness() const noexcept;
    [[nodiscard]] const MaterialAsset& asset() const noexcept JAGE_LIFETIMEBOUND { return asset_; }
    [[nodiscard]] MaterialAsset resolved() const;  // the asset the renderer records: keyword flags applied
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    // Names what a record is built from (shader, keywords, textures, queue): equal on two materials or two moments, the record still fits.
    // A shader graph copy's value writes keep it.
    [[nodiscard]] std::uint64_t record_version() const noexcept { return record_; }

private:
    [[nodiscard]] static std::uint64_t next_record() noexcept;
    void changed(bool record = true) noexcept { ++version_; if (record) record_ = next_record(); }
    [[nodiscard]] const schema::Field* field(std::string_view name) const;
    [[nodiscard]] const shadergraph::Property* graph_property(std::string_view reference) const;
    bool set_graph_value(std::string_view name, core::json::Value value, bool record);
    MaterialAsset asset_;
    std::shared_ptr<const GraphMaterialSource> graph_;
    core::json::Value graph_material_;
    core::MemoryShare graph_held_ = core::MemoryShare(graph_material_bytes());  // graph_material_ as it was made
    std::map<std::string, bool, std::less<>> flags_;  // keywords without a property (_EMISSION)
    std::int32_t queue_ = -1;
    std::uint64_t version_ = 1;
    std::uint64_t record_ = next_record();
};

// The tiling and offset field of a texture slot: "_BaseMap" gives "_BaseMap_ST".
[[nodiscard]] std::string texture_st_field(std::string_view property);

// Values an instance draws with instead of its material's: the GPU record's colours, floats, tiling and textures.
class PropertyBlock {
public:
    using Value = std::variant<float, schema::Color, schema::Vec4, std::string>;
    void set_float(std::string_view name, float value) { set(name, value); }
    void set_color(std::string_view name, const schema::Color& value) { set(name, value); }
    void set_vector(std::string_view name, const schema::Vec4& value) { set(name, value); }  // _BaseMap_ST, _DetailAlbedoMap_ST
    void set_texture(std::string_view property, std::string_view reference) { set(property, std::string(reference)); }
    void set_texture_scale_offset(std::string_view property, const schema::Vec4& st) { set(texture_st_field(property), st); }
    bool remove(std::string_view name);
    void clear() { values_.clear(); ++version_; }
    [[nodiscard]] bool empty() const noexcept { return values_.empty(); }
    [[nodiscard]] const std::map<std::string, Value, std::less<>>& values() const noexcept JAGE_LIFETIMEBOUND { return values_; }
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    [[nodiscard]] std::uint64_t content_hash() const noexcept;  // of its names and values, the same for equal blocks whenever they were made
    // Writes the values into a copy of the base record; `unknown` names values without a twin in the record.
    void apply(GpuMaterial& record, TextureStore& textures, std::vector<std::string>& unknown) const;
    // Writes the values into a copy of a shader graph material's property block words; `unknown` names undeclared properties.
    void apply_graph(std::span<std::uint32_t> words, const GraphMaterialLayout& layout, TextureStore& textures, std::vector<std::string>& unknown) const;
    // True when this block overrides at least one declared texture slot of `layout` with a non-empty reference (splitting the draw batch).
    [[nodiscard]] bool has_graph_texture_override(const GraphMaterialLayout& layout) const noexcept;

private:
    void set(std::string_view name, Value v) { values_[std::string(name)] = std::move(v); ++version_; }
    std::map<std::string, Value, std::less<>> values_;
    std::uint64_t version_ = 1;
};

// What a bind compares to tell an unchanged material; a graph's reads its sub-graphs and include files.
[[nodiscard]] std::uint64_t material_content(const MaterialAsset& asset);
[[nodiscard]] std::uint64_t material_content(const RuntimeMaterial& graph_material);

}  // namespace jage::renderer
