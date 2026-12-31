#pragma once
#include <array>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shadergraph/graph.hpp"

// A shader graph material asset (manual chapter 21, "Graph materials"); colours are linear like every JAGE material.
namespace jage::shadergraph {

struct MaterialOptions {
    TargetMaterial material = TargetMaterial::Lit;
    Workflow workflow = Workflow::Metallic;
    SurfaceType surface = SurfaceType::Opaque;
    AlphaMode blend = AlphaMode::Alpha;
    bool alpha_clip = false;
    RenderFace face = RenderFace::Front;
    bool receive_shadows = true;
    bool cast_shadows = true;
    bool depth_normals = true;
    ZWriteControl zwrite = ZWriteControl::Auto;
    ZTest ztest = ZTest::LessEqual;
    bool preserve_specular = true;
    bool alpha_to_mask = false;
    bool clear_coat = false;  // the Lit sub-target's Clear Coat: not a material override
    StencilCompare stencil_compare = StencilCompare::Disabled;
    std::uint8_t stencil_ref = 0;
    std::uint8_t stencil_read_mask = 255;
    std::uint8_t stencil_write_mask = 255;
    StencilOp stencil_pass = StencilOp::Keep;
    StencilOp stencil_fail = StencilOp::Keep;
    StencilOp stencil_depth_fail = StencilOp::Keep;
    float gi_albedo = 0.5f;
    float fog_max = 1.0f;
    SubsurfaceMode subsurface = SubsurfaceMode::None;
    std::string diffusion_profile;
    float skin_lobe_sharp = 0.75f;
    float skin_lobe_broad = 1.25f;
    float skin_lobe_mix = 0.15f;
};

[[nodiscard]] std::string material_schema_name(std::string_view graph_reference);
// Registers (or replaces) the graph's material schema type; returns it.
const schema::Type* register_material_schema(const Graph& g, std::string_view graph_reference);
// The surface options a material renders with: the target's, the material's when the graph allows overrides.
[[nodiscard]] MaterialOptions material_options(const Graph& g, const core::json::Value& properties);
// Every property name material_options reads, whatever the graph allows, aliases included.
[[nodiscard]] std::vector<std::string_view> material_option_names();
// The variant's keyword values: the material's, else each keyword's default.
[[nodiscard]] std::map<std::string, int> material_keywords(const Graph& g, const core::json::Value& properties);
// A property's value for a material: the material's, else the graph's default (non-HDR colours linearised).
[[nodiscard]] std::array<float, 16> material_property_value(const Property& p, const core::json::Value& properties);
// A material asset JSON for a graph with every property at its default (the material a new graph gets).
[[nodiscard]] core::json::Value default_material(const Graph& g, std::string_view graph_reference, std::string_view name);
[[nodiscard]] float srgb_to_linear(float c);

}  // namespace jage::shadergraph
