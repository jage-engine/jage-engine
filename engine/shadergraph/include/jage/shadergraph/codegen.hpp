#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/library.hpp"

// One Slang file per keyword variant of a graph, in JAGE's names (manual chapter 21, "Generated code").
namespace jage::shadergraph {

// A sub-graph reference ("guid:<unity guid>", a path) to its graph.
using SubGraphResolver = std::function<bool(const std::string& reference, Graph& out, std::string& error)>;
// A Custom Function node's HLSL file reference to its text.
using IncludeResolver = std::function<bool(const std::string& reference, std::string& text, std::string& error)>;
[[nodiscard]] std::string function_metadata(std::string_view text);

// The geometry domain a generated shader targets: standard meshes, CDLOD terrain, CDLOD terrain with holes, or vegetation cells
// (manual 48, "Drawing"), whose vertex stage the engine owns.
enum class ShaderDomain : std::uint8_t { Mesh, Terrain, TerrainHoles, Vegetation };
[[nodiscard]] constexpr bool is_terrain_domain(ShaderDomain d) noexcept { return d == ShaderDomain::Terrain || d == ShaderDomain::TerrainHoles; }

struct GenerateOptions {
    std::map<std::string, int> keywords;   // reference -> value of this variant; absent keywords take their default
    SubGraphResolver resolve_subgraph;
    IncludeResolver resolve_include;
    std::string label;                     // the graph's name in the file header (its asset path)
    ShaderDomain domain = ShaderDomain::Mesh;
};

// One property of the material property block.
struct PropertySlot {
    std::string reference;       // _BaseColor; implicit textures of unconnected texture inputs: _SGTexture_<node>_<port>
    PropertyType type = PropertyType::Float;
    std::uint32_t offset = 0;    // first float4 slot in the block
    std::uint32_t slots = 1;     // float4 slots
    bool cutout = false;         // a texture the alpha or its clip threshold is made from (mesh domain)
    bool implicit = false;       // not a blackboard property: a texture of a node input, not shown in the inspector
    std::array<float, 16> value{};
    std::string texture;         // textures: the default texture reference
    TextureDefault texture_default = TextureDefault::White;
    bool use_tiling_offset = false;
    SamplerFilter filter = SamplerFilter::Linear;
    SamplerWrap wrap = SamplerWrap::Repeat;
    bool global = false;            // a Global declaration: the slot holds the index of the value in the renderer's global table
    std::uint32_t global_slots = 0; // global: the float4 slots of the value in that table
    std::uint32_t array_length = 0; // a global Vector4 array: its length (Property::array_length)
};

// Which blocks the master stack has (a block present but unconnected uses its default).
enum BlockMask : std::uint32_t {
    kBlockPosition = 1u << 0, kBlockNormal = 1u << 1, kBlockTangent = 1u << 2,
    kBlockBaseColor = 1u << 3, kBlockNormalTS = 1u << 4, kBlockNormalOS = 1u << 5, kBlockNormalWS = 1u << 6,
    kBlockMetallic = 1u << 7, kBlockSpecular = 1u << 8, kBlockSmoothness = 1u << 9, kBlockOcclusion = 1u << 10,
    kBlockEmission = 1u << 11, kBlockAlpha = 1u << 12, kBlockAlphaClipThreshold = 1u << 13, kBlockCoatMask = 1u << 14, kBlockCoatSmoothness = 1u << 15,
    kBlockThickness = 1u << 16, kBlockTranslucency = 1u << 17, kBlockPuddle = 1u << 18,
    kBlockMoves = 1u << 19,  // the Position block has an input: the vertex stage can move the surface
};

struct GeneratedShader {
    std::array<std::uint32_t, 4> texture_units{13, 0, 0, 1};  // 2D, array, 3D, cube
    std::array<bool, 4> sampler_texture_types{};
    bool ok = false;
    std::string source;
    std::vector<std::string> errors;       // why generation failed (a cycle, an unknown kind, a missing sub-graph)
    std::vector<std::string> unsupported;  // node kinds by name that have no JAGE twin (they generate their outputs' defaults)
    std::vector<std::string> issues;       // warnings: a node in a stage it cannot run in, a Global property read per material, ...
    std::vector<PropertySlot> properties;
    std::uint32_t block_slots = 0;         // float4 slots of the property block
    std::uint32_t requirements = 0;        // Requirement bits
    std::uint32_t blocks = 0;              // BlockMask bits
    std::string shadow_frame;              // what keeps a caster's shadow from resting: "Alpha follows Custom Function Leaves, whose fade reads sg_time"; empty: it rests
    std::vector<std::pair<std::string, int>> keywords;  // every keyword of the graph (and its sub-graphs) with the variant's value
    std::uint64_t hash = 0;                // fnv1a64 of the source with file functions identified by digest
};

[[nodiscard]] GeneratedShader generate(const Graph& graph, const GenerateOptions& options = {});

// The block descriptor of a Block node ("SurfaceDescription.BaseColor") and its mask bit (0: unknown).
[[nodiscard]] std::uint32_t block_bit(std::string_view descriptor) noexcept;

}  // namespace jage::shadergraph
