// source: own, manual 15 "The GPU record and render states"

// The material programs: pipelines per render state and keyword variant, scene copies and the terrain base map bake.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <utility>

#include "jage/renderer/camera_depth.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/confine.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "local_shadows.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

std::string hex(std::uint32_t v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s = "0x";
    bool lead = true;
    for (int shift = 28; shift >= 0; shift -= 4) {
        const std::uint32_t d = (v >> shift) & 0xFu;
        if (d == 0 && lead && shift != 0) continue;
        lead = false;
        s += kDigits[d];
    }
    return s;
}
// Locations follow the vertex entry's parameters (Slang's Metal numbering); buffer 0 is JAGE's 64-byte vertex.
constexpr r::VertexAttribute kMeshAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}};
// The particles' vertex streams: the mesh attributes plus the flipbook blend (TEXCOORD2) in the vertex's last 4 bytes
constexpr r::VertexAttribute kParticleAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}, {6, r::VertexFormat::Float, 60, 0, "TEXCOORD", 2}};
// Lit/GroundSplat: the mesh attributes plus the splat weights (TEXCOORD3) in a second stream
constexpr r::VertexAttribute kSplatAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}, {6, r::VertexFormat::Float4, 0, 1, "TEXCOORD", 3}};
// ShaderGraph using UV2/UV3: mesh attributes plus UV2/UV3 in a second 16-byte vertex stream
constexpr r::VertexAttribute kMeshUv23Attributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0},
    {6, r::VertexFormat::Float2, 0, 1, "TEXCOORD", 2}, {7, r::VertexFormat::Float2, 8, 1, "TEXCOORD", 3}};
// The terrain's grid point: position
constexpr r::VertexAttribute kPositionOnly[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};

// The stand-in surface of a mesh: position, normal, uv0
constexpr r::VertexAttribute kPositionNormalUv[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}};

enum class Streams : std::uint8_t { Mesh, MeshUv23, Particle, Position, Splat, PositionNormalUv };
std::span<const r::VertexAttribute> attributes_of(Streams s) {
    switch (s) {
        case Streams::MeshUv23: return kMeshUv23Attributes;
        case Streams::Particle: return kParticleAttributes;
        case Streams::Position: return kPositionOnly;
        case Streams::Splat: return kSplatAttributes;
        case Streams::PositionNormalUv: return kPositionNormalUv;
        default: return kMeshAttributes;
    }
}
std::uint32_t extra_stride_of(Streams s) {
    return (s == Streams::Splat || s == Streams::MeshUv23) ? 16u : 0u;
}

// The programs, indexed by Renderer::program_of; a null depth-normals or shadow entry skips that pass.
struct ProgramInfo { const char* file; const char* vs; const char* fs; const char* dn; const char* shadow_vs; const char* shadow_fs; Streams streams; bool variants; bool water; const char* specialised_vs = nullptr; const char* specialised_fs = nullptr; const char* specialised_dn = nullptr; const char* specialised_shadow_vs = nullptr; const char* specialised_shadow_fs = nullptr;  const char* dbuffer_fs = nullptr; const char* debug_fs = nullptr; const char* dbuffer_debug_fs = nullptr; };
constexpr ProgramInfo kPrograms[Renderer::kMaterialPrograms] = {
    {"lit.slang", "vsMain", "fsMain", "fsDepthNormals", nullptr, nullptr, Streams::Mesh, false, false, "vsLit", "fsLit", "fsLitDepthNormals"},
    {"particles.slang", "vsMain", "fsMain", "fsDepthNormals", nullptr, nullptr, Streams::Particle, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsMainDebug"},
    {"terrain_lit.slang", "vsMain", "fsMain", "fsDepthNormals", nullptr, nullptr, Streams::Mesh, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, "fsMainDBuffer", "fsMainDebug", "fsMainDBufferDebug"},
    // the impostors (manual chapter 15, "Impostors"): generic entries only, every bucket variant carries kLitSpecialised
    {"impostor.slang", "vsImpostor", "fsImpostor", "fsImpostorDepthNormals", "vsImpostorShadow", "fsImpostorShadow", Streams::Mesh, false, false, "vsImpostor", "fsImpostor", "fsImpostorDepthNormals", "vsImpostorShadow", "fsImpostorShadow"},
    // Lit/GroundSplat: Lit with the painted ground, its buckets always through the specialised entries (lit_bucket_variant)
    {"ground_splat.slang", "vsGroundSplat", "fsGroundSplat", "fsGroundSplatDepthNormals", nullptr, nullptr, Streams::Splat, false, false, "vsGroundSplatLit", "fsGroundSplatLit", "fsGroundSplatLitDepthNormals"},
    // JAGE/Water (manual 37): its own record, JAGE's vertex
    {"water.slang", "vsMain", "fsMain", nullptr, nullptr, nullptr, Streams::Mesh, true, true},
    // the far-field proxies (manual 15, "Far-field proxies"): generic entries only, casting through the shadow pass's own stages
    {"hlod.slang", "vsHlod", "fsHlod", "fsHlodDepthNormals", nullptr, nullptr, Streams::Mesh, false, false, "vsHlod", "fsHlod", "fsHlodDepthNormals"},
    // the world terrain (manual 15, "Terrain"): the patch's grid point in the position, the nodes in the draw buffer, its own casters
    {"terrain_cdlod.slang", "vsTerrain", "fsTerrain", "fsTerrainDepthNormals", "vsTerrainShadow", "fsTerrainShadow", Streams::Position, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsTerrainDebug"},
    // its holes variant: the same stages, each fragment stage discarding a cut quad last
    {"terrain_cdlod.slang", "vsTerrain", "fsTerrainHoles", "fsTerrainHolesDepthNormals", "vsTerrainShadow", "fsTerrainHolesShadow", Streams::Position, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsTerrainHolesDebug"},
    // sprites (manual 46): the unit quad placed by the record, its words in place of the inverse transpose; no prepass, no shadow
    {"sprite.slang", "vsSprite", "fsSprite", nullptr, nullptr, nullptr, Streams::Mesh, false, false},
    // sprite masks (manual 46, "Sprite masks"): the sprite quad with its cutoff, a fragment stage that discards below it and writes no colour
    {"sprite.slang", "vsSpriteMask", "fsSpriteMask", nullptr, nullptr, nullptr, Streams::Mesh, false, false},
    // waterfalls (manual 37, "Waterfalls"): their own record, JAGE's vertex
    {"water_fall.slang", "vsMain", "fsMain", nullptr, nullptr, nullptr, Streams::Mesh, true, true},
    {"world_text.slang", "vsText", "fsText", nullptr, nullptr, nullptr, Streams::Mesh, false, false},
    // the stand-in surfaces (manual 15, "Stand-in surfaces") of meshes, the world terrain and the plants; stand_in_requests names the same stages
    {"plain_lit.slang", "vsPlain", "fsPlain", "fsPlainDepthNormals", nullptr, nullptr, Streams::PositionNormalUv, false, false},
    {"plain_lit_terrain.slang", "vsPlainTerrain", "fsPlainTerrain", "fsPlainTerrainDepthNormals", "vsPlainTerrainShadow", "fsPlainTerrainShadow", Streams::Position, false, false},
    {"plain_lit_plants.slang", "vsPlainPlants", "fsPlainPlants", "fsPlainPlantsDepthNormals", "vsPlainPlantsShadow", "fsPlainPlantsShadow", Streams::Mesh, false, false},
};
// A shader graph program: the generated file's entries, JAGE's vertex, the play variant and the Debug variant per generated file.
constexpr ProgramInfo kGraphProgram = {"", "vsMain", "fsMain", "fsDepthNormals", "vsShadow", "fsShadow", Streams::Mesh, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsMainDebug"};
constexpr ProgramInfo kFlatGraphProgram = kGraphProgram;
constexpr ProgramInfo kGraphUv23Program = {"", "vsMain", "fsMain", "fsDepthNormals", "vsShadow", "fsShadow", Streams::MeshUv23, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsMainDebug"};
// Terrain surface hook graph programs: CDLOD terrain vertex stream and entries, compiled with JAGE_TERRAIN_DOMAIN=1.
constexpr ProgramInfo kTerrainGraphProgram = {"", "vsTerrain", "fsTerrain", "fsTerrainDepthNormals", "vsTerrainShadow", "fsTerrainShadow", Streams::Position, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsTerrainDebug"};
constexpr ProgramInfo kTerrainHolesGraphProgram = {"", "vsTerrain", "fsTerrainHoles", "fsTerrainHolesDepthNormals", "vsTerrainShadow", "fsTerrainHolesShadow", Streams::Position, false, false, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "fsTerrainHolesDebug"};
const ProgramInfo& info_of_domain(shadergraph::ShaderDomain domain, std::uint32_t requirements = 0) noexcept {
    if (domain == shadergraph::ShaderDomain::Terrain) return kTerrainGraphProgram;
    if (domain == shadergraph::ShaderDomain::TerrainHoles) return kTerrainHolesGraphProgram;
    if ((requirements & shadergraph::kNeedsUv23) != 0u) return kGraphUv23Program;
    if ((requirements & shadergraph::kFlatColour) != 0u) return kFlatGraphProgram;
    return kGraphProgram;
}
const ProgramInfo& info_of(std::uint32_t program) noexcept { return program < Renderer::kMaterialPrograms ? kPrograms[program] : kGraphProgram; }
const ProgramInfo& info_of(std::uint32_t program, shadergraph::ShaderDomain domain, std::uint32_t requirements = 0) noexcept {
    return program < Renderer::kMaterialPrograms ? kPrograms[program] : info_of_domain(domain, requirements);
}
std::string entry_name(const char* base, bool variants, std::uint32_t variant) { return variants ? std::string(base) + std::to_string(without_shadow_forms(variant) & ~static_cast<std::uint32_t>(kLitBounce | kLitSnow | kLitWet)) : std::string(base); }
// a specialised Lit variant's generic entry: "fsLit<12416>" (the variant without kLitSpecialised, and without kLitBounce, kLitSnow, kLitWet, kLitStraightEdges and kLitSunRead, which are defines)
std::uint32_t specialised_bits(std::uint32_t variant) noexcept { return without_shadow_forms(variant) & ~static_cast<std::uint32_t>(kLitSpecialised | kLitBounce | kLitSnow | kLitWet); }
std::string specialised_entry(const char* base, std::uint32_t variant) { return std::string(base) + "<" + std::to_string(specialised_bits(variant)) + ">"; }
// Terrain Lit, the world terrain and its surface graphs: their stochastic form (kLitStochastic) is the fragment stages compiled with JAGE_TERRAIN_CELLS
bool has_cells_form(const ProgramInfo& info) {
    return &info == &kPrograms[Renderer::kTerrainLitProgram] || &info == &kPrograms[Renderer::kTerrainProgram] || &info == &kPrograms[Renderer::kTerrainHolesProgram] || &info == &kTerrainGraphProgram ||
           &info == &kTerrainHolesGraphProgram;
}
// The world terrain's fixed programs: without kLitTerrainMasks their fragment stages compile with JAGE_TERRAIN_NO_MASKS, with kLitReduced their forward ones in the reduced lighting
bool has_masks_form(const ProgramInfo& info) { return &info == &kPrograms[Renderer::kTerrainProgram] || &info == &kPrograms[Renderer::kTerrainHolesProgram]; }
// The world terrain's programs, its graphs' and its stand-in: their draws near the camera are the relief's (kLitTerrainRelief), other nodes than a plain draw's
bool has_relief_form(const ProgramInfo& info) { return has_masks_form(info) || &info == &kTerrainGraphProgram || &info == &kTerrainHolesGraphProgram || &info == &kPrograms[Renderer::kStandInTerrainProgram]; }
// Terrain Lit: without kLitTerrainGroups its forward fragments compile with JAGE_TERRAIN_ONE_GROUP
bool has_groups_form(const ProgramInfo& info) { return &info == &kPrograms[Renderer::kTerrainLitProgram]; }
// The variant a program keeps apart: JAGE/Water and specialised Lit whole, the decal and debug bits where it has their entries, the terrains' cells, masks and groups forms, else none.
bool is_mesh_graph(const ProgramInfo& info) { return &info == &kGraphProgram || &info == &kFlatGraphProgram || &info == &kGraphUv23Program; }
bool shared_depth(const ProgramInfo& info, std::uint32_t variant) { return is_mesh_graph(info) && (variant & kLitGraphOpaque) != 0; }
bool is_graph(const ProgramInfo& info) { return is_mesh_graph(info) || &info == &kTerrainGraphProgram || &info == &kTerrainHolesGraphProgram; }
// lit.slang reads its instances from the store, where the terrain's nodes and the plants have none
bool lit_stands_for(shadergraph::ShaderDomain domain) { return domain == shadergraph::ShaderDomain::Mesh; }
// The bit of the program's form with the lying snow (Renderer::snow_bit)
std::uint32_t snow_form(const ProgramInfo& info) {
    return static_cast<std::uint32_t>(is_graph(info) ? kLitGraphSnow : kLitSnow);
}
// The bit of the program's wet form (Renderer::wet_bit)
std::uint32_t wet_form(const ProgramInfo& info) {
    const bool ground = has_cells_form(info) || is_mesh_graph(info);
    return static_cast<std::uint32_t>(ground ? kLitGroundWet : kLitWet);
}
std::uint32_t program_variant(const ProgramInfo& info, std::uint32_t variant) {
    if (info.variants || info.specialised_fs != nullptr) return variant;
    return variant & ((&info == &kFlatGraphProgram ? static_cast<std::uint32_t>(kLitGraphSingleProbe) : 0u) | static_cast<std::uint32_t>(kLitBounce) | snow_form(info) | wet_form(info) | (info.dbuffer_fs != nullptr ? static_cast<std::uint32_t>(kLitDBuffer) : 0u) | (info.debug_fs != nullptr ? static_cast<std::uint32_t>(kLitDebug) : 0u) |
                      (has_cells_form(info) ? static_cast<std::uint32_t>(kLitStochastic) : 0u) | (has_masks_form(info) ? static_cast<std::uint32_t>(kLitTerrainMasks | kTerrainFrameBits) : 0u) |
                      (has_groups_form(info) ? static_cast<std::uint32_t>(kLitTerrainGroups) : 0u) | (has_relief_form(info) ? static_cast<std::uint32_t>(kLitTerrainRelief | kLitTerrainReliefFlat) : 0u) |
                      (is_mesh_graph(info) ? static_cast<std::uint32_t>(kLitSkinSplit | kLitGraphOpaque | kLitReduced | kLitGraphCells) : 0u) | (info.dn != nullptr ? kLitStraightEdges | (has_sun_read(variant) ? static_cast<std::uint32_t>(kLitSunRead) : 0u) : 0u));
}
// A program's row, a graph's by its domain, so a terrain graph keeps its cells form apart as the world terrain does.
template <class Programs>
const ProgramInfo& program_row(const Programs& programs, std::uint32_t program) noexcept {
    if (program >= Renderer::kMaterialPrograms && program < programs.size() && programs[program] != nullptr) return info_of_domain(programs[program]->domain, programs[program]->requirements);
    return info_of(program);
}
// A fixed program's forward entry: the decal and the debug entries where it has them.
std::string fixed_forward_entry(const ProgramInfo& info, std::uint32_t variant) {
    const bool decals = info.dbuffer_fs != nullptr && (variant & kLitDBuffer) != 0;
    if (info.debug_fs != nullptr && (variant & kLitDebug) != 0) return decals ? info.dbuffer_debug_fs : info.debug_fs;
    return decals ? std::string(info.dbuffer_fs) : entry_name(info.fs, info.variants, variant & ~static_cast<std::uint32_t>(kLitDebug));  // the water's debug form is a define
}
r::CullMode cull_of(std::uint32_t unity_cull) { return unity_cull == 0 ? r::CullMode::None : unity_cull == 1 ? r::CullMode::Front : r::CullMode::Back; }
// Lit and Lit/GroundSplat: variant 0 is the every-path stage set, which draws what any specialised variant draws but stochastic sampling.
bool has_every_path(const ProgramInfo& info) { return info.specialised_fs != nullptr && std::strcmp(info.fs, info.specialised_fs) != 0; }
// The next variant to try for one the pack lacks: without the resolved sun shadow, without straight edges, without gi.bounce, dry, a graph's form without the ground's cells and with its clips, the world terrain's full lighting or the every-path stages, last without the lying snow; itself at the end.
std::uint32_t fallback_variant_of(const ProgramInfo& info, bool graph, std::uint32_t variant) {
    // a pack whose tiers have no resolved sun shadow, no straight shadow edges or no gi.bounce holds the forms without them
    if (&info == &kFlatGraphProgram && (variant & kLitGraphSingleProbe) != 0) return variant & ~static_cast<std::uint32_t>(kLitGraphSingleProbe);
    if (has_sun_read(variant)) return without_sun_read(variant);
    if (has_straight_edges(variant)) return without_straight_edges(variant);
    if ((variant & kLitBounce) != 0) return variant & ~static_cast<std::uint32_t>(kLitBounce);
    if ((variant & wet_form(info)) != 0) return variant & ~wet_form(info);
    if (is_mesh_graph(info) && (variant & kLitGraphCells) != 0) return variant & ~static_cast<std::uint32_t>(kLitGraphCells);
    std::uint32_t next = variant;
    if (graph) next &= ~static_cast<std::uint32_t>(kLitGraphOpaque | kLitReduced);
    else if (has_masks_form(info) && (variant & kTerrainFrameBits) != 0) next &= ~static_cast<std::uint32_t>(kTerrainFrameBits);
    else if (has_every_path(info)) next &= snow_form(info);
    else if (info.variants) next &= ~static_cast<std::uint32_t>(kLitDebug);
    return next != variant ? next : variant & ~snow_form(info);
}
// Variant bits only the forward fragment reads: vertex and depth-normals entries share their plain twins without them.
std::uint32_t forward_only_bits(const ProgramInfo& info) {
    const std::uint32_t lit = &info == &kPrograms[0] || &info == &kPrograms[Renderer::kGroundSplatProgram] ? static_cast<std::uint32_t>(kLitEmission | kLitSkin | kLitShore) : 0u;
    const std::uint32_t debug = info.specialised_fs != nullptr ? static_cast<std::uint32_t>(kLitDebug) : 0u;
    return lit | debug | (is_mesh_graph(info) ? static_cast<std::uint32_t>(kLitReduced) : 0u);
}
// The vertex entry of a mesh graph is fixed. Specialised vertices read no maps or decal buffers.
std::uint32_t vertex_variant(const ProgramInfo& info, std::uint32_t variant) noexcept {
    if (info.specialised_vs == nullptr || (variant & kLitSpecialised) == 0) return 0;
    return specialised_bits(variant) & ~forward_only_bits(info) & ~static_cast<std::uint32_t>(kLitStochastic | kLitSkinSplit | kLitDBuffer);
}
// The depth-normals entry's variant: the swash moves the alpha it clips by, so a clipped surface keeps that bit.
std::uint32_t depth_normals_form(const ProgramInfo& info, std::uint32_t variant) {
    return without_shadow_forms(variant) & ~(static_cast<std::uint32_t>(kLitBounce) | snow_form(info) | wet_form(info)) & ~(forward_only_bits(info) & ~((variant & kLitAlphaClip) != 0 ? static_cast<std::uint32_t>(kLitShore) : 0u));
}
// The programs whose forward fragment has a coverage form: Lit and the graphs of the mesh and vegetation domains.
bool clips_of_forward(const ProgramInfo& info) { return &info == &kPrograms[0] || is_mesh_graph(info); }
// The programs that read their inputs inside the covered part at several samples a pixel (JAGE_COVERED_INPUTS)
bool has_covered_form(const ProgramInfo& info) { return &info == &kPrograms[0] || &info == &kPrograms[Renderer::kHlodProgram] || is_mesh_graph(info); }
constexpr const char* kCoveredDefine = "JAGE_COVERED_INPUTS=1";
// The variants whose forward fragment looks the scene clipmap up: a frame without one draws them without the lookup (manual 15, "The form without a clipmap")
bool has_clipmap_form(const ProgramInfo& info, std::uint32_t variant) {
    for (const std::uint32_t p : {Renderer::kSpriteProgram, Renderer::kSpriteMaskProgram, Renderer::kStandInProgram, Renderer::kStandInTerrainProgram, Renderer::kStandInPlantsProgram}) if (&info == &kPrograms[p]) return false;
    if ((variant & static_cast<std::uint32_t>(kLitDebug | kLitBounce)) != 0 || (&info == &kPrograms[Renderer::kWaterProgram] && variant == kPlainWaterVariant)) return false;
    return (&info != &kPrograms[0] && &info != &kPrograms[Renderer::kGroundSplatProgram]) || (variant & kLitUnlit) == 0;
}
constexpr const char* kNoClipmapDefine = "JAGE_NO_CLIPMAP=1";
// The variants whose forward fragment reads the lights: a frame draws them without the light effects its world lacks (manual 15, "The light forms")
bool has_light_form(const ProgramInfo& info, std::uint32_t variant) { return has_clipmap_form(info, variant & ~static_cast<std::uint32_t>(kLitBounce)); }
struct FormDefine { StageGroup stages; const char* define; };
constexpr std::array<FormDefine, 5> kFormDefines{{{kNoClipmapStages, kNoClipmapDefine}, {kCoveredStages, kCoveredDefine}, {kPlainLightStages, "JAGE_PLAIN_LIGHTS=1"}, {kNoSunShadowStages, "JAGE_NO_SUN_SHADOW=1"}, {kNoPenumbraStages, "JAGE_NO_PENUMBRA=1"}}};
// What turns a stage into another form a pack may hold in its place, in the bits of CompileResult::other_forms: every set of the forms
constexpr std::array<StageGroup, (1u << kFormDefines.size()) - 1u> kFormTurns = [] {
    std::array<StageGroup, (1u << kFormDefines.size()) - 1u> turns{};
    for (std::uint32_t set = 1; set <= turns.size(); ++set)
        for (std::size_t f = 0; f < kFormDefines.size(); ++f) if ((set >> f & 1u) != 0) turns[set - 1] = static_cast<StageGroup>(turns[set - 1] | kFormDefines[f].stages);
    return turns;
}();
// The forms whose fragment lacks an effect; the others draw the same picture
constexpr StageGroup kLeanerStages = kNoClipmapStages | kLightStages | kNoPenumbraStages;
// How much of what `asked` draws the form `other` lacks, then how far the two are apart
int form_distance(StageGroup asked, StageGroup other) noexcept { return 16 * std::popcount(static_cast<std::uint32_t>(other & ~asked & kLeanerStages)) + std::popcount(static_cast<std::uint32_t>(other ^ asked)); }
bool light_form_exists(StageGroup group) noexcept { return (group & kLightStages) != kNoSunShadowStages; }
std::vector<std::string> formed_defines(std::vector<std::string> defines, StageGroup form) {
    std::erase_if(defines, [](const std::string& d) { return std::ranges::any_of(kFormDefines, [&](const FormDefine& f) { return d == f.define; }); });
    for (const FormDefine& f : kFormDefines) if ((form & f.stages) != 0) defines.emplace_back(f.define);
    return defines;
}
// The graph stages that write no light: the light functions of a graph's own code give none there (manual 21, "Passes that write no light")
constexpr const char* kNoLightDefine = "JAGE_NO_LIGHT=1";
int debug_view_of(StageGroup group) noexcept { return group & ~(kBlendedStages | kCoveredStages | kLeanerStages); }
// The turns a variant's forward stages have a form of; a debug view draws one form alone
StageGroup form_turns(const ProgramInfo& info, std::uint32_t variant) noexcept {
    return static_cast<StageGroup>((has_covered_form(info) && (variant & kLitDebug) == 0 ? kCoveredStages : 0u) | (has_clipmap_form(info, variant) ? kNoClipmapStages : 0u) | (has_light_form(info, variant) ? kLightStages | kNoPenumbraStages : 0u));
}
// The group a variant's stages are kept by, the one rule of the draws, the census, the pack and the worker: what the frame asks, as far as the variant has a form of it.
StageGroup stage_debug_group(const ProgramInfo& info, std::uint32_t variant, StageGroup group) noexcept {
    return static_cast<StageGroup>((group & (kBlendedStages | form_turns(info, variant))) | ((variant & kLitDebug) != 0 ? debug_view_of(group) : 0));
}

// The stages of a set and what stands in for one the pack lacks: another of its forms first, then the next variant.
struct StageForm {
    std::uint32_t variant = 0;
    StageGroup group = 0;
    bool operator==(const StageForm&) const = default;
};
StageForm next_form(const ProgramInfo& info, bool graph, StageForm at, StageGroup asked, std::uint32_t held) {
    if (held != 0 && at.group == stage_debug_group(info, at.variant, asked)) {
        // the code too many draws the same picture, the code too few does not
        const StageGroup forms = form_turns(info, at.variant);
        StageGroup best = at.group;
        for (std::size_t t = 0; t < kFormTurns.size(); ++t) {
            const StageGroup other = static_cast<StageGroup>(at.group ^ (kFormTurns[t] & forms));
            if ((held >> t & 1u) != 0 && other != at.group && light_form_exists(other) && (best == at.group || form_distance(at.group, other) < form_distance(at.group, best))) best = other;
        }
        if (best != at.group) return {at.variant, best};
    }
    const std::uint32_t next = fallback_variant_of(info, graph, at.variant);
    return next != at.variant ? StageForm{next, stage_debug_group(info, next, asked)} : at;
}

// One stage of a program variant: the member of MaterialStages it fills and the request.
struct StageAsk {
    StageSlot slot;
    std::string file, entry;
    r::ShaderStage stage;
    std::vector<std::string> defines, disabled_warnings;
    StageGroup forms = 0;  // the stage groups a pack holds it with or without
};

r::Format device_shadow_format(r::Device& dev) noexcept {
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    if (dev.supports_format(r::Format::R32Float, need)) return r::Format::R32Float;
    if (dev.supports_format(r::Format::R16Float, need)) return r::Format::R16Float;
    return r::Format::RGBA8Unorm;
}

// The stages a program variant draws with, in build order; `layers` and `plane` add the depth-normals fragment with those targets, `shadow` the shadow caster stages.
std::vector<StageAsk> stage_asks(const ProgramInfo& info, std::string_view file, std::uint32_t variant, bool layers, const std::vector<std::string>& warnings, bool motion = false, bool depth = false, bool ldr = false, r::Format shadow_fmt = r::Format::R32Float, StageGroup debug_group = 0, bool shadow = false, bool coverage = false, bool plane = false) {
    std::vector<StageAsk> asks;
    const std::string f(file);
    const bool specialised = info.specialised_fs != nullptr && (variant & kLitSpecialised) != 0;
    const bool bounce = (variant & kLitBounce) != 0, snow = (variant & snow_form(info)) != 0, wet = (variant & wet_form(info)) != 0;
    const bool terrain_domain = &info == &kTerrainGraphProgram || &info == &kTerrainHolesGraphProgram;
    const bool uv23_graph = &info == &kGraphUv23Program;
    const bool relief = has_relief_form(info) && (variant & kLitTerrainRelief) != 0, flat_relief = relief && (variant & kLitTerrainReliefFlat) != 0;
    auto with_domain = [&](std::vector<std::string> defs, bool add_packed = false, bool add_half = false) {
        // the stages that name the samples they cover
        if ((&info == &kPrograms[0] && (!specialised || (variant & (kLitAlphaClip | kLitLodFade)) != 0)) || (&info == &kPrograms[Renderer::kGroundSplatProgram] && (variant & kLitLodFade) != 0)) defs.emplace_back("JAGE_LIT_CUTOUT=1");
        if (relief) defs.emplace_back("JAGE_TERRAIN_RELIEF=1");
        if (flat_relief) defs.emplace_back("JAGE_RELIEF_FLAT=1");
        if (terrain_domain) defs.insert(defs.begin(), "JAGE_TERRAIN_DOMAIN=1");
        else {
            if (uv23_graph) defs.insert(defs.begin(), "JAGE_GRAPH_UV23=1");
            if (is_mesh_graph(info) && (variant & kLitGraphCells) != 0) defs.emplace_back("JAGE_TERRAIN_SAMPLE_CELLS=1");
        }
        if (add_packed && shadow_fmt == r::Format::RGBA8Unorm) defs.emplace_back("JAGE_SHADOW_PACKED=1");
        if (add_half && shadow_fmt == r::Format::R16Float) defs.emplace_back("JAGE_SHADOW_HALF=1");
        return defs;
    };
    // the cells form reads its layers through stochastic.slang in the fragment stages that sample them
    const bool cells = has_cells_form(info) && (variant & kLitStochastic) != 0;
    const bool no_masks = has_masks_form(info) && (variant & kLitTerrainMasks) == 0;
    const bool skin_split = (&info == &kPrograms[0] || is_mesh_graph(info)) && (variant & kLitSkinSplit) != 0;
    const bool graph_opaque = is_mesh_graph(info) && (variant & kLitGraphOpaque) != 0;
    const bool graph_reduced = is_mesh_graph(info) && (variant & kLitReduced) != 0;
    const bool terrain_reduced = has_masks_form(info) && (variant & kLitReduced) != 0;
    const bool water_debug = info.water && (variant & kLitDebug) != 0;
    auto with_cells = [&](std::vector<std::string> defs, bool add_skin = false) {
        if (cells) defs.emplace_back("JAGE_TERRAIN_CELLS=1");
        if (water_debug) defs.emplace_back("JAGE_WATER_DEBUG=1");
        if (no_masks) defs.emplace_back("JAGE_TERRAIN_NO_MASKS=1");
        if (add_skin && skin_split) defs.emplace_back("JAGE_FORWARD_SKIN=1");
        if (graph_opaque) defs.emplace_back("JAGE_GRAPH_OPAQUE=1");
        if (&info == &kFlatGraphProgram && (variant & kLitGraphSingleProbe) != 0) defs.emplace_back("JAGE_GRAPH_SINGLE_PROBE=1");
        if (graph_reduced) defs.emplace_back("JAGE_GRAPH_REDUCED=1");
        // the forward fragments alone light: the frame's reduced form and its shadow kernel
        if (terrain_reduced) defs.emplace_back("JAGE_TERRAIN_REDUCED=1");
        const std::uint32_t kernel = terrain_reduced ? without_straight_edges(variant) : 0u;
        if ((kernel & kLitPcf0) != 0) defs.emplace_back("JAGE_TERRAIN_PCF=0");
        if ((kernel & kLitPcf1) != 0) defs.emplace_back("JAGE_TERRAIN_PCF=1");
        return defs;
    };
    asks.push_back({StageSlot::Vs, f, specialised ? specialised_entry(info.specialised_vs, vertex_variant(info, variant)) : std::string(info.vs), r::ShaderStage::Vertex, with_domain({}), warnings});
    const StageGroup forms = form_turns(info, variant), form = static_cast<StageGroup>(forms & debug_group), covered_form = static_cast<StageGroup>(forms & kCoveredStages);
    if ((form & kCoveredStages) != 0) {
        StageAsk forward = asks.back();
        forward.slot = StageSlot::VsCovered;
        forward.defines = formed_defines(std::move(forward.defines), kCoveredStages);
        forward.forms = covered_form;
        asks.push_back(std::move(forward));
    }
    auto with_forward = [&](std::vector<std::string> defs) {
        if (const int view = debug_view_of(debug_group); (variant & kLitDebug) != 0 && view != 0) defs.emplace_back("JAGE_DEBUG_GROUP=" + std::to_string(view));
        if ((debug_group & kBlendedStages) != 0) defs.emplace_back("JAGE_BLENDED=1");
        if (bounce) defs.emplace_back("JAGE_GI_BOUNCE=1");
        if (snow) defs.emplace_back("JAGE_SNOW=1");
        if (wet && (!relief || flat_relief)) defs.emplace_back("JAGE_WET=1");  // the relief's form holds it
        if (has_straight_edges(variant)) defs.emplace_back("JAGE_STRAIGHT_EDGES=1");
        if (has_sun_read(variant)) defs.emplace_back("JAGE_SUN_READ=1");
        if (has_groups_form(info) && (variant & kLitTerrainGroups) == 0) defs.emplace_back("JAGE_TERRAIN_ONE_GROUP=1");
        if ((&info == &kPrograms[Renderer::kHlodProgram] || &info == &kPrograms[Renderer::kImpostorProgram]) && (variant & kLitLodFade) != 0) defs.emplace_back("JAGE_FADE_SAMPLES=1");
        return formed_defines(std::move(defs), form);
    };
    const std::string fs = specialised ? specialised_entry(info.specialised_fs, variant) : fixed_forward_entry(info, variant);
    asks.push_back({StageSlot::Fs, f, fs, r::ShaderStage::Fragment, with_forward(with_cells(with_domain({}, true), true)), warnings, forms});
    if (motion) asks.push_back({StageSlot::FsMotion, f, fs, r::ShaderStage::Fragment, with_forward(with_cells(with_domain({"JAGE_FORWARD_MOTION=1"}, true), true)), warnings, forms});
    if (depth) asks.push_back({StageSlot::FsDepth, f, fs, r::ShaderStage::Fragment, with_forward(with_cells(with_domain({"JAGE_FORWARD_DEPTH=1"}, true), true)), warnings, forms});
    if (ldr) asks.push_back({StageSlot::FsLdr, f, fs, r::ShaderStage::Fragment, with_forward(with_cells(with_domain({"JAGE_SCENE_LDR=1"}, true))), warnings, forms});
    if (coverage && clips_of_forward(info)) {
        // named without the bits that only shade: variants that clip alike draw one coverage stage
        const std::string clips = specialised ? specialised_entry(info.specialised_fs, depth_normals_form(info, variant) & ~static_cast<std::uint32_t>(kLitDBuffer | kLitSkinSplit)) : std::string(info.fs);
        asks.push_back({StageSlot::FsCoverage, f, clips, r::ShaderStage::Fragment, formed_defines(with_domain({"JAGE_FORWARD_COVERAGE=1"}), static_cast<StageGroup>(form & kCoveredStages)), warnings, covered_form});
    }
    if (info.dn != nullptr) {
        const std::string dn = specialised ? specialised_entry(info.specialised_dn, depth_normals_form(info, variant)) : entry_name(info.dn, info.variants, variant);
        // the world terrain's depth-normals stage reads no layer: only Terrain Lit's takes the cells
        const auto dn_defs = [&](std::vector<std::string> defs) { std::vector<std::string> out = &info == &kPrograms[Renderer::kTerrainLitProgram] ? with_cells(with_domain(std::move(defs))) : with_domain(std::move(defs)); if (skin_split && is_mesh_graph(info)) out.emplace_back("JAGE_FORWARD_SKIN=1"); if (graph_opaque) out.emplace_back("JAGE_GRAPH_OPAQUE=1"); if (is_graph(info)) out.emplace_back(kNoLightDefine); return out; };
        asks.push_back({StageSlot::Dn, f, dn, r::ShaderStage::Fragment, dn_defs({}), warnings});
        if (layers && !plane) asks.push_back({StageSlot::DnLayers, f, dn, r::ShaderStage::Fragment, dn_defs({"JAGE_PREPASS_LAYERS=1"}), warnings});
        if (plane && !layers) asks.push_back({StageSlot::DnPlane, f, dn, r::ShaderStage::Fragment, dn_defs({"JAGE_PREPASS_PLANE=1"}), warnings});
        if (plane && layers) asks.push_back({StageSlot::DnLayersPlane, f, dn, r::ShaderStage::Fragment, dn_defs({"JAGE_PREPASS_LAYERS=1", "JAGE_PREPASS_PLANE=1"}), warnings});
    }
    if (shadow && info.shadow_vs != nullptr) {
        const bool generic_shadow = specialised && info.specialised_shadow_vs != nullptr;
        const std::uint32_t shadow_v = lit_caster_variant(variant);
        asks.push_back({StageSlot::ShadowVs, f, generic_shadow ? specialised_entry(info.specialised_shadow_vs, shadow_v) : std::string(info.shadow_vs), r::ShaderStage::Vertex, with_domain({}), warnings});
        asks.push_back({StageSlot::ShadowFs, f, generic_shadow ? specialised_entry(info.specialised_shadow_fs, shadow_v) : entry_name(info.shadow_fs, info.variants, shadow_v), r::ShaderStage::Fragment, with_domain(is_graph(info) ? std::vector<std::string>{kNoLightDefine} : std::vector<std::string>{}, true, true), warnings});
    }
    return asks;
}
}  // namespace

std::uint32_t Renderer::program_of(std::string_view shader) noexcept {
    for (const EngineShader& s : engine_shaders()) if (s.name == shader) return s.program;
    switch (material_family(shader)) { case MaterialFamily::Particles: return 1; case MaterialFamily::Terrain: return 2; default: return 0; }
}
// programs past kMaterialPrograms are shader graphs: a DepthNormals pass and a ShadowCaster pass of their own
bool Renderer::program_is_water(std::uint32_t program) noexcept { return info_of(program).water; }
bool Renderer::program_has_depth_normals(std::uint32_t program) noexcept { return info_of(program).dn != nullptr; }
bool Renderer::program_has_shadow_stages(std::uint32_t program) noexcept { return info_of(program).shadow_vs != nullptr; }
bool Renderer::program_casts_shadows(std::uint32_t program) noexcept { return !info_of(program).water; }
std::uint32_t Renderer::program_extra_stride(std::uint32_t program) noexcept { return extra_stride_of(info_of(program).streams); }
std::uint32_t Renderer::program_extra_stride_of(std::uint32_t program) const noexcept {
    if (program < kMaterialPrograms) return program_extra_stride(program);
    const MaterialProgram* p = program < programs_.size() ? programs_[program].get() : nullptr;
    return p != nullptr ? extra_stride_of(info_of_domain(p->domain, p->requirements).streams) : 0u;
}
ExtraStreamKind Renderer::program_extra_kind_of(std::uint32_t program) const noexcept {
    const Streams s = program < kMaterialPrograms ? info_of(program).streams
                    : (program < programs_.size() && programs_[program] != nullptr) ? info_of_domain(programs_[program]->domain, programs_[program]->requirements).streams : Streams::Mesh;
    if (s == Streams::Splat) return ExtraStreamKind::Splat;
    if (s == Streams::MeshUv23) return ExtraStreamKind::Uv23;
    return ExtraStreamKind::None;
}
std::vector<Renderer::ForwardFragment> Renderer::forward_fragments() {
    std::vector<ForwardFragment> out;
    auto add = [&](const char* file, std::string entry) {
        for (const ForwardFragment& f : out) if (f.file == file && f.entry == entry) return;
        out.push_back({file, std::move(entry)});
    };
    for (const ProgramInfo& info : kPrograms) {
        if (info.specialised_fs == nullptr || has_every_path(info)) add(info.file, entry_name(info.fs, info.variants, 0));
        if (info.specialised_fs != nullptr) add(info.file, specialised_entry(info.specialised_fs, 0));
        if (info.dbuffer_fs != nullptr) add(info.file, info.dbuffer_fs);
        if (info.debug_fs != nullptr) add(info.file, info.debug_fs);
        if (info.dbuffer_debug_fs != nullptr) add(info.file, info.dbuffer_debug_fs);
    }
    return out;
}
bool Renderer::program_reads_scene_depth(std::uint32_t program) noexcept { return program_is_water(program); }
bool Renderer::program_reads_scene_color(std::uint32_t program) noexcept { return program_is_water(program); }

// A program's row (static storage) and its source file: a fixed program's file, a graph's generated file.
struct Renderer::StageSource {
    const ProgramInfo* info = nullptr;
    std::string file;
    bool graph = false;
    bool metal_quad_guard = false;
    MaterialPass pass = MaterialPass::Forward;
    bool fragment_only = false;
    bool on_first_use = false;  // ShaderDesc::on_first_use of what is made
    static StageSlot fragment_slot(MaterialPass p) noexcept {
        if (p == MaterialPass::DepthNormalsLayers) return StageSlot::DnLayers;
        if (p == MaterialPass::DepthNormalsPlane) return StageSlot::DnPlane;
        if (p == MaterialPass::DepthNormalsLayersPlane) return StageSlot::DnLayersPlane;
        if (p == MaterialPass::ForwardMotion) return StageSlot::FsMotion;
        if (p == MaterialPass::ForwardLdr) return StageSlot::FsLdr;
        if (p == MaterialPass::ForwardCoverage) return StageSlot::FsCoverage;
        return StageSlot::FsDepth;
    }
    static bool& failed(MaterialStages& st, MaterialPass p) noexcept {
        if (p == MaterialPass::DepthNormalsLayers) return st.layers_failed;
        if (p == MaterialPass::DepthNormalsPlane) return st.plane_failed;
        if (p == MaterialPass::DepthNormalsLayersPlane) return st.layers_plane_failed;
        if (p == MaterialPass::ForwardMotion) return st.motion_failed;
        if (p == MaterialPass::ForwardLdr) return st.ldr_failed;
        if (p == MaterialPass::ForwardCoverage) return st.coverage_failed;
        return st.depth_failed;
    }
    static std::string fragment_name(const std::string& name, MaterialPass p) {
        return name + (p == MaterialPass::DepthNormalsLayers ? " with the layers target" : p == MaterialPass::DepthNormalsPlane ? " with the plane target" : p == MaterialPass::DepthNormalsLayersPlane ? " with the layers and plane targets" : p == MaterialPass::ForwardMotion ? " with the velocity and depth targets" :
                       p == MaterialPass::ForwardLdr ? " (LDR)" : p == MaterialPass::ForwardCoverage ? " with its clips alone" : " with the depth target");
    }
    static StageRequest key_of(const StageAsk& a) {
        return StageRequest{a.file, a.entry, a.stage, a.defines, a.disabled_warnings};
    }
    static std::vector<StageAsk> asks_for(r::Device& device, const StageSource& source, std::uint32_t variant, StageGroup debug_group) {
        const MaterialPass p = source.pass;
        const bool shadow = p == MaterialPass::Shadow;
        auto asks = stage_asks(*source.info, source.file, variant, p == MaterialPass::DepthNormalsLayers || p == MaterialPass::DepthNormalsLayersPlane,
                               source.graph ? shadergraph::generated_disabled_warnings() : std::vector<std::string>{},
                               !shadow && p == MaterialPass::ForwardMotion, !shadow && p == MaterialPass::ForwardDepth, !shadow && p == MaterialPass::ForwardLdr,
                               device_shadow_format(device), shadow ? StageGroup{0} : debug_group, shadow, p == MaterialPass::ForwardCoverage,
                               p == MaterialPass::DepthNormalsPlane || p == MaterialPass::DepthNormalsLayersPlane);
        if (shadow) {
            const bool depth = shared_depth(*source.info, variant);
            std::erase_if(asks, [depth](const StageAsk& a) { return a.slot != StageSlot::ShadowVs && (depth || a.slot != StageSlot::ShadowFs); });
        } else if (source.fragment_only) {
            const StageSlot slot = fragment_slot(p);
            std::erase_if(asks, [slot](const StageAsk& a) { return a.slot != slot; });
        }
        return asks;
    }
    static void report_failure(MaterialStages& st, const std::string& label, const MaterialStagesOut::Failure& failure) {
        const MaterialPass p = failure.pass;
        if (p == MaterialPass::Forward) return;
        const std::string name = fragment_name(label, p);
        failed(st, p) = true;
        const char* effect = p == MaterialPass::DepthNormalsLayers ? "its draws are left out of the prepass" : is_depth_normals(p) ? "its frames search the sun's shadow in every fragment" : p == MaterialPass::ForwardCoverage ? "its draws shade in draw order" : "its draws leave velocity and depth as cleared";
        core::emit(core::Severity::Error, "renderer", failure.missing && p != MaterialPass::ForwardLdr ? name + " is not in the game's shader pack: " + effect : name + ": " + failure.error);
    }
};

// One stage of a variant as a thread made it, and the variant from its stages.
struct Renderer::StageWork {
    std::shared_ptr<Shader> shader;
    std::string error;
    bool ok = false, fresh = false;  // fresh: made here, in no cache yet

    static void reuse(const StageCache& cache, std::span<const StageAsk> asked, std::span<StageWork> out) {
        for (std::size_t i = 0; i < asked.size(); ++i) {
            if (out[i].ok) continue;
            const auto it = cache.map.find(StageSource::key_of(asked[i]));
            if (it == cache.map.end() || it->second == nullptr) continue;
            out[i].shader = it->second;
            out[i].ok = true;
        }
    }

    // What is not there yet, in one call: these stages share a source snapshot.
    static void build(r::Device& device, const StageSource& source, std::span<const StageAsk> asked, std::span<StageWork> out) {
        std::vector<std::size_t> lacking;
        std::vector<shaders::CompileRequest> requests;
        const auto guard = source.metal_quad_guard ? shaders::MetalQuadGuard::On : shaders::MetalQuadGuard::Off;
        for (std::size_t i = 0; i < asked.size(); ++i) {
            if (out[i].ok) continue;
            const StageAsk& a = asked[i];
            lacking.push_back(i);
            requests.push_back(shader_request(device, a.file, a.entry, a.stage, a.defines, a.disabled_warnings, std::source_location::current(), guard));
            if (a.forms != 0 && !shaders::compiler_available()) {
                StageGroup own = 0;
                for (const FormDefine& f : kFormDefines) if (std::ranges::find(a.defines, f.define) != a.defines.end()) own = static_cast<StageGroup>(own | f.stages);
                for (const StageGroup turn : kFormTurns) {
                    const StageGroup other = static_cast<StageGroup>(own ^ (turn & a.forms));
                    requests.back().other_forms.push_back(light_form_exists(other) ? formed_defines(a.defines, other) : a.defines);
                }
            }
        }
        if (requests.empty()) return;
        const shaders::UncheckedAnswers for_a_frame;
        std::vector<shaders::CompileResult> results = shaders::compile_stages(requests);
        for (std::size_t n = 0; n < lacking.size(); ++n) {
            const StageAsk& a = asked[lacking[n]];
            StageWork& w = out[lacking[n]];
            w.shader = std::make_shared<Shader>();
            w.shader->result = std::move(results[n]);
            w.ok = w.fresh = create_shader_object(device, a.file, a.entry, a.stage, *w.shader, w.error, source.on_first_use);
        }
    }

    static bool is_extra(const StageSource& source, StageSlot slot) { return source.pass != MaterialPass::Forward && source.pass != MaterialPass::Shadow && slot == StageSource::fragment_slot(source.pass); }

    // A stage the pack holds in another form alone is a missing shader where the set as a whole cannot take that form.
    static void ask_plainly(r::Device& device, const StageSource& source, std::span<const StageAsk> asked, std::span<StageWork> built) {
        const auto lacks = [&](std::size_t i) { return !built[i].ok && built[i].shader->result.missing; };
        const auto in_other_form = [&](std::size_t i) { return lacks(i) && built[i].shader->result.other_forms != 0; };
        bool any = false, base = false;
        std::uint32_t whole = ~0u;
        for (std::size_t i = 0; i < asked.size(); ++i) {
            any = any || in_other_form(i);
            if (!lacks(i) || is_extra(source, asked[i].slot)) continue;
            base = true;
            whole &= built[i].shader->result.other_forms;
        }
        if (!any || (base && whole != 0)) return;
        for (std::size_t i = 0; i < asked.size(); ++i) {
            if (!in_other_form(i)) continue;
            StageAsk again = asked[i];
            again.forms = 0;
            built[i] = {};
            build(device, source, {&again, 1}, built.subspan(i, 1));
        }
    }

    // In the order they were asked for, whichever thread built each: the first error is the variant's.
    static bool join(r::Device& device, const StageSource& source, std::span<const StageAsk> asked, std::span<StageWork> built, MaterialStagesOut& out) {
        const MaterialPass pass = source.pass;
        ask_plainly(device, source, asked, built);
        out.ok = pass != MaterialPass::Shadow || !asked.empty();
        for (std::size_t i = 0; i < asked.size(); ++i) {
            StageWork& w = built[i];
            if (w.ok) {
                if (w.fresh) out.made_stages.emplace_back(StageSource::key_of(asked[i]), w.shader);
                out.stages.stage(asked[i].slot) = std::move(w.shader);
                continue;
            }
            const bool extra = is_extra(source, asked[i].slot);
            MaterialStagesOut::Failure& failure = extra ? out.fragment : out.base;
            failure.pass = extra ? pass : MaterialPass::Forward;
            if (const shaders::CompileResult& made = w.shader->result; made.missing) failure.other_forms = made.other_forms & (failure.missing ? failure.other_forms : ~0u);  // every missing stage has one of these
            failure.missing = failure.missing || w.shader->result.missing;
            if (failure.error.empty()) failure.error = std::move(w.error);
            if (!extra || source.fragment_only) out.ok = false;
        }
        return out.ok;
    }

    // What a set the pack lacks draws through: the steps of next_form until one is there.
    template <class Make>
    static void fall_back(r::Device& device, const StageSource& source, StageForm at, MaterialStagesOut& out, Make&& make) {
        if (source.fragment_only || source.pass == MaterialPass::Shadow) return;
        const StageGroup asked = at.group;
        std::uint32_t held = out.base.other_forms;
        for (bool missing = out.base.missing; missing;) {
            const StageForm next = next_form(*source.info, source.graph, at, asked, held);
            if (next == at) break;
            auto step = std::make_unique<MaterialStagesOut>();
            const std::vector<StageAsk> asks = StageSource::asks_for(device, source, next.variant, next.group);
            std::vector<StageWork> built(asks.size());
            make(asks, built);
            missing = !join(device, source, asks, built, *step) && step->base.missing;
            held = step->base.other_forms;
            if (out.fallback != nullptr) std::move(out.fallback->made_stages.begin(), out.fallback->made_stages.end(), std::back_inserter(step->made_stages));
            out.fallback = std::move(step);
            out.fallback_variant = next.variant;
            out.fallback_group = next.group;
            at = next;
        }
    }
};

struct Renderer::PipelineJob {
    r::GraphicsPipelineDesc desc;
    std::vector<r::VertexAttribute> attributes;
    std::vector<r::VertexBufferLayout> buffers;
    std::string name, cause;
    r::PipelineHandle made;
    std::uint64_t number = 0;  // counted from 1 in the order they were asked
    bool done = false;
    bool refused = false;  // a listed one the driver was asked for and did not take
    bool first = false;  // stays ahead of the jobs a view orders (make_next)
    bool ahead = false;  // nothing drawn wants it: the counts leave it out (Renderer::want)
    platform::CallMarks marks = platform::CallMarks::current();  // of the thread that asks
    // The description with copies of what it views; its shaders stay the asker's.
    static std::shared_ptr<PipelineJob> of(const r::GraphicsPipelineDesc& desc, std::string_view cause) {
        auto job = std::make_shared<PipelineJob>();
        job->attributes.assign(desc.attributes.begin(), desc.attributes.end());
        job->buffers.assign(desc.vertex_buffers.begin(), desc.vertex_buffers.end());
        job->name = std::string(desc.name);
        job->cause = std::string(cause);
        job->desc = desc;
        job->desc.attributes = job->attributes;
        job->desc.vertex_buffers = job->buffers;
        job->desc.name = job->name;
        return job;
    }
    // a variant's stages instead of a pipeline, with the row and file set on the renderer's thread
    std::uint32_t variant = 0;
    StageGroup debug_group = 0;
    StageSource source;
    StageCache hits;
    std::unique_ptr<MaterialStagesOut> stages;
    // a fragment stage outside the material programs (make_fragment)
    std::unique_ptr<Shader> fragment;
    std::string file, entry, error;
    std::vector<std::string> defines;
    // its stages, each a thread's once taken; without any the job is one pipeline or fragment. What is not made yet counts in `left`.
    std::vector<StageAsk> asks;
    std::vector<StageRequest> keys;
    std::vector<StageWork> built;
    std::vector<bool> taken;
    bool begun = false;
    bool stepped = false;  // under the worker's mutex, with kWorkerSteps: no thread takes it before
    std::size_t left = 1;
};

Renderer::StageSource Renderer::stage_source(std::uint32_t program) const {
    const MaterialProgram& prog = *programs_[program];
    if (prog.graph) return {&info_of_domain(prog.domain, prog.requirements), prog.source_path, true, metal_quad_guard_};
    return {&kPrograms[program], kPrograms[program].file, false, metal_quad_guard_};
}

// Every stage of a request, reusing the stages at hand and asking each other one before giving up.
bool Renderer::build_stages(r::Device& device, const StageSource& source, std::uint32_t variant, MaterialStagesOut& out, StageGroup debug_group, const StageCache* hits) {
    const std::vector<StageAsk> asks = StageSource::asks_for(device, source, variant, debug_group);
    std::vector<StageWork> built(asks.size());
    const auto make = [&](std::span<const StageAsk> asked, std::span<StageWork> made) {
        if (hits != nullptr) StageWork::reuse(*hits, asked, made);
        StageWork::build(device, source, asked, made);
    };
    make(asks, built);
    if (!StageWork::join(device, source, asks, built, out)) StageWork::fall_back(device, source, {variant, debug_group}, out, make);
    return out.ok;
}

bool Renderer::program_reads_covered(std::uint32_t program) const noexcept { return has_covered_form(program_row(programs_, program)); }

StageGroup Renderer::stage_group(std::uint32_t program, std::uint32_t variant, bool transparent, const RenderSettings& settings, std::uint32_t samples) const noexcept {
    StageGroup asked = (variant & kLitDebug) != 0 ? debug_view_group(shader_debug_view(settings)) : StageGroup{0};
    if (covered_inputs(settings, samples)) asked |= kCoveredStages;
    if (no_clipmap(settings)) asked |= kNoClipmapStages;
    if (transparent && !low_profile_) asked |= kBlendedStages;  // the low profile's forms ask the material
    asked |= light_stages(settings);
    return stage_debug_group(program_row(programs_, program), variant, asked);
}

StageGroup Renderer::form_of(std::uint32_t program, std::uint32_t variant, StageGroup asked) const noexcept { return stage_debug_group(program_row(programs_, program), variant, asked); }

StageGroup Renderer::start_group(std::uint32_t program) const noexcept { return static_cast<StageGroup>(stage_group(program, 0, program == kParticlesProgram, {}, 1) & ~kLeanerStages); }

// The light forms, the leanest first: a bit each in light_listed_
namespace {
constexpr std::array<StageGroup, 3> kLightForms{kLightStages, kPlainLightStages, 0};
}

StageGroup Renderer::world_light_stages() const noexcept {
    if (!extractor_.planar_probes.empty()) return 0;
    bool sun = false;
    for (const ExtractedLight& l : lights_) {
        const bool directional = l.light.kind == LightKind::Directional;
        if (!directional && (l.light.profile.id != 0 || (l.light.kind == LightKind::Spot && l.light.cookie.id != 0))) return 0;
        sun = sun || (directional && l.light.shadows);
    }
    return sun ? kPlainLightStages : kLightStages;
}

StageGroup Renderer::penumbra_stage(const RenderSettings& settings) const noexcept { return penumbra_compiled_ && !penumbra_listed_ && settings.shadow_penumbra == ShadowPenumbraTier::Off ? kNoPenumbraStages : StageGroup{0}; }

StageGroup Renderer::light_stages(const RenderSettings& settings) const noexcept {
    const StageGroup penumbra = penumbra_stage(settings);
    if (census_running_) return static_cast<StageGroup>(census_light_stages_.front() | penumbra);
    StageGroup asked = reflections_wanted(settings) ? StageGroup{0} : passes_light_;
    if (settings.neutral_light) asked &= static_cast<StageGroup>(~kNoSunShadowStages);
    // the leanest of a list that holds what the world asks; one the list lacks is asked all the same, so its stages say what they miss
    for (std::size_t i = 0; i < kLightForms.size(); ++i)
        if ((light_listed_ >> i & 1u) != 0 && (kLightForms[i] & ~asked) == 0) { asked = kLightForms[i]; break; }
    return static_cast<StageGroup>(asked | penumbra);
}

void Renderer::list_light_forms(std::span<const StageGroup> forms) noexcept {
    light_listed_ = 0;
    for (std::size_t i = 0; i < kLightForms.size(); ++i) if (std::ranges::find(forms, kLightForms[i]) != forms.end()) light_listed_ = static_cast<std::uint8_t>(light_listed_ | 1u << i);
}

// A surface whose fuller form is not made yet asks that one and not the leaner one of its frame: an effect that appears is then in the same frame.
void Renderer::make_fuller_first(std::uint32_t samples, bool shade_once) {
    if (!fuller_first_ || capturing_) return;
    for (Bucket& b : buckets_) {
        const StageGroup leaner = b.debug_group;
        if ((leaner & kLightStages) == 0) continue;
        b.debug_group = static_cast<StageGroup>(leaner & ~kLightStages);
        const auto fuller = frame_forward_key(b, samples);
        MaterialPrograms made = forward_program(fuller, false);
        if (made == MaterialPrograms::Made) made = equal_programs(fuller, shade_once ? equal_pass(b, samples) : kEqualNone, false);
        if (made != MaterialPrograms::Making) b.debug_group = leaner;
    }
}

// What a surface may draw with while the worker makes the frame's form: the last frames' forms and those a list holds, the one that lacks least first.
void Renderer::settle_frame_forms(const RenderSettings& settings) {
    constexpr std::size_t kRemembered = 4;
    const StageGroup penumbra = penumbra_stage(settings), now = static_cast<StageGroup>((passes_no_clipmap_ ? kNoClipmapStages : 0) | light_stages(settings));
    if (now == passes_forms_ && !frame_forms_.empty() && !kept_forms_.empty()) return;
    passes_forms_ = now;
    std::erase(frame_forms_, now);
    frame_forms_.insert(frame_forms_.begin(), now);
    if (frame_forms_.size() > kRemembered) frame_forms_.pop_back();
    kept_forms_.assign(frame_forms_.begin() + 1, frame_forms_.end());
    const auto add = [&](StageGroup form) { if (form != now && std::ranges::find(kept_forms_, form) == kept_forms_.end()) kept_forms_.push_back(form); };
    add(static_cast<StageGroup>(now ^ kNoClipmapStages));
    for (std::size_t i = 0; i < kLightForms.size(); ++i) if ((light_listed_ >> i & 1u) != 0) add(static_cast<StageGroup>((now & kNoClipmapStages) | kLightForms[i] | penumbra));
    std::ranges::stable_sort(kept_forms_, {}, [&](StageGroup form) { return form_distance(now, form); });
}

StageGroup Renderer::pass_group(std::uint32_t program, std::uint32_t variant) const noexcept {
    const StageGroup forms = form_turns(program_row(programs_, program), variant);
    if (forms == 0) return 0;
    const MaterialProgram& p = *programs_[program];
    for (auto it = p.variants.lower_bound({variant, StageGroup{0}}); it != p.variants.end() && it->first.first == variant; ++it) if ((it->first.second & ~forms) == 0) return it->first.second;
    for (auto it = pending_stages_.lower_bound({program, variant, StageGroup{0}, MaterialPass::Forward}); it != pending_stages_.end() && std::get<0>(it->first) == program && std::get<1>(it->first) == variant; ++it)
        if ((std::get<2>(it->first) & ~forms) == 0 && std::get<3>(it->first) == MaterialPass::Forward) return std::get<2>(it->first);
    const bool covered = census_running_ ? census_covered_ : passes_covered_;
    const StageGroup frame = census_running_ ? static_cast<StageGroup>((census_no_clipmap_ ? kNoClipmapStages : 0) | census_light_stages_.front() | (census_settings_ != nullptr ? penumbra_stage(*census_settings_) : StageGroup{0})) : passes_forms_;
    return static_cast<StageGroup>(forms & ((covered ? kCoveredStages : 0) | frame));
}

// A program variant's stages, compiled on first use before recording; null when a stage does not compile, or while the worker makes them.
Renderer::MaterialStages* Renderer::material_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group, MaterialPass first_pass) JAGE_LIFETIMEBOUND {
    if (program >= programs_.size() || programs_[program] == nullptr) return nullptr;
    MaterialProgram& prog = *programs_[program];
    const ProgramInfo& info = prog.graph ? info_of_domain(prog.domain, prog.requirements) : kPrograms[program];
    variant = program_variant(info, variant);
    if (debug_group == kPassStages) debug_group = pass_group(program, variant);
    debug_group = stage_debug_group(info, variant, debug_group);
    const std::pair<std::uint32_t, StageGroup> key{variant, debug_group};
    if (prog.variants.contains(key)) return drawn_stages(program, variant, debug_group);
    const StageSource source = stage_source(program);
    const std::string label = prog.graph ? prog.graph_label : "material program " + source.file;
    const std::string cause = label + " variant " + hex(variant) + (debug_view_of(debug_group) != 0 ? " debug " + std::to_string(debug_view_of(debug_group)) : std::string()) + ((debug_group & kBlendedStages) != 0 ? " blended" : "") + ((debug_group & kCoveredStages) != 0 ? " covered" : "") + ((debug_group & kNoClipmapStages) != 0 ? " without a clipmap" : "") +
                              ((debug_group & kNoSunShadowStages) != 0 ? " with plain lights, no sun shadow" : (debug_group & kPlainLightStages) != 0 ? " with plain lights" : "") + ((debug_group & kNoPenumbraStages) != 0 ? " without penumbra" : "");
    MaterialStagesOut built;
    if (!request_stages({program, variant, debug_group, MaterialPass::Forward}, cause, built, first_pass)) return nullptr;
    StageForm drawn_as = built.fallback != nullptr ? StageForm{built.fallback_variant, built.fallback_group} : next_form(info, prog.graph, {variant, debug_group}, debug_group, 0);
    std::uint32_t& through = drawn_as.variant;
    StageGroup& through_group = drawn_as.group;
    // A variant the pack lacks came with the stages it then draws through.
    if (built.fallback != nullptr && !prog.variants.contains({through, through_group})) {
        pending_stages_.erase({program, through, through_group, MaterialPass::Forward});
        MaterialStages& other = prog.variants[{through, through_group}];
        other = std::move(built.fallback->stages);
        other.variant = through;
        other.debug_group = through_group;
        other.ok = built.fallback->ok;
        const std::string name = label + " variant " + std::to_string(through);
        if (!other.ok) core::emit(core::Severity::Error, "renderer", name + ": " + built.fallback->base.error);
        else StageSource::report_failure(other, name, built.fallback->fragment);
    }
    MaterialStages& st = prog.variants[key];
    st = std::move(built.stages);
    st.variant = variant;
    st.debug_group = debug_group;
    st.ok = built.ok;
    if (st.ok) {
        StageSource::report_failure(st, cause, built.fragment);
        return &st;
    }
    const std::string& error = built.base.error;
    const bool missing = built.base.missing;
    const std::string name = label + " variant " + std::to_string(variant);
    const std::uint32_t snow = snow_bit(program), wet = wet_bit(program), cells = is_mesh_graph(info) ? static_cast<std::uint32_t>(kLitGraphCells) : 0u;
    const bool other_form = built.fallback != nullptr && built.fallback->ok && through == variant;
    if (!other_form && is_mesh_graph(info) && lit_stands_for(prog.domain) && ((variant & ~(snow | cells)) == 0 || ((through & ~(snow | cells)) == 0 && built.fallback && !built.fallback->ok))) {
        for (auto& [shader, index] : graph_programs_) if (index == program) { index = kLitProgram; ++graph_remaps_; }
        core::emit(core::Severity::Error, "renderer", name + (missing ? " is not in the game's shader pack" : ": " + error) + "; its materials render with lit.slang");
        return nullptr;
    }
    if (!missing) {
        core::emit(core::Severity::Error, "renderer", name + ": " + error + (prog.graph ? "; its draws are left out" : ""));
        if (prog.graph && !lit_stands_for(prog.domain)) leave_graph_out(prog.shader);
        return nullptr;
    }
    // the pack may lack the next step too: the stages that come back say which form draws
    if (const MaterialStages* drawn = drawn_as != StageForm{variant, debug_group} ? material_stages(program, through, through_group) : nullptr; drawn != nullptr) {
        st.fallback = true;
        drawn_as = {drawn->variant, drawn->debug_group};
    }
    st.fallback_variant = through;
    st.fallback_group = through_group;
    const StageGroup lacks = st.fallback ? static_cast<StageGroup>(through_group & ~debug_group & kLeanerStages) : StageGroup{0};
    if (st.fallback && through == variant && lacks == 0) return drawn_stages(program, variant, debug_group);  // the same picture with the lookup and the inputs of the form the pack holds
    // the shaders library named each missing stage: say once what the variant's draws do instead
    const std::string head = name + " is not in the game's shader pack: its draws ";
    const std::uint32_t lights = static_cast<std::uint32_t>(kLitBounce) | snow | wet | cells, plain = without_shadow_forms(variant) & ~lights;
    std::string lost = has_straight_edges(variant) && !has_straight_edges(through) ? "without the straight shadow edges" : "";
    if ((variant & ~through & kLitBounce) != 0) lost += lost.empty() ? "without gi.bounce" : " and gi.bounce";
    if ((variant & ~through & snow) != 0) lost += lost.empty() ? "without the lying snow" : " and the lying snow";
    if ((variant & ~through & wet) != 0) lost += lost.empty() ? "without the wetness" : " and the wetness";
    const auto lose = [&](StageGroup stages, const char* what) { if ((lacks & stages) != 0) lost += (lost.empty() ? std::string("without ") : std::string(" and ")) + what; };
    lose(kNoClipmapStages, "the scene clipmap");
    lose(kPlainLightStages, "traced reflections, planar probes, cookies and light profiles");
    lose(kNoSunShadowStages, "the sun's shadow");
    lose(kNoPenumbraStages, "the variable penumbra");
    if ((variant & ~through & cells) != 0) lost += lost.empty() ? "without the ground's stochastic sampling" : " and the ground's stochastic sampling";
    const std::string and_lost = lost.empty() ? "" : ", " + lost, picture = lost.empty() ? "the same picture at a higher cost" : lost;
    if (!st.fallback) {
        core::emit(core::Severity::Error, "renderer", head + "are left out");
        if (prog.graph && !lit_stands_for(prog.domain)) leave_graph_out(prog.shader);
    } else if (has_sun_read(variant) && through == without_sun_read(variant)) core::emit(core::Severity::Warning, "renderer", head + "go through variant " + std::to_string(through) + ", which searches the sun's shadow in every fragment: " + picture);
    else if ((through & ~lights) == plain) core::emit(core::Severity::Warning, "renderer", head + "go through variant " + std::to_string(through) + and_lost);
    // the world terrain's reduced form the pack lacks draws through the full lighting, which keeps its stochastic sampling
    else if (!prog.graph && has_masks_form(info)) core::emit(core::Severity::Warning, "renderer", head + "go through variant " + std::to_string(through) + " with the full lighting, " + picture);
    else if ((variant & kLitStochastic) != 0 && cells == 0u)
        core::emit(core::Severity::Error, "renderer", head + "go through the every-path stages, which draw the plain tiling without stochastic sampling" + and_lost);
    else if (prog.graph) core::emit(core::Severity::Warning, "renderer", head + "go through variant " + std::to_string(through) + " with its clips, " + picture);
    else core::emit(core::Severity::Warning, "renderer", head + "go through the every-path stages, " + ((variant & kLitDebug) != 0 ? "without the debug view" + and_lost : picture));
    return drawn_stages(program, variant, debug_group);
}

const Renderer::MaterialStages* Renderer::drawn_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group) const noexcept JAGE_LIFETIMEBOUND {
    if (program >= programs_.size() || programs_[program] == nullptr) return nullptr;
    const MaterialProgram& p = *programs_[program];
    const std::uint32_t pv = program_variant(program_row(programs_, program), variant);
    const StageGroup g = debug_group == kPassStages ? pass_group(program, pv) : stage_debug_group(program_row(programs_, program), pv, debug_group);
    auto it = p.variants.find({pv, g});
    if (it != p.variants.end() && it->second.fallback) it = p.variants.find({it->second.fallback_variant, it->second.fallback_group});
    return it != p.variants.end() && it->second.ok ? &it->second : nullptr;
}
Renderer::MaterialStages* Renderer::drawn_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group) noexcept JAGE_LIFETIMEBOUND {
    return const_cast<MaterialStages*>(std::as_const(*this).drawn_stages(program, variant, debug_group));
}

bool Renderer::ask_material(std::string_view shader, std::uint32_t variant, bool layers, bool motion, bool depth, bool ldr, bool coverage, bool plane, StageGroup group) {
    const r::Format sfmt = shadow_atlas_format();
    const bool shadow = !layers && !plane && !motion && !depth && !ldr && !coverage;
    if (group < kPlainLightStages && census_light_stages_.size() > 1) {  // once for each light form of the census
        bool all = true;
        for (std::size_t i = 1; i < census_light_stages_.size(); ++i) all = ask_material(shader, variant, layers, motion, depth, ldr, coverage, plane, static_cast<StageGroup>(group | census_light_stages_[i])) && all;
        if (!all) return false;
    }
    if (group < kPlainLightStages) group = static_cast<StageGroup>(group | census_light_stages_.front());
    group = static_cast<StageGroup>(group | (census_covered_ ? kCoveredStages : 0) | (census_no_clipmap_ ? kNoClipmapStages : 0) | (census_settings_ != nullptr ? penumbra_stage(*census_settings_) : StageGroup{0}));
    std::vector<StageAsk> asks;
    if (is_graph_shader(shader)) {
        const MaterialStore::GraphShader* graph = materials_->graph_shader(shader);
        if (graph == nullptr) return false;
        const ProgramInfo& info = info_of_domain(graph->domain, graph->requirements);
        asks = stage_asks(info, graph->source_path, program_variant(info, layers || plane ? depth_normals_variant(kMaterialPrograms, variant) : variant), layers, shadergraph::generated_disabled_warnings(), motion, depth, ldr, sfmt, group, shadow, coverage, plane);
    } else {
        const std::uint32_t program = program_of(shader);
        const ProgramInfo& info = kPrograms[program];
        asks = stage_asks(info, info.file, program_variant(info, layers || plane ? depth_normals_variant(program, variant) : variant), layers, {}, motion, depth, ldr, sfmt, group, shadow, coverage, plane);
    }
    bool ok = true;
    // the layers, plane, motion, depth and ldr forms are one more stage of the variant, whose other stages its plain form asks
    for (const StageAsk& a : asks)
        if (plane ? a.slot == (layers ? StageSlot::DnLayersPlane : StageSlot::DnPlane) : layers ? a.slot == StageSlot::DnLayers : motion ? a.slot == StageSlot::FsMotion : depth ? a.slot == StageSlot::FsDepth : ldr ? a.slot == StageSlot::FsLdr : coverage ? a.slot == StageSlot::FsCoverage : true)
            ok = ask_shader(a.file, a.entry, a.stage, a.defines, a.disabled_warnings) && ok;
    return ok;
}

// A pending fragment keeps the pass out. A failed one uses the pass's normal fallback.
bool Renderer::fragment_ready(std::uint32_t program, MaterialStages& st, MaterialPass pass) {
    if (pass == MaterialPass::Forward) return true;
    const StageSlot slot = StageSource::fragment_slot(pass);
    if (StageSource::failed(st, pass) || st.stage(slot) != nullptr) return true;
    const auto& prog = *programs_[program];
    const std::string label = prog.graph ? prog.graph_label : "material program " + stage_source(program).file;
    const std::string name = label + " variant " + std::to_string(st.variant);
    MaterialStagesOut built;
    if (!request_stages({program, st.variant, st.debug_group, pass}, StageSource::fragment_name(name, pass), built)) return false;
    st.stage(slot) = std::move(built.stages.stage(slot));
    StageSource::report_failure(st, name, built.fragment);
    return true;
}

void Renderer::leave_graph_out(const std::string& shader) {
    if (std::find(left_out_graphs_.begin(), left_out_graphs_.end(), shader) == left_out_graphs_.end()) left_out_graphs_.push_back(shader);
}

// The program of a shader name; graph shaders build on first use, failing mesh graphs render as lit.slang, failing terrain and plant graphs are skipped.
std::uint32_t Renderer::material_program(std::string_view shader) {
    if (!is_graph_shader(shader)) return program_of(shader);
    if (const auto it = graph_programs_.find(shader); it != graph_programs_.end()) return it->second;
    const bool terrain_graph = is_terrain_graph_shader(shader);
    std::uint32_t index = 0;
    const MaterialStore::GraphShader* info = materials_->graph_shader(shader);
    const shadergraph::ShaderDomain domain = info != nullptr ? info->domain : shader.starts_with("TerrainGraphHoles:") ? shadergraph::ShaderDomain::TerrainHoles : terrain_graph ? shadergraph::ShaderDomain::Terrain
                                           : is_vegetation_graph_shader(shader) ? shadergraph::ShaderDomain::Vegetation : shadergraph::ShaderDomain::Mesh;
    const bool left_out = !lit_stands_for(domain);
    auto prog = std::make_unique<MaterialProgram>();
    prog->graph = true;
    prog->order = (std::uint64_t{1} << 63) | (core::fnv1a64(shader) >> 1);
    prog->domain = domain;
    prog->shader = std::string(shader);
    if (info != nullptr) {
        prog->requirements = info->requirements;
        prog->source_path = info->source_path;
        prog->graph_label = std::string(shader) + " (" + info->label + ")";
        index = static_cast<std::uint32_t>(programs_.size());
        programs_.push_back(std::move(prog));
        // Play needs only the metadata here. Its warm-up requests the exact variant on the worker.
        if (census_naming_) census_named_graphs_.emplace_back(shader);
        else if ((pipeline_maker_ == nullptr || capture_waits() || census_running_) && material_stages(index, 0) == nullptr && !left_out)
            index = kLitProgram;
    } else {
        if (left_out) {
            prog->variants[{0u, std::uint8_t{0}}].ok = false;
            leave_graph_out(prog->shader);
            index = static_cast<std::uint32_t>(programs_.size());
            programs_.push_back(std::move(prog));
        }
        core::emit(core::Severity::Error, "renderer", std::string(shader) + ": no generated shader" +
                   (left_out ? "; its draws are left out" : "; its materials render with lit.slang"));
    }
    graph_programs_.emplace(std::string(shader), index);
    return index;
}

std::uint32_t Renderer::program_requirements(std::uint32_t program) const noexcept {
    return program < programs_.size() && programs_[program] != nullptr ? programs_[program]->requirements : 0u;
}
bool Renderer::samples_terrain(std::uint32_t program) const noexcept {
    return program >= kMaterialPrograms && program < programs_.size() && programs_[program] != nullptr && !shadergraph::is_terrain_domain(programs_[program]->domain) &&
           (programs_[program]->requirements & shadergraph::kNeedsTerrainSample) != 0u;
}

bool msaa_depth_resolve_capable(const r::Capabilities& caps) noexcept {
    // WebGPU has no hardware resolve of R32Float: its slots form of the pass reads the samples from a texture bound by name
    const bool reads_samples = caps.binding != r::BindingModel::TextureSlots || caps.device_class == r::DeviceClass::WebGpu;
    return reads_samples && caps.backend != r::Backend::Gles && caps.hdr_targets;
}

bool Renderer::msaa_depth_resolve_supported() const noexcept {
    // the pass loads the samples unfiltered, and WebGPU's Sampled asks for a filterable format
    const bool webgpu = device_.capabilities().device_class == r::DeviceClass::WebGpu;
    return msaa_depth_resolve_capable(device_.capabilities()) &&
           device_.supports_format(r::Format::R32Float, webgpu ? r::TextureUsage::RenderTarget : r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
}

void Renderer::order_bucket(Bucket& b) const noexcept {
    b.program_order = b.program < programs_.size() && programs_[b.program] != nullptr ? programs_[b.program]->order : b.program;
    const GpuMesh* mesh = meshes_->mesh(b.mesh);
    b.mesh_order = mesh != nullptr ? mesh->key_hash : b.mesh;
    b.material_order = materials_->order_of(b.material);
}

void Renderer::collect_material_init_shaders(std::vector<shaders::CompileRequest>& out) const {
    const std::source_location where = std::source_location::current();
    const r::Format shadow_fmt = shadow_atlas_format();
    for (std::uint32_t p = 0; p < 3; ++p) {
        const ProgramInfo& info = kPrograms[p];
        for (const StageAsk& a : stage_asks(info, info.file, 0, false, {}, false, false, false, shadow_fmt, start_group(p)))
            out.push_back(shader_request(device_, a.file, a.entry, a.stage, a.defines, a.disabled_warnings, where));
    }
    for (const char* entry : {"fsCopy", "fsBoxDownsample", "fsCopyPremultiply", "fsPanelMip"}) {
        out.push_back(shader_request(device_, fullscreen_vertex_file("scene_copy.slang"), "vsMain", r::ShaderStage::Vertex, {}, {}, where));
        out.push_back(shader_request(device_, "scene_copy.slang", entry, r::ShaderStage::Fragment, {}, {}, where));
    }
    if (msaa_depth_resolve_supported()) {
        out.push_back(shader_request(device_, fullscreen_vertex_file("depth_resolve.slang"), "vsMain", r::ShaderStage::Vertex, {}, {}, where));
        out.push_back(shader_request(device_, "depth_resolve.slang", "fsResolveLinearDepth", r::ShaderStage::Fragment, {}, {}, where));
    }
    out.push_back(shader_request(device_, "terrain_lit.slang", "vsBasemap", r::ShaderStage::Vertex, {}, {}, where));
    out.push_back(shader_request(device_, "terrain_lit.slang", "fsBasemapAlbedo", r::ShaderStage::Fragment, {}, {}, where));
    out.push_back(shader_request(device_, "terrain_lit.slang", "fsBasemapMetallic", r::ShaderStage::Fragment, {}, {}, where));
}

void Renderer::init_material_slots() {
    if (!programs_.empty()) return;
    metal_quad_guard_ = shaders::metal_quad_guard() || core::in_test_scene();
    if (stage_cache_ == nullptr) stage_cache_ = std::make_unique<StageCache>();
    programs_.resize(kMaterialPrograms);
    for (std::uint32_t p = 0; p < kMaterialPrograms; ++p) {
        programs_[p] = std::make_unique<MaterialProgram>();
        programs_[p]->particle_streams = kPrograms[p].streams == Streams::Particle;
        programs_[p]->order = p;
    }
}

bool Renderer::init_material_programs(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-material-programs", "renderer");
    init_material_slots();
    // the URP programs compile now (every scene draws them), the particles' blended; the water variants on first use
    for (std::uint32_t p = 0; p < 3; ++p) if (material_stages(p, 0, start_group(p)) == nullptr) { error = std::string("material program ") + kPrograms[p].file + " did not compile"; return false; }
    // The opaque colour copy uses a bilinear blit or the 4 x 4 box mean.
    const r::Format copy_fmt = device_.capabilities().hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    opaque_copy_program_[0] = fullscreen_program("scene_copy.slang", "fsCopy", copy_fmt, 1, Blend::None, error);
    opaque_copy_program_[1] = fullscreen_program("scene_copy.slang", "fsBoxDownsample", copy_fmt, 1, Blend::None, error);
    blit_premultiply_program_ = fullscreen_program("scene_copy.slang", "fsCopyPremultiply", copy_fmt, 1, Blend::None, error);
    if (opaque_copy_program_[0] == nullptr || opaque_copy_program_[1] == nullptr || blit_premultiply_program_ == nullptr) return false;
    if (msaa_depth_resolve_supported()) {
        linear_depth_resolve_program_ = fullscreen_program("depth_resolve.slang", "fsResolveLinearDepth", r::Format::R32Float, 1, Blend::None, error);
        if (linear_depth_resolve_program_ == nullptr) return false;
    }
    // The terrain base map stores albedo with smoothness and metallic in separate targets.
    basemap_vs_ = std::make_unique<Shader>(); basemap_albedo_fs_ = std::make_unique<Shader>(); basemap_metallic_fs_ = std::make_unique<Shader>();
    if (!build_shader(device_, "terrain_lit.slang", "vsBasemap", r::ShaderStage::Vertex, *basemap_vs_, error)) return false;
    if (!build_shader(device_, "terrain_lit.slang", "fsBasemapAlbedo", r::ShaderStage::Fragment, *basemap_albedo_fs_, error)) return false;
    if (!build_shader(device_, "terrain_lit.slang", "fsBasemapMetallic", r::ShaderStage::Fragment, *basemap_metallic_fs_, error)) return false;
    for (int i = 0; i < 2; ++i) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = basemap_vs_->object.get();
        pd.fragment = (i == 0 ? basemap_albedo_fs_ : basemap_metallic_fs_)->object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = i == 0 ? r::Format::RGBA8Srgb : r::Format::R8Unorm;
        pd.name = i == 0 ? "terrain-basemap-albedo" : "terrain-basemap-metallic";
        basemap_pipelines_[i].describe(device_, pd);
    }
    return true;
}

// The stages alone: which pipelines are needed is known when something draws, and it asks for them then.
bool Renderer::make_stand_in_surfaces() {
    JAGE_PROFILE_ZONE("renderer.stand-in-surfaces", "renderer");
    init_material_slots();
    bool asked = false, ok = false;
    const auto prepare = [&] {
        asked = ok = true;
        for (std::uint32_t p = kStandInProgram; p < kMaterialPrograms; ++p) {
            MaterialStages* st = material_stages(p, 0);
            if (st == nullptr) { ok = false; continue; }
            for (const MaterialPass form : {MaterialPass::ForwardMotion, MaterialPass::ForwardDepth, MaterialPass::ForwardLdr, MaterialPass::DepthNormalsLayers})
                ok = fragment_ready(p, *st, form) && !StageSource::failed(*st, form) && ok;
            if (program_has_shadow_stages(p)) ok = shadow_stages(p, 0) != nullptr && ok;
        }
    };
    make_side_by_side(kMaterialPrograms - kStandInProgram, prepare);
    if (!asked) prepare();
    return ok;
}

// What stands for a bucket: opaque surfaces that place their vertices as every mesh does, the world terrain's and the plants'.
std::uint32_t Renderer::stand_in_program(const Bucket& b, bool caster) const noexcept {
    if (b.transparent || (b.outline && !caster) || b.sprite_stencil != 0) return kMaterialPrograms;  // a caster's outline is its clip
    if (b.program >= kMaterialPrograms) {
        const MaterialProgram* p = b.program < programs_.size() ? programs_[b.program].get() : nullptr;
        if (p == nullptr) return kMaterialPrograms;
        if (p->domain == shadergraph::ShaderDomain::Terrain || p->domain == shadergraph::ShaderDomain::TerrainHoles) return b.draw_buffer.valid() ? kStandInTerrainProgram : kMaterialPrograms;
        if (p->domain == shadergraph::ShaderDomain::Vegetation) return b.vegetation != 0xFFFFFFFFu ? kStandInPlantsProgram : kMaterialPrograms;
        return p->domain == shadergraph::ShaderDomain::Mesh && !b.draw_buffer.valid() ? kStandInProgram : kMaterialPrograms;
    }
    if (b.program == kTerrainProgram || b.program == kTerrainHolesProgram) return b.draw_buffer.valid() ? kStandInTerrainProgram : kMaterialPrograms;
    if (b.draw_buffer.valid()) return kMaterialPrograms;
    switch (b.program) {
        case kLitProgram: case kTerrainLitProgram: case kGroundSplatProgram: case kHlodProgram: return kStandInProgram;
        default: return kMaterialPrograms;
    }
}

void Renderer::take_stand_in(Bucket& b, std::uint32_t program) {
    b.stands_for = b.program;
    b.program = program;
    b.shader = "stand-in";
    // the skin's pass has two targets more, the terrain's relief other nodes
    b.variant = (b.skin_split ? static_cast<std::uint32_t>(kLitSkinSplit) : 0u) | (program == kStandInTerrainProgram ? b.variant & static_cast<std::uint32_t>(kLitTerrainRelief) : 0u);
    RenderState plain;
    plain.cull = unpack_render_state(b.render_state).cull;
    b.render_state = make_render_state(plain);
    b.stencil_state = 0;
    b.debug_group = 0;
}

// Binds every parameter buffer a program's stages declare by name.
const Renderer::Shader* Renderer::stage_of(const MaterialStages& st, MaterialPass pass) noexcept {
    if (pass == MaterialPass::DepthNormals) return st.dn.get();
    if (pass == MaterialPass::DepthNormalsLayers) return st.dn_layers.get();
    if (pass == MaterialPass::DepthNormalsPlane) return st.dn_plane.get();
    if (pass == MaterialPass::DepthNormalsLayersPlane) return st.dn_layers_plane.get();
    if (pass == MaterialPass::ForwardLdr && st.fs_ldr != nullptr) return st.fs_ldr.get();
    if (pass == MaterialPass::ForwardDepth && st.fs_depth != nullptr) return st.fs_depth.get();
    if (pass == MaterialPass::ForwardCoverage) return st.fs_coverage.get();
    if (pass == MaterialPass::Occlusion || pass == MaterialPass::ForwardVertices) return nullptr;
    return pass == MaterialPass::ForwardMotion && st.fs_motion != nullptr ? st.fs_motion.get() : st.fs.get();
}

const Renderer::Shader* Renderer::vertex_of(const MaterialStages& st, MaterialPass pass) noexcept {
    const bool forward = pass == MaterialPass::Forward || pass == MaterialPass::ForwardMotion || pass == MaterialPass::ForwardDepth || pass == MaterialPass::ForwardLdr || pass == MaterialPass::ForwardCoverage || pass == MaterialPass::ForwardVertices;
    return forward && st.vs_covered != nullptr ? st.vs_covered.get() : st.vs.get();
}

void Renderer::bind_material_program(r::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, r::BufferHandle materials, StageGroup debug_group, std::uint64_t store_offset, bool store_only, r::BufferHandle camera_override) const {
    bind_material_buffers(list, program, variant, pass, MaterialBuffers{camera_override.valid() ? camera_override : camera_buffer_, instance_buffer_, materials, light_buffer_, cluster_buffer_, shadow_buffer_, probe_buffer_, cluster_probe_buffer_, water_buffer_, graph_property_buffer_, graph_global_buffer_, store_offset, store_only}, debug_group);
}

void Renderer::bind_material_buffers(r::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, const MaterialBuffers& buffers, StageGroup debug_group) const {
    const r::BufferHandle layers = materials_->terrain_layer_buffer();  // uploaded before recording (render)
    const r::BufferHandle extensions = materials_->extension_buffer();
    auto bind = [&](const Shader* s) {
        if (s == nullptr) return;
        for (const r::ShaderBinding& b : s->bindings) {
            if (b.name == "gInstances") {
                if (buffers.instances.valid()) list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, buffers.instances, buffers.store_offset);
                continue;
            }
            if (buffers.store_only) continue;
            r::BufferHandle buf;
            if (b.name == "gCamera") buf = buffers.camera;
            else if (b.name == "gMaterials") buf = buffers.materials;
            else if (b.name == "gLights") buf = buffers.lights;
            else if (b.name == "gClusterLights") buf = buffers.clusters;
            else if (b.name == "gShadows") buf = buffers.shadows;
            else if (b.name == "gProbes") buf = buffers.probes;
            else if (b.name == "gClusterProbes") buf = buffers.cluster_probes;
            else if (b.name == "gTerrainLayers") buf = layers;
            else if (b.name == "gWater") buf = buffers.water;
            else if (b.name == "gMaterialExtensions") buf = extensions;
            else if (b.name == "gGraphProperties") buf = buffers.graph_properties;
            else if (b.name == "gGraphGlobals") buf = buffers.graph_globals;
            else if (b.name == "gDrawBuffer") buf = default_draw_buffer_;
            else if (b.name == "gDryIndex") buf = water_frame_.dry.index.valid() ? water_frame_.dry.index : default_draw_buffer_;
            else if (b.name == "gDryFields") buf = water_frame_.dry.fields.valid() ? water_frame_.dry.fields : default_draw_buffer_;
            else if (b.name == "gTerrainSample") buf = terrain_sample_buffer() != 0 && terrain_sample_records_.valid() ? terrain_sample_records_ : default_draw_buffer_;
            if (buf.valid()) list.set_parameter_buffer(b.kind == r::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : r::BindingKind::StorageBuffer, b.slot, buf, 0);
        }
        bind_pass_textures(list, *s);
    };
    if (pass == MaterialPass::Shadow) {
        if (const ShadowStages* sh = drawn_shadow_stages(program, variant)) { bind(sh->vs.get()); bind(sh->fs.get()); }
        return;
    }
    const MaterialStages* drawn = drawn_stages(program, variant, debug_group);
    if (drawn == nullptr) return;
    bind(vertex_of(*drawn, pass));
    bind(stage_of(*drawn, pass));
}

void Renderer::bind_material_record(r::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, std::uint32_t material, StageGroup debug_group) const {
    if (!material_constants_.valid() || pass == MaterialPass::Shadow) return;
    const MaterialStages* st = drawn_stages(program, variant, debug_group);
    if (st == nullptr) return;
    const std::uint64_t offset = static_cast<std::uint64_t>(MaterialStore::gpu_index(material)) * MaterialStore::kConstantStride;
    for (const Shader* s : {vertex_of(*st, pass), stage_of(*st, pass)}) {
        if (s == nullptr) continue;
        for (const r::ShaderBinding& b : s->bindings) if (b.name == "gMaterial") list.set_parameter_buffer(r::BindingKind::ConstantBuffer, b.slot, material_constants_, offset);
    }
}

void Renderer::bind_draw_buffer(r::CommandList& list, const Bucket& b, MaterialPass pass) const {
    if (pass == MaterialPass::Shadow) {
        const ShadowStages* sh = drawn_shadow_stages(b.program, b.variant);
        if (sh == nullptr) return;
        for (const Shader* s : {static_cast<const Shader*>(sh->vs.get()), static_cast<const Shader*>(sh->fs.get())}) {
            if (s == nullptr) continue;
            for (const r::ShaderBinding& sb : s->bindings) if (sb.name == "gDrawBuffer") list.set_parameter_buffer(r::BindingKind::StorageBuffer, sb.slot, b.draw_buffer, 0);
        }
        return;
    }
    const bool prepass = is_depth_normals(pass);
    const bool with_layers = pass == MaterialPass::DepthNormalsLayers || pass == MaterialPass::DepthNormalsLayersPlane, with_plane = pass == MaterialPass::DepthNormalsPlane || pass == MaterialPass::DepthNormalsLayersPlane;
    const StagesOf drawn = prepass ? depth_normals_stages(b, with_layers, with_plane) : pass == MaterialPass::Occlusion ? StagesOf{b.variant & ~static_cast<std::uint32_t>(kLitDebug), kPassStages} : StagesOf{b.variant, b.debug_group};
    const MaterialStages* st = drawn_stages(b.program, drawn.variant, drawn.group);
    if (st == nullptr) return;
    for (const Shader* s : {vertex_of(*st, pass), stage_of(*st, pass)}) {
        if (s == nullptr) continue;
        for (const r::ShaderBinding& sb : s->bindings) if (sb.name == "gDrawBuffer") list.set_parameter_buffer(r::BindingKind::StorageBuffer, sb.slot, b.draw_buffer, 0);
    }
}

bool Renderer::cutouts_shade_once(const RenderSettings& settings, std::uint32_t samples) const {
    if (!settings.depth_equal || low_forms(settings) || device_.capabilities().binding == r::BindingModel::TextureSlots || !prepass_depth_proven(device_.capabilities().backend)) return false;
    return samples > 1 || (settings.depth_normals_prepass && settings.prepass_depth && scene_depth_format() == r::Format::D32Float);
}

std::uint8_t Renderer::equal_pass(const Bucket& b, std::uint32_t samples) const {
    if (material_is_after_depth_copy(b.transparent, b.queue)) return kEqualNone;
    if (samples > 1 && bucket_is_solid(b)) return kEqualDepth;
    if (!bucket_is_cutout(b)) return kEqualNone;
    if (samples > 1) return kEqualCoverage;
    return material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material)) ? kEqualShade : kEqualNone;
}

MaterialPrograms Renderer::forward_program(const PipelineKey& key, bool ask) {
    if (ask) {
        if (pipeline(key).valid()) return MaterialPrograms::Made;
    } else {
        const auto it = pipelines_.find(key);
        if (it == pipelines_.end()) return MaterialPrograms::Making;
        if (it->second.valid()) return MaterialPrograms::Made;
    }
    return pending_pipelines_.contains(key) || stages_in_making(key.program, key.stage_variant(), key.stage_group(), forward_pass_of(key))
        ? MaterialPrograms::Making : MaterialPrograms::Failed;
}

MaterialPrograms Renderer::equal_programs(const PipelineKey& key, std::uint8_t pass, bool ask) {
    if (pass == kEqualNone) return MaterialPrograms::NotDrawn;
    PipelineKey once = key;
    once.depth_equal = kEqualShade;
    const auto shade = forward_program(once, ask);
    if (pass == kEqualShade) return shade;
    once.depth_pass(pass == kEqualDepth);
    const auto depth = forward_program(once, ask);
    // Either refusal makes draw order final, even if the other job is still running.
    if (depth == MaterialPrograms::Failed || shade == MaterialPrograms::Failed) return MaterialPrograms::Failed;
    return depth == MaterialPrograms::Making ? depth : shade;
}

bool Renderer::bucket_is_cutout(const Bucket& b) const {
    if (b.transparent || b.outline || b.skin_split || b.color_only || b.stencil_state != 0) return false;
    const GpuMaterial* rec = materials_->record(b.material);
    return rec != nullptr && material_is_cutout(b.program, *rec, b.render_state);
}

bool Renderer::material_is_cutout(std::uint32_t program, const GpuMaterial& rec, std::uint32_t render_state) const {
    const RenderState rs = unpack_render_state(render_state);
    // LessEqual is 1 + Unity's CompareFunction 4
    if (rs.blend || !rs.depth_write || (rs.ztest != 0 && rs.ztest != 5)) return false;
    return (rec.flags & kAlphaClip) != 0 && clips_of_forward(info_of(program, program < programs_.size() && programs_[program] != nullptr ? programs_[program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(program)));
}

bool Renderer::bucket_is_solid(const Bucket& b) const {
    if (b.transparent || b.outline || b.skin_split || b.color_only || b.fading || b.stencil_state != 0) return false;
    const GpuMaterial* rec = materials_->record(b.material);
    return rec != nullptr && material_is_solid(b.program, b.variant, *rec, b.render_state);
}

bool Renderer::material_is_solid(std::uint32_t program, std::uint32_t variant, const GpuMaterial& rec, std::uint32_t render_state) const {
    const RenderState rs = unpack_render_state(render_state);
    if (rs.blend || !rs.depth_write || rs.alpha_to_coverage || (rs.ztest != 0 && rs.ztest != 5) || (rec.flags & (kAlphaClip | kUserValueFade)) != 0) return false;
    if (!clips_of_forward(info_of(program, program < programs_.size() && programs_[program] != nullptr ? programs_[program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(program)))) return false;
    if (program == kLitProgram) return (variant & (kLitSpecialised | kLitLodFade)) == kLitSpecialised;
    return (variant & kLitGraphOpaque) != 0 && (program_requirements(program) & shadergraph::kCutsFragments) == 0;
}

bool Renderer::bucket_needs_color_only(const Bucket& b) const noexcept {
    if (b.transparent) return true;
    const RenderState rs = unpack_render_state(b.render_state);
    if (rs.blend && !b.outline) return true;
    const TemporalResponse response = resolved_temporal_response(rs.response, false);
    return response == TemporalResponse::None || response == TemporalResponse::Reactive;
}

Renderer::PipelineKey Renderer::frame_forward_key(const Bucket& b, std::uint32_t samples) const {
    const bool split = (b.transparent || b.color_only || material_is_after_depth_copy(b.transparent, b.queue)) && forward_split_ && !blended_motion_;
    return pipeline_key(b, samples, split ? kFormColor : forward_form_, !frame_scene_hdr_, blended_motion_);
}

Renderer::PipelineKey Renderer::split_forward_key(const Bucket& b, std::uint32_t samples, bool ldr) const {
    return pipeline_key(b, samples, blended_motion_ ? kFormMotion : kFormColor, ldr, blended_motion_);
}

Renderer::PipelineKey Renderer::pipeline_key(const Bucket& b, std::uint32_t samples, std::uint8_t form, bool ldr, bool temporal) const {
    PipelineKey k;
    k.program = b.program;
    k.variant = b.variant;
    k.debug_group = stage_debug_group(program_row(programs_, b.program), b.variant, b.debug_group);
    k.shader = b.shader;
    k.transparent = b.transparent;
    k.render_state = resolved_render_state(b.render_state, b.transparent);
    k.stencil_state = b.stencil_state;
    k.outline = b.outline;
    k.samples = static_cast<std::uint8_t>(samples);
    k.aux = form;
    k.layout = b.layout;
    k.flipped = b.flipped;
    k.ldr = ldr;
    // a frame that writes blended surfaces' motion changes a pipeline only for a material that owns its
    const TemporalResponse stated = unpack_render_state(b.render_state).response;
    k.temporal = temporal && b.transparent && !ldr && form == kFormMotion && (stated == TemporalResponse::Surface || stated == TemporalResponse::SurfaceReactive);
    return k;
}

void Renderer::PipelineKey::depth_pass(bool solid) noexcept {
    depth_equal = solid ? kEqualDepth : kEqualCoverage;
    if (!solid) return;
    source_variant = variant;
    source_group = debug_group;
    variant = vertex_variant(info_of(program), variant);
    debug_group &= kCoveredStages;
}

bool Renderer::forward_made(const Bucket& b, const PipelineKey& key) const {
    const auto made = [&](const PipelineKey& k) { const auto it = pipelines_.find(k); return it != pipelines_.end() && it->second.valid(); };
    if (!made(key)) return false;
    if (b.sprite_stencil != 1 && b.sprite_stencil != 2) return true;
    PipelineKey other = key;
    other.stencil_state = sprite_mask_stencil(b.sprite_stencil == 1 ? 2 : 0);
    return made(other);
}

// A bucket whose form is in the making keeps one it drew with: other frame bits or targets, a fading level whole; `without_split`: skin only by its lookup.
bool Renderer::keeps_former_form(Bucket& b, PipelineKey& key, bool without_split, bool shade_once) {
    constexpr std::uint32_t sun = kLitSunRead;
    // a graph has no form for the camera's shore field: its own bit there is the ground's cells
    const std::array<std::uint32_t, 6> frame{sun, kLitBounce, wet_bit(b.program), samples_terrain(b.program) ? kLitGraphCells : kLitShore, kLitDBuffer, snow_bit(b.program)};
    // the bits between the dithered form and the one that draws a level whole; a graph's differ in its discard
    std::uint32_t whole = b.variant & std::uint32_t{kLitLodFade};
    if (const GpuMaterial* rec = materials_->record(b.material); rec != nullptr) whole |= graph_opaque_bit(b.program, *rec, false) & ~b.variant;
    // a first start has made no form of most programs: seen from the pipelines there are, not from the hundreds of forms to ask for
    std::uint32_t turns = whole | std::uint32_t{kLitSkinSplit};
    for (const std::uint32_t f : frame) turns |= f;
    PipelineKey first;
    first.program = b.program;
    first.samples = first.aux = 0;
    // the surface's own form first, then what the last frames drew with; only those some pipeline of the program has
    std::array<StageGroup, 8> groups{b.debug_group};
    std::size_t known = 1;
    for (const StageGroup form : kept_forms_) {
        const StageGroup group = stage_debug_group(program_row(programs_, b.program), b.variant & ~std::uint32_t{kLitBounce}, static_cast<StageGroup>((b.debug_group & ~kLeanerStages) | form));
        if (known < groups.size() && std::find(groups.begin(), groups.begin() + static_cast<std::ptrdiff_t>(known), group) == groups.begin() + static_cast<std::ptrdiff_t>(known)) groups[known++] = group;
    }
    std::array<bool, 8> has{};
    std::size_t lacking = known;
    for (auto it = pipelines_.lower_bound(first); lacking != 0 && it != pipelines_.end() && it->first.program == b.program; ++it)
        if (it->first.depth_equal == kEqualNone && it->second.valid() && it->first != key && ((it->first.variant ^ b.variant) & ~turns) == 0)
            for (std::size_t g = 0; g < known; ++g) if (!has[g] && stage_debug_group(program_row(programs_, b.program), it->first.variant, groups[g]) == it->first.debug_group) { has[g] = true; --lacking; }
    if (lacking == known) return false;
    std::size_t held = 0;
    for (std::size_t g = 0; g < known; ++g) if (has[g]) groups[held++] = groups[g];
    known = held;
    std::array<std::uint32_t, 64> bits{};  // the fewest turned first
    std::size_t n = 0;
    for (int turned = 0; turned <= 6; ++turned) for (std::uint32_t set = 0; set < 64u; ++set)
        if (std::popcount(set) == turned) { for (std::uint32_t k = 0; k < 6u; ++k) if ((set >> k & 1u) != 0u) bits[n] |= frame[k]; ++n; }
    const bool own_probe = (b.variant & sun) != 0u && !has_sun_read(b.variant);
    const auto keeps_in = [&](std::uint32_t turned, std::uint8_t form, bool leaves_skin, StageGroup group) {
        for (std::uint32_t fade = 0u;; fade = whole) {
            if (own_probe && (turned & sun) != 0u) return false;
            Bucket former = b;
            former.debug_group = group;
            former.variant ^= turned | fade | (leaves_skin ? std::uint32_t{kLitSkinSplit} : 0u);
            if (leaves_skin) former.skin_split = false;
            const PipelineKey k = pipeline_key(former, key.samples, form, key.ldr, blended_motion_);
            if (k != key && forward_made(former, k)) {
                const auto pass = shade_once ? equal_pass(former, k.samples) : kEqualNone;
                const auto equal = equal_programs(k, pass, false);
                if (equal != MaterialPrograms::Making) {
                    if ((former.debug_group & ~b.debug_group & kNoClipmapStages) != 0) kept_no_clipmap_ = true;
                    b.variant = former.variant;
                    b.debug_group = former.debug_group;
                    b.skin_split = former.skin_split;
                    b.depth_equal = equal == MaterialPrograms::Made;
                    b.solid_depth = pass == kEqualDepth;
                    key = k;
                    return true;
                }
            }
            if (fade == whole) return false;
        }
    };
    const auto keeps = [&](std::uint32_t turned, std::uint8_t form, bool leaves_skin) { return std::any_of(groups.begin(), groups.begin() + static_cast<std::ptrdiff_t>(known), [&](StageGroup group) { return keeps_in(turned, form, leaves_skin, group); }); };
    if (!without_split) for (const std::uint32_t turned : bits) if (keeps(turned, key.aux, false)) return true;
    for (const bool leaves_skin : {false, true}) {
        if (leaves_skin && !b.skin_split) break;
        if (!leaves_skin && without_split) continue;
        // fewer targets first: a pass of its own draws them, while more targets widen the frame's
        for (const std::uint32_t turned : bits) {
            if (leaves_skin && keeps(turned, key.aux, true)) return true;
            if (key.ldr) continue;
            const std::uint8_t asked = key.aux;
            for (const std::uint8_t form : kFormsByTargets) if (form != asked && keeps(turned, form, leaves_skin)) return true;
        }
    }
    return false;
}

// The prepass reads the ground as the forward pass does: until both have this frame's cells, the two that read it the other way stay.
void Renderer::keep_ground_pair(Bucket& b, PipelineKey& key, std::uint32_t samples) {
    const auto prepass_key = [&](const Bucket& x) { return DepthNormalsKey{x.program, depth_normals_variant(x.program, x.variant), unpack_render_state(x.render_state).cull, prepass_wants_layers_, x.layout, x.flipped, prepass_wants_plane_}; };
    const DepthNormalsKey own = prepass_key(b);
    if (depth_normals_pipeline(own.program, own.variant, own.cull, own.layers, own.layout, own.flipped, own.plane).valid() || !depth_normals_in_making(own)) return;
    Bucket other = b;
    other.variant ^= static_cast<std::uint32_t>(kLitGraphCells);
    const PipelineKey former = frame_forward_key(other, samples);
    const auto it = depth_normals_pipelines_.find(depth_normals_form_of(prepass_key(other)));
    if (it == depth_normals_pipelines_.end() || !it->second.valid() || !forward_made(other, former)) return;
    if (b.depth_equal && equal_programs(former, equal_pass(other, samples), false) != MaterialPrograms::Made) b.depth_equal = false;
    b.variant = other.variant;
    key = former;
}

r::PipelineHandle Renderer::pipeline(const PipelineKey& key) {
    const auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
        // one the worker makes is taken by the warm-up of a later frame, never by a pass
        if (!it->second.valid() && warming_) if (const auto p = pending_pipelines_.find(key); p != pending_pipelines_.end()) {
            want(p->second);
            if (take_made(p->second, it->second)) pending_pipelines_.erase(p);
        }
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    const MaterialPass pass = forward_pass_of(key);
    const std::uint32_t variant = key.stage_variant();
    const StageGroup group = key.stage_group();
    MaterialStages* st = material_stages(key.program, variant, group, pass);
    if (st == nullptr && stages_in_making(key.program, variant, group)) return {};
    if (st != nullptr && !fragment_ready(key.program, *st, pass)) return {};
    count_pipeline_build();
    const std::string cause = "material " + key.shader + " variant " + hex(variant) + " layout " + std::to_string(key.layout) + (key.transparent ? " transparent" : "") + (key.depth_equal == kEqualCoverage ? " coverage" : key.depth_equal == kEqualShade ? " equal" : key.depth_equal == kEqualDepth ? " depth alone" : "") + (key.stencil_state != 0 ? " stencil " + hex(key.stencil_state) : std::string());
    const r::ObjectCause asked(cause);
    if (st == nullptr) { pipelines_[key] = r::PipelineHandle{}; return {}; }
    const ProgramInfo& info = info_of(key.program, key.program < programs_.size() && programs_[key.program] != nullptr ? programs_[key.program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(key.program));
    const RenderState rs = unpack_render_state(key.render_state);
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), key.layout);
    r::GraphicsPipelineDesc pd;
    pd.vertex = vertex_of(*st, pass)->object.get();
    const Shader* fs = key.depth_equal == kEqualDepth ? nullptr : stage_of(*st, pass);
    if (fs == nullptr && key.depth_equal != kEqualDepth) { pipelines_[key] = r::PipelineHandle{}; return {}; }  // no coverage form: its draws shade in draw order
    if (fs != nullptr) pd.fragment = fs->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = key.outline ? r::CullMode::Front : cull_of(rs.cull);
    pd.raster.front = key.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    const bool skin_split = !key.ldr && !key.transparent && (key.program == 0 || key.program == kStandInProgram || key.program >= kMaterialPrograms) && (key.variant & kLitSkinSplit) != 0;
    const std::uint32_t base_count = key.ldr ? 1u : (key.aux == kFormMotion ? 3u : key.aux == kFormDepth ? 2u : 1u);
    pd.color_count = base_count + (skin_split ? 2u : 0u);
    pd.color_formats[0] = key.ldr ? r::Format::RGBA8Srgb : r::Format::RGBA16Float;
    pd.color_formats[1] = key.aux == kFormDepth ? r::Format::R32Float : motion_format(key.samples);
    pd.color_formats[2] = r::Format::R32Float;
    if (skin_split) {
        pd.color_formats[base_count] = skin_diffuse_format();
        pd.color_formats[base_count + 1] = r::Format::RGBA8Unorm;
        // a stand-in in the skin's pass leaves the scatter's targets as cleared: nothing of it scatters
        if (key.program == kStandInProgram) pd.blend[base_count].write_mask = pd.blend[base_count + 1].write_mask = 0;
    }
    if (!device_.capabilities().independent_blend && !key.ldr && key.aux != kFormColor) {
        const TemporalResponse response = resolved_temporal_response(rs.response, key.transparent);
        if (fs == st->fs.get() || key.transparent || (rs.blend && !key.outline) || response == TemporalResponse::None || response == TemporalResponse::Reactive) { pipelines_[key] = r::PipelineHandle{}; return {}; }
    }
    // a colour-only fragment (a form the pack lacks) leaves the motion and depth targets as cleared; else the response decides (manual 15, the mask table)
    if (key.ldr || (key.aux != kFormColor && fs == st->fs.get())) { pd.blend[1].write_mask = 0; pd.blend[2].write_mask = 0; }
    else if (key.aux == kFormMotion) {
        const TemporalResponse response = resolved_temporal_response(rs.response, key.transparent);
        const bool wide = motion_format(key.samples) == r::Format::RGBA16Float;
        if (response == TemporalResponse::None) { pd.blend[1].write_mask = 0; pd.blend[2].write_mask = 0; }
        else if (response == TemporalResponse::Reactive) {
            // the reactive value alone, over what lies behind; the two-channel target of a multisampled frame has no such channel
            pd.blend[1].write_mask = wide ? 8 : 0;
            pd.blend[2].write_mask = 0;
            if (key.transparent && wide) {
                pd.blend[1].enabled = true;
                pd.blend[1].src_color = pd.blend[1].src_alpha = r::BlendFactor::One;
                pd.blend[1].dst_color = pd.blend[1].dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
            }
        } else if (key.transparent && !key.temporal) { pd.blend[1].write_mask = 0; pd.blend[2].write_mask = 0; }
        // a blended surface that owns its motion leaves the linear depth to what lies behind, as in every other frame
        else if (key.transparent) pd.blend[2].write_mask = 0;
    } else if (key.aux == kFormDepth) {
        // the depth form's target 1 is the linear depth: the table's depth column
        const TemporalResponse response = resolved_temporal_response(rs.response, key.transparent);
        if (key.transparent || response == TemporalResponse::Reactive || response == TemporalResponse::None) pd.blend[1].write_mask = 0;
    } else if (key.transparent) { pd.blend[1].write_mask = 0; pd.blend[2].write_mask = 0; }
    pd.depth_format = scene_depth_format();
    pd.depth.test = true;
    if (key.stencil_state != 0 && stencil_active_) pd.depth.stencil = unpack_stencil_state(key.stencil_state);
    if (info.water) {
        // a transparent that writes depth for what draws after it
        pd.depth.write = rs.depth_write;
        pd.depth.compare = r::CompareOp::LessEqual;
    } else {
        // a transparent writes depth only where its blended state asks for it
        pd.depth.write = rs.depth_write && (!key.transparent || rs.blend);
        // at one sample the prepass may have written this depth: an opaque passes at it, as graph and water pipelines do
        if (!key.transparent && key.samples == 1) pd.depth.compare = r::CompareOp::LessEqual;
    }
    if (rs.ztest != 0) {
        // the comparison a shader graph's material names, 0 Disabled to 8 Always: Disabled turns the test off
        static constexpr r::CompareOp kCompare[] = {r::CompareOp::Always, r::CompareOp::Never, r::CompareOp::Less, r::CompareOp::Equal, r::CompareOp::LessEqual, r::CompareOp::Greater, r::CompareOp::NotEqual, r::CompareOp::GreaterEqual, r::CompareOp::Always};
        const std::uint32_t f = std::min(rs.ztest - 1, 8u);
        pd.depth.test = f != 0;
        pd.depth.compare = kCompare[f];
    }
    pd.samples = key.samples;
    pd.alpha_to_coverage = rs.alpha_to_coverage && key.samples > 1 && !key.outline && key.depth_equal != kEqualShade;
    if (key.depth_equal == kEqualShade) { pd.depth.write = false; pd.depth.compare = r::CompareOp::Equal; }
    pd.depth.compare = camera_depth(device_).compare(pd.depth.compare);
    if (rs.blend && !key.outline) {
        // the material's blend factors, colour and alpha apart
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = rs.src_color; pd.blend[0].dst_color = rs.dst_color;
        pd.blend[0].src_alpha = rs.src_alpha; pd.blend[0].dst_alpha = rs.dst_alpha;
    }
    if (key.depth_equal == kEqualCoverage || key.depth_equal == kEqualDepth) for (std::uint32_t i = 0; i < pd.color_count; ++i) { pd.blend[i] = {}; pd.blend[i].write_mask = 0; }
    const std::string pipeline_name = "renderer-" + key.shader;
    pd.name = pipeline_name;
    const r::PipelineHandle p = make_pipeline(pd, cause, pending_pipelines_[key], census_running_ ? std::string_view(census_material_group(key.program)) : std::string_view());
    if (pending_pipelines_[key] == nullptr) pending_pipelines_.erase(key);
    pipelines_[key] = p;
    return p;
}

r::PipelineHandle Renderer::target_pipeline(const Bucket& b, bool full_screen, r::Format format) {
    const PipelineKey key = pipeline_key(b, 1, kFormColor, false);
    const auto it = target_pipelines_.find({key, {full_screen, format}});
    if (it != target_pipelines_.end()) return it->second;
    const MaterialStages* st = material_stages(key.program, key.variant, key.debug_group);
    if (st == nullptr || st->vs == nullptr || st->fs == nullptr) return {};
    r::PipelineHandle& made = target_pipelines_[{key, {full_screen, format}}];
    const ProgramInfo& info = info_of(key.program, key.program < programs_.size() && programs_[key.program] != nullptr ? programs_[key.program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(key.program));
    const RenderState rs = unpack_render_state(key.render_state);
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), key.layout);
    r::GraphicsPipelineDesc pd;
    pd.vertex = vertex_of(*st, MaterialPass::Forward)->object.get();
    pd.fragment = st->fs->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = full_screen ? r::CullMode::None : cull_of(rs.cull);
    pd.raster.front = key.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    pd.color_count = 1;
    pd.color_formats[0] = format;
    pd.depth_format = r::Format::Unknown;
    pd.samples = 1;
    // the target holds premultiplied alpha: the material's colour factors, alpha source-over; an opaque state stores rgb times alpha
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = rs.blend ? rs.src_color : r::BlendFactor::SrcAlpha;
    pd.blend[0].dst_color = rs.blend ? rs.dst_color : r::BlendFactor::Zero;
    pd.blend[0].src_alpha = r::BlendFactor::One;
    pd.blend[0].dst_alpha = rs.blend ? r::BlendFactor::OneMinusSrcAlpha : r::BlendFactor::Zero;
    if (rs.blend && rs.src_color == r::BlendFactor::DstColor) { pd.blend[0].src_alpha = r::BlendFactor::Zero; pd.blend[0].dst_alpha = r::BlendFactor::One; }
    const std::string name = "material-draw-" + key.shader;
    pd.name = name;
    made = device_.create_graphics_pipeline(pd);
    if (!made.valid()) core::emit(core::Severity::Error, "renderer", "material draw: the pipeline of " + key.shader + " did not build");
    return made;
}

std::size_t Renderer::make_form_pipelines(bool motion, bool skip_temporal) {
    std::vector<PipelineKey> made;
    for (const auto& [key, handle] : pipelines_) if (handle.valid() && !(skip_temporal && key.samples == 1 && key.aux == kFormMotion)) made.push_back(key);
    std::vector<std::uint32_t> samples;
    for (const auto& [key, handle] : skybox_pipelines_) if (handle.valid() && std::find(samples.begin(), samples.end(), std::get<0>(key)) == samples.end()) samples.push_back(std::get<0>(key));
    const std::size_t before = pipelines_.size() + skybox_pipelines_.size();
    const bool warming = warming_;
    warming_ = true;
    for (const std::uint8_t form : {kFormColor, kFormDepth, kFormMotion}) {
        if (form == kFormMotion && !motion) continue;
        for (PipelineKey key : made) {
            if (key.ldr && form != kFormColor) continue;
            key.aux = form;
            (void)pipeline(key);
        }
        for (const std::uint32_t s : samples) (void)skybox_pipeline(s, form, false);
    }
    warming_ = warming;
    return pipelines_.size() + skybox_pipelines_.size() - before;
}

Renderer::PipelineKey Renderer::listed_key(PipelineKey k) const {
    const ProgramInfo& info = program_row(programs_, k.program);
    k.variant = program_variant(info, k.variant);
    if (k.program < kMaterialPrograms) k.shader.clear();
    if (k.aux != kFormColor) return k;
    RenderState rs = unpack_render_state(k.render_state);
    rs.response = TemporalResponse::Auto;
    k.render_state = make_render_state(rs);
    return k;
}

void Renderer::name_census_forms(std::span<const CensusPass> passes, bool form_motion, bool skip_temporal) {
    struct Asked { PipelineKey key; std::uint32_t material; };
    std::vector<Asked> forward;  // in the order the census makes them
    std::set<PipelineKey> named;
    std::set<DepthNormalsForm> normals;
    std::set<OcclusionKey> occluders;
    std::set<StageShadowKey> stage_shadows;
    std::set<ShadowCasterKey> shadows;
    census_naming_ = true;
    census_groups_.clear();
    note_census_programs();
    const FeatureCensus& scene = passes.front().scene;
    const auto listed = [&](std::uint32_t program) { return census_content_programs_.contains(program) || census_holds(census_material_group(program)); };
    const auto subject = [&](std::uint32_t program, std::uint32_t material) {
        if (program >= kMaterialPrograms && program < programs_.size() && programs_[program] != nullptr) return programs_[program]->graph_label;
        return std::string(materials_->shader_of(material));
    };
    const bool water_alone = census_content_.content_known && !census_content_.content_components.contains("Wetness");
    const auto reason = [&](std::uint32_t program, std::uint32_t variant) -> std::string_view {
        const bool lit = program == kLitProgram || program == kGroundSplatProgram;
        if (scene.wet_surfaces && (variant & wet_bit(program)) != 0) return water_alone ? "wet at the water (quality key water.wet_banks)" : "wet, the content holds Wetness";
        if (scene.lying_snow && (variant & snow_bit(program)) != 0) return "under lying snow, the content holds Snow";
        if (scene.shore_surf && lit && (variant & kLitShore) != 0) return "in the shore's surf";
        if (scene.decal_buffers && (variant & kLitDBuffer) != 0) return "under decals";
        if (lit && (variant & kLitSkinSplit) != 0) return "scattering skin";
        if (program < kMaterialPrograms && (variant & kLitLodFade) != 0 && (lit || program == kHlodProgram || program == kImpostorProgram)) return "fading between levels of detail";
        return "";
    };
    constexpr const char* kCulls[] = {"cull none", "cull front", "cull back"};
    const auto detail = [&](std::string text, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped, std::uint32_t material) {
        text.append(cull < 3u ? kCulls[cull] : "").append(", variant ").append(hex(variant)).append(", layout ").append(std::to_string(layout)).append(flipped ? ", flipped" : "");
        if (const auto file = census_material_files_.find(material); file != census_material_files_.end()) text.append(", first for assets/").append(file->second);
        return text;
    };
    const auto add = [&](const PipelineKey& asked, std::uint32_t material) {
        const ProgramInfo& info = program_row(programs_, asked.program);
        if (asked.depth_equal == kEqualCoverage && !clips_of_forward(info)) return;  // no such form: its draws shade in draw order
        PipelineKey k = listed_key(asked);
        if (!named.insert(k).second) return;
        const char* pass = k.depth_equal == kEqualCoverage || k.depth_equal == kEqualDepth ? "depth before the opaque pass" : k.outline ? "outline" : k.transparent ? "transparent" : "opaque";
        const char* targets = k.ldr ? ", display colour, " : k.aux == kFormMotion ? ", colour, velocity and depth, " : k.aux == kFormDepth ? ", colour and depth, " : ", colour, ";
        census_forms_.push_back({subject(k.program, material), pass, std::string(reason(k.program, asked.stage_variant())),
                                 detail(std::to_string(k.samples) + (k.samples == 1 ? " sample" : " samples") + targets, k.variant, unpack_render_state(k.render_state).cull, k.layout, k.flipped, material)});
        forward.push_back({asked, material});
    };
    const auto name = [&](const CensusPass& pass) {
        each_census_material([&](std::uint32_t m, const std::string& shader) {
            const CensusKeys keys = census_keys(m, shader, pass);
            const std::uint32_t program = material_program(shader);
            if (!listed(program)) return;
            for (const PipelineKey& k : keys.passes.forward) add(k, m);
            const auto note = [&](const char* where, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped) {
                census_forms_.push_back({subject(program, m), where, {}, detail({}, variant, cull, layout, flipped, m)});
            };
            if (program_has_depth_normals(program))
                for (const DepthNormalsKey& k : keys.passes.depth_normals) if (normals.insert(depth_normals_form_of(k)).second) note("depth and normals", k.variant, k.cull, k.layout, k.flipped);
            for (OcclusionKey k : keys.passes.occlusion) {
                k.variant = vertex_variant(program_row(programs_, program), program_variant(program_row(programs_, program), k.variant));
                if (occluders.insert(k).second) note("occluders", k.variant, k.cull, k.layout, k.flipped);
            }
            for (StageShadowKey k : keys.stage_shadows) {
                k.variant = program_variant(program_row(programs_, k.program), lit_caster_variant(k.variant));
                if (stage_shadows.insert(k).second) note("shadow", k.variant, k.cull, k.layout, k.flipped);
            }
            for (const ShadowCasterKey& k : keys.shadows) if (shadows.insert(k).second) census_forms_.push_back({"shadow casters", "shadow", {}, detail({}, 0, k.cull, k.layout, k.flipped, m)});
        });
    };
    name(passes.front());
    // make_form_pipelines: each of them for every target of the forward pass
    for (std::size_t i = 0, base = forward.size(); i < base; ++i) {
        const Asked asked = forward[i];
        if (asked.key.ldr || (skip_temporal && asked.key.samples == 1 && asked.key.aux == kFormMotion)) continue;
        for (const std::uint8_t form : {kFormColor, kFormDepth, kFormMotion}) {
            PipelineKey k = asked.key;
            k.aux = form;
            if (form != kFormMotion || form_motion) add(k, asked.material);
        }
    }
    for (const CensusPass& pass : passes.subspan(1)) name(pass);
    // make_switched_pipelines: a script that turns a material's emission
    for (std::size_t i = 0, all = forward.size(); i < all; ++i) {
        const Asked asked = forward[i];
        if (asked.key.depth_equal == kEqualDepth || forward_only_bits(info_of(asked.key.program)) == 0) continue;
        PipelineKey k = asked.key;
        k.variant ^= static_cast<std::uint32_t>(kLitEmission);
        add(k, asked.material);
    }
    census_groups_.clear();
    census_naming_ = false;
}

void Renderer::settle_named_graphs() {
    for (const std::string& shader : std::exchange(census_named_graphs_, {}))
        if (const auto it = graph_programs_.find(shader); it != graph_programs_.end() && it->second >= kMaterialPrograms)
            if (const std::uint32_t index = it->second; material_stages(index, 0) == nullptr && lit_stands_for(programs_[index]->domain)) graph_programs_[shader] = kLitProgram;
}

// Without the bits its stages are named without: two such variants draw the same pipeline.
Renderer::DepthNormalsForm Renderer::depth_normals_form_of(const DepthNormalsKey& dkey) const noexcept {
    const std::uint32_t variant = program_variant(program_row(programs_, dkey.program), depth_normals_variant(dkey.program, dkey.variant));
    return {dkey.program, depth_normals_form(info_of(dkey.program), variant), dkey.cull | (dkey.layers ? 4u : 0u) | (dkey.flipped ? 8u : 0u) | (dkey.plane ? 16u : 0u), dkey.layout};
}

// The variant whose stages the pipeline holds: another variant of the form may have none of its own, and its draws would bind nothing.
Renderer::StagesOf Renderer::depth_normals_stages(const Bucket& b, bool layers, bool plane) const noexcept {
    const auto it = depth_normals_stages_.find(depth_normals_form_of({b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, layers, b.layout, b.flipped, plane}));
    return it != depth_normals_stages_.end() ? it->second : StagesOf{b.prepass_variant, kPassStages};
}

bool Renderer::depth_normals_in_making(const DepthNormalsKey& dkey) const {
    const std::uint32_t variant = program_variant(program_row(programs_, dkey.program), depth_normals_variant(dkey.program, dkey.variant));
    return pending_depth_normals_.contains(depth_normals_form_of(dkey)) || stages_in_making(dkey.program, variant, kPassStages, depth_normals_pass(dkey.layers, dkey.plane));
}

// Keyed without kLitDBuffer (the entries never read the decal buffers) and by the rendering layers target, the plane target and winding.
r::PipelineHandle Renderer::depth_normals_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, bool layers, std::uint32_t layout, bool flipped, bool plane) {
    variant = program_variant(program_row(programs_, program), depth_normals_variant(program, variant));
    const DepthNormalsForm key = depth_normals_form_of({program, variant, cull, layers, layout, flipped, plane});
    const auto it = depth_normals_pipelines_.find(key);
    if (it != depth_normals_pipelines_.end()) {
        if (!it->second.valid() && warming_) if (const auto p = pending_depth_normals_.find(key); p != pending_depth_normals_.end()) {
            want(p->second);
            if (take_made(p->second, it->second)) pending_depth_normals_.erase(p);
        }
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    const bool extra = layers || plane;
    const MaterialPass pass = depth_normals_pass(layers, plane);
    MaterialStages* st = material_stages(program, variant, kPassStages, extra ? pass : MaterialPass::Forward);
    if (st == nullptr && stages_in_making(program, variant)) return {};
    if (st != nullptr && st->dn != nullptr && extra && !fragment_ready(program, *st, pass)) return {};
    count_pipeline_build();
    const std::string cause = "depth normals of " + std::string(info_of(program).file) + " variant " + hex(variant) + " layout " + std::to_string(layout);
    const r::ObjectCause asked(cause);
    if (st == nullptr || st->dn == nullptr || stage_of(*st, pass) == nullptr) { depth_normals_pipelines_[key] = r::PipelineHandle{}; return {}; }
    const ProgramInfo& info = info_of(program, programs_[program]->domain, program_requirements(program));
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), layout);
    r::GraphicsPipelineDesc pd;
    pd.vertex = st->vs->object.get();
    pd.fragment = stage_of(*st, pass)->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = cull_of(cull);
    pd.raster.front = flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    pd.color_formats[0] = r::Format::RGBA16Float;
    const r::Format df = depth_pyramid_texture_format();
    pd.color_formats[1] = df != r::Format::Unknown ? df : r::Format::R32Float;
    pd.color_count = 2;
    if (layers) pd.color_formats[pd.color_count++] = r::Format::RGBA8Unorm;  // the renderer's layers as four bytes (URP's rendering layers texture: decal layers)
    if (plane) pd.color_formats[pd.color_count++] = r::Format::RGBA8Unorm;  // the receiver's plane (manual 15, "Sun visibility")
    pd.depth_format = r::Format::D32Float;
    pd.depth.test = true;
    pd.depth.write = true;
    pd.depth.compare = camera_depth(device_).nearer();
    pd.samples = 1;
    pd.name = "renderer-depth-normals";
    const r::PipelineHandle p = make_pipeline(pd, cause, pending_depth_normals_[key], census_running_ ? std::string_view(census_material_group(program)) : std::string_view());
    if (pending_depth_normals_[key] == nullptr) pending_depth_normals_.erase(key);
    depth_normals_pipelines_[key] = p;
    depth_normals_stages_[key] = {st->variant, st->debug_group};
    return p;
}

// The forward pass's vertex stage and inputs with another fragment stage (the occlusion prepass and its debug view).
r::PipelineHandle Renderer::material_vertex_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, const Shader* fragment, r::GraphicsPipelineDesc pd) {
    const MaterialStages* st = material_stages(program, variant);
    if (st == nullptr || st->vs == nullptr || fragment == nullptr) return {};
    const ProgramInfo& info = info_of(program, program < programs_.size() && programs_[program] != nullptr ? programs_[program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(program));
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), layout);
    pd.vertex = st->vs->object.get();
    pd.fragment = fragment->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = cull_of(cull);
    return device_.create_graphics_pipeline(pd);
}

r::PipelineHandle Renderer::make_material_vertex_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, const Shader* fragment, r::GraphicsPipelineDesc pd, std::string_view cause, std::shared_ptr<PipelineJob>& pending) {
    const MaterialStages* st = material_stages(program, variant);
    if (st == nullptr || st->vs == nullptr) return {};
    const ProgramInfo& info = info_of(program, program < programs_.size() && programs_[program] != nullptr ? programs_[program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(program));
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), layout);
    pd.vertex = st->vs->object.get();
    if (fragment != nullptr) pd.fragment = fragment->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = cull_of(cull);
    return make_pipeline(pd, cause, pending);
}

r::PipelineHandle Renderer::material_vertex_pipeline(const Bucket& b, const Shader* fragment, r::GraphicsPipelineDesc pd) {
    pd.raster.front = b.flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    return material_vertex_pipeline(b.program, b.variant, unpack_render_state(b.render_state).cull, b.layout, fragment, std::move(pd));
}

void Renderer::merge_made_stages(MaterialStagesOut& out) {
    if (stage_cache_ == nullptr) stage_cache_ = std::make_unique<StageCache>();
    for (auto& [rk, sh] : out.made_stages) stage_cache_->map.try_emplace(rk, sh);
    if (out.fallback != nullptr) merge_made_stages(*out.fallback);
}

const Renderer::ShadowStages* Renderer::drawn_shadow_stages(std::uint32_t program, std::uint32_t variant) const noexcept JAGE_LIFETIMEBOUND {
    if (program >= programs_.size() || programs_[program] == nullptr) return nullptr;
    const std::uint32_t pv = program_variant(program_row(programs_, program), lit_caster_variant(variant));
    const auto it = programs_[program]->shadow_variants.find(pv);
    return it != programs_[program]->shadow_variants.end() && it->second.ok ? &it->second : nullptr;
}

void Renderer::install_shadow_stages(std::uint32_t program, std::uint32_t shadow_variant, MaterialStagesOut& built) {
    if (program >= programs_.size() || programs_[program] == nullptr) return;
    merge_made_stages(built);
    MaterialProgram& prog = *programs_[program];
    ShadowStages& sh = prog.shadow_variants[shadow_variant];
    sh.vs = std::move(built.stages.shadow_vs);
    sh.fs = shared_depth(program_row(programs_, program), shadow_variant) ? shadow_fs_depth_ : std::move(built.stages.shadow_fs);
    sh.ok = built.ok && sh.vs != nullptr && sh.fs != nullptr;
    if (sh.ok) return;
    const StageSource source = stage_source(program);
    const std::string label = prog.graph ? prog.graph_label : "material program " + source.file;
    const std::string name = label + " variant " + std::to_string(shadow_variant) + " shadow";
    if (built.base.missing && prog.graph && samples_terrain(program) && (shadow_variant & kLitGraphCells) != 0u)
        core::emit(core::Severity::Warning, "renderer", name + " is not in the game's shader pack: its casters read the ground without its stochastic sampling");
    else core::emit(core::Severity::Error, "renderer", built.base.missing ? name + " is not in the game's shader pack: its casters are left out" : name + ": " + built.base.error);
}

const Renderer::ShadowStages* Renderer::shadow_stages(std::uint32_t program, std::uint32_t variant) JAGE_LIFETIMEBOUND {
    if (program >= programs_.size() || programs_[program] == nullptr) return nullptr;
    MaterialProgram& prog = *programs_[program];
    const ProgramInfo& row = program_row(programs_, program);
    const std::uint32_t pv = program_variant(row, lit_caster_variant(variant));
    if (prog.shadow_variants.contains(pv)) return drawn_shadow_stages(program, pv);
    if (row.shadow_vs == nullptr) return nullptr;
    const StageSource source = stage_source(program);
    const std::string label = prog.graph ? prog.graph_label : "material program " + source.file;
    const std::string cause = label + " variant " + hex(pv) + " shadow";
    MaterialStagesOut built;
    if (!request_stages({program, pv, std::uint8_t{0}, MaterialPass::Shadow}, cause, built)) return nullptr;
    install_shadow_stages(program, pv, built);
    return drawn_shadow_stages(program, pv);
}

// A ShadowCaster pass with stages of its own: the shader's vertex and fragment with JAGE's shadow pipeline state.
r::PipelineHandle Renderer::stage_shadow_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped) {
    variant = program_variant(program_row(programs_, program), lit_caster_variant(variant));
    const std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, bool> key{program, variant, cull, layout, flipped};
    const auto it = stage_shadow_pipelines_.find(key);
    if (it != stage_shadow_pipelines_.end()) {
        if (!it->second.valid() && warming_) if (const auto p = pending_stage_shadow_.find(key); p != pending_stage_shadow_.end()) {
            want(p->second);
            if (take_made(p->second, it->second)) pending_stage_shadow_.erase(p);
        }
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    const ShadowStages* sh = shadow_stages(program, variant);
    if (sh == nullptr && stages_in_making(program, variant, 0, MaterialPass::Shadow)) return {};
    count_pipeline_build();
    const std::string cause = "shadow casters of " + std::string(info_of(program).file) + " variant " + hex(variant) + " layout " + std::to_string(layout);
    const r::ObjectCause asked(cause);
    if (sh == nullptr || sh->vs == nullptr || sh->fs == nullptr) { stage_shadow_pipelines_[key] = r::PipelineHandle{}; return {}; }
    const ProgramInfo& info = info_of(program, program < programs_.size() && programs_[program] != nullptr ? programs_[program]->domain : shadergraph::ShaderDomain::Mesh, program_requirements(program));
    const VertexInput input = vertex_input(attributes_of(info.streams), extra_stride_of(info.streams), layout);
    r::GraphicsPipelineDesc pd;
    pd.vertex = sh->vs->object.get();
    pd.fragment = sh->fs->object.get();
    pd.attributes = input.attributes;
    pd.vertex_buffers = input.buffers;
    pd.raster.cull = cull_of(cull);
    pd.raster.front = flipped ? r::FrontFace::Clockwise : r::FrontFace::CounterClockwise;
    pd.raster.depth_bias = 1;
    pd.raster.slope_bias = 1.5f;
    pd.color_formats[0] = shadow_atlas_format();
    pd.depth_format = r::Format::D32Float;
    pd.depth.test = true;
    pd.depth.write = true;
    pd.depth.compare = r::CompareOp::LessEqual;
    pd.samples = 1;
    pd.name = "renderer-shadow-stages";
    const r::PipelineHandle p = make_pipeline(pd, cause, pending_stage_shadow_[key], census_running_ ? std::string_view(census_material_group(program)) : std::string_view());
    if (pending_stage_shadow_[key] == nullptr) pending_stage_shadow_.erase(key);
    stage_shadow_pipelines_[key] = p;
    return p;
}

// Camera depth and opaque colour after the skybox. source: own, manual 15 "Particles"
Renderer::SceneTextures Renderer::add_scene_copies(FeatureFrame& frame, bool depth, bool opaque, const RenderSettings& settings, rg::TextureId opaque_resolved) {
    SceneTextures out;
    if (depth && frame.linear_depth.valid()) {
        const r::Format dfmt = depth_pyramid_texture_format();
        if (dfmt != r::Format::Unknown) {
            r::TextureDesc td;
            td.width = frame.width; td.height = frame.height;
            td.format = dfmt;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
            td.name = "camera-depth-texture";
            out.depth = frame.graph.create_texture(td);
            post_pass_names_.emplace_back("copy-depth");
            rg::PassDesc p;
            p.name = post_pass_names_.back();
            p.queue = r::QueueType::Copy;
            p.reads = {rg::ResourceUse{frame.linear_depth, rg::Access::CopySource}};
            p.writes = {rg::ResourceUse{out.depth, rg::Access::CopyDest}};
            const rg::TextureId src = frame.linear_depth, dst = out.depth;
            p.execute = [src, dst](rg::PassContext& ctx) { r::TextureRegion all; ctx.list.copy_texture(ctx.texture(src), all, ctx.texture(dst), all); };
            (void)frame.graph.add_pass(std::move(p));
            stats_.depth_texture = true;
        }
    }
    if (opaque) {
        const rg::TextureId full = opaque_resolved.valid() ? opaque_resolved : copy_color(frame, "camera-opaque-resolve");
        out.opaque_full = full;
        const std::uint32_t mode = settings.opaque_downsampling;
        if (mode == 0) out.opaque = full;
        else {
            const std::uint32_t div = mode == 1 ? 2u : 4u;
            const std::uint32_t w = std::max(1u, frame.width / div), h = std::max(1u, frame.height / div);
            const r::Format opaque_fmt = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
            out.opaque = post_texture(frame.graph, w, h, "camera-opaque-texture", opaque_fmt);
            const bool box = mode == 2;
            std::string copy_err;
            PostProgram* copy_prog = fullscreen_program("scene_copy.slang", box ? "fsBoxDownsample" : "fsCopy", opaque_fmt, 1, Blend::None, copy_err);
            if (copy_prog != nullptr && program_ready_off_frame(*copy_prog)) {
                const float tw = 1.0f / static_cast<float>(frame.width), th = 1.0f / static_cast<float>(frame.height);
                add_fullscreen_pass(frame.graph, box ? "copy-color-4x-box" : "copy-color-bilinear", copy_prog, {full}, out.opaque, w, h,
                    [this, tw, th](const std::uint32_t* idx, std::uint32_t, std::uint8_t* push) {
                        struct P { std::uint32_t source, sampler; float texel[2], pad[4]; } p{idx[0], sampler_index(true, false), {tw, th}, {}};
                        std::memcpy(push, &p, sizeof p);
                        return sizeof p;
                    });
            } else {
                out.opaque = full;
            }
        }
        stats_.opaque_texture = true;
    }
    return out;
}

void Renderer::prepare_basemap_bakes() {
    bool any_pending = false;
    for (const MaterialStore::Basemap& bm : materials_->basemaps()) {
        if (!bm.bake->done && !bm.distance_restored && bm.albedo.valid() && bm.metallic.valid() && materials_->record(bm.source) != nullptr) { any_pending = true; break; }
    }
    if (!any_pending) return;
    if (!capture_waits()) {
        const bool a_ready = basemap_pipelines_[0].ready_off_frame();
        const bool m_ready = basemap_pipelines_[1].ready_off_frame();
        if (!a_ready || !m_ready) return;
    }
    for (MaterialStore::Basemap& bm : materials_->basemaps()) {
        if (!bm.bake->done && !bm.distance_restored && bm.albedo.valid() && bm.metallic.valid() && materials_->record(bm.source) != nullptr) {
            materials_->restore_basemap_distance(bm.material, bm.saved_basemap_distance);
            bm.distance_restored = true;
        }
    }
}

// Bake the missing terrain base maps.
void Renderer::add_basemap_bakes(rg::Graph& graph, std::vector<rg::TextureId>& baked) {
    const r::BufferHandle materials = materials_->buffer();
    const r::BufferHandle layers = materials_->terrain_layer_buffer();
    for (MaterialStore::Basemap& bm : materials_->basemaps()) {
        if (bm.bake->done || !bm.distance_restored || !bm.albedo.valid() || !bm.metallic.valid() || materials_->record(bm.source) == nullptr) continue;
        const rg::TextureId targets[2] = {graph.import_texture(bm.albedo, bm.bake->states[0], "terrain-basemap"), graph.import_texture(bm.metallic, bm.bake->states[1], "terrain-basemap-metallic")};
        const std::uint32_t sizes[2] = {bm.resolution, std::max(1u, bm.resolution / 4)};
        // the bake's own record and window: the layers it reads, never the targets it draws into
        const std::uint32_t material = bm.source, window = materials_->window(bm.source);
        for (int i = 0; i < 2; ++i) {
            post_pass_names_.emplace_back(i == 0 ? "terrain-basemap-albedo" : "terrain-basemap-metallic");
            rg::PassDesc p;
            p.name = post_pass_names_.back();
            rg::PassAttachment a;
            a.texture = targets[i];
            a.load = r::LoadOp::Clear;
            a.store = r::StoreOp::Store;
            p.colors = {a};
            const Shader* fs = i == 0 ? basemap_albedo_fs_.get() : basemap_metallic_fs_.get();
            const r::PipelineHandle pipe = basemap_pipelines_[i].get();
            const std::uint32_t size = sizes[i];
            p.execute = [this, fs, pipe, size, material, window, materials, layers](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1});
                ctx.list.set_scissor(r::Rect{0, 0, size, size});
                BindlessWindowTracker windows(ctx.list, &window_switches_);
                windows.use(window);
                ctx.list.set_pipeline(pipe);
                for (const Shader* s : {static_cast<const Shader*>(basemap_vs_.get()), fs})
                    for (const r::ShaderBinding& b : s->bindings) {
                        if (b.name == "gMaterials") ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, materials, 0);
                        else if (b.name == "gTerrainLayers") ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, layers, 0);
                        else if (b.name == "gCamera") ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, b.slot, camera_buffer_, 0);
                    }
                const std::uint32_t push[8] = {0, 0xFFFFFFFFu, 0, 0, MaterialStore::gpu_index(material), 0xFFFFFFFFu, 0xFFFFFFFFu, 0};  // DrawPush of terrain_lit.slang
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(p));
            graph.export_resource(targets[i], r::ResourceState::ShaderRead, bm.bake->states[static_cast<std::size_t>(i)], [bake = bm.bake] { bake->done = true; });
            baked.push_back(targets[i]);
        }
        ++stats_.basemap_bakes;
    }
}

// ---- pipelines off the frame ------------------------------------------------------------

// A job owns what its description points at; the stages are the renderer's, which outlive the worker.
struct Renderer::PipelineMaker {
    r::Device* device = nullptr;
    std::int64_t wait_ns = 0;
    std::int64_t delay_ns = 0;  // before each pipeline: a slow driver's stand-in
    std::uint32_t wait_frame = 0xFFFFFFFFu;
    std::int64_t wait_left_ns = 0;  // what is left of the frame's wait: the bound is per frame, not per pipeline
    std::mutex mutex;
    std::condition_variable wake, finished;
    std::deque<std::shared_ptr<PipelineJob>> queue;
    std::vector<std::shared_ptr<PipelineJob>> unclaimed;  // made after the renderer stopped asking: destroyed with the worker
    StageCache made_stages;  // under the mutex: stages made by earlier jobs in flight
    std::vector<std::string> forget;  // generated files of retired graph programs: made_stages drops their stages
    bool stop = false;
    std::uint32_t waited_for = 0;  // with kWorkerSteps: frames that wait for a job whatever the steps say
    std::atomic<std::uint64_t> made{0}, late{0}, stages_made{0}, fragments_made{0}, asked{0}, waits{0};
    struct Lane { PipelineMaker* maker = nullptr; std::uint32_t index = 0; platform::ThreadHandle thread; };
    std::array<Lane, kPictureThreads> lanes;
    std::uint32_t threads = 1, making = 0, most_making = 0;  // under the mutex: lanes that take parts, parts in the making, the most at once
    std::set<StageRequest> stages_making;                    // under the mutex: a job that asks one of them too waits and then takes it from made_stages
    bool checks_follow = false, checking = false;            // the first lane makes the uniformity checks of what was handed out; it is at one, under the mutex
    struct Part { std::shared_ptr<PipelineJob> job; std::vector<std::size_t> stages; bool first = false; };

    // Under the mutex: of the first job with stages no thread took, all that none is making, for one checked compiler session.
    bool take(Part& part) {
        for (const std::shared_ptr<PipelineJob>& job : queue) {
            if (delay_ns == kWorkerSteps && !job->stepped && waited_for == 0) continue;
            std::vector<std::size_t> stages;
            for (std::size_t i = 0; i < job->keys.size(); ++i) if (!job->taken[i] && !stages_making.contains(job->keys[i])) stages.push_back(i);
            if (stages.empty() && (job->begun || !job->keys.empty())) continue;
            for (const std::size_t i : stages) {
                job->taken[i] = true;
                stages_making.insert(job->keys[i]);
            }
            part = {job, std::move(stages), !std::exchange(job->begun, true)};
            most_making = std::max(most_making, ++making);
            return true;
        }
        return false;
    }

    // Under the mutex: nothing is asked or in the making, and a check waits.
    [[nodiscard]] bool may_check() const { return checks_follow && queue.empty() && shaders::later_check_waits(); }

    // Under the mutex: ahead of everything that is not in the making.
    void put_first(const PipelineJob& job) {
        const auto at = std::find_if(queue.begin(), queue.end(), [&](const std::shared_ptr<PipelineJob>& q) { return q.get() == &job; });
        if (at != queue.end()) std::rotate(queue.begin(), at, at + 1);
    }

    // Under the mutex; true: the worker is idle and begins it now.
    [[nodiscard]] bool queue_job(const std::shared_ptr<PipelineJob>& job, bool stand_in = false) {
        if (stand_in ? queue_stand_in(job) : job->ahead && queue_world(job)) return false;
        job->ahead = false;
        for (const StageAsk& a : job->asks) job->keys.push_back(StageSource::key_of(a));
        job->built.resize(job->asks.size());
        job->taken.resize(job->asks.size());
        job->left = std::max<std::size_t>(1, job->asks.size());
        queue.push_back(job);
        job->number = asked.fetch_add(1, std::memory_order_relaxed) + 1;
        wake.notify_all();
        return !stand_in && queue.size() == 1 && (!checking || threads > 1);
    }

    // Stages of a job, those at hand first; `built` is this thread's alone.
    void make_stages(const PipelineJob& job, std::span<const StageAsk> asks, std::span<StageWork> built) {
        StageWork::reuse(job.hits, asks, built);
        {
            const std::lock_guard lock(mutex);
            StageWork::reuse(made_stages, asks, built);
        }
        StageWork::build(*device, job.source, asks, built);
        const std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < asks.size(); ++i) if (built[i].fresh) made_stages.map.try_emplace(StageSource::key_of(asks[i]), built[i].shader);
    }

    void make(Part& part) {
        PipelineJob& job = *part.job;
        if (delay_ns > 0 && part.first) platform::sleep_ns(delay_ns);
        const r::ObjectCause cause(job.cause);
        const platform::CallMarksScope as_asked(job.marks);
        r::PipelineHandle p;
        if (job.fragment != nullptr) (void)build_shader(*device, job.file, job.entry, r::ShaderStage::Fragment, job.defines, *job.fragment, job.error);
        else if (job.stages == nullptr) p = device->create_graphics_pipeline(job.desc);
        else {
            std::vector<StageAsk> asks;
            for (const std::size_t i : part.stages) asks.push_back(job.asks[i]);
            std::vector<StageWork> built(asks.size());
            make_stages(job, asks, built);
            for (std::size_t n = 0; n < built.size(); ++n) job.built[part.stages[n]] = std::move(built[n]);
        }
        bool last = false;
        {
            const std::lock_guard lock(mutex);
            --making;
            for (const std::size_t i : part.stages) stages_making.erase(job.keys[i]);
            job.left -= std::max<std::size_t>(1, part.stages.size());
            last = job.left == 0;
        }
        wake.notify_all();
        if (!last) return;  // the thread with the last part ends the job
        if (job.stages != nullptr) {
            MaterialStagesOut& out = *job.stages;
            if (!StageWork::join(*device, job.source, job.asks, job.built, out))
                StageWork::fall_back(*device, job.source, {job.variant, job.debug_group}, out, [&](std::span<const StageAsk> asks, std::span<StageWork> built) { make_stages(job, asks, built); });
        }
        {
            const std::lock_guard lock(mutex);
            job.made = p;
            job.done = true;
            if (job.stages != nullptr) stages_made.fetch_add(1, std::memory_order_relaxed);
            else (job.fragment != nullptr ? fragments_made : made).fetch_add(1, std::memory_order_relaxed);
            std::erase(queue, part.job);
            if (part.job.use_count() == 1) unclaimed.push_back(part.job);
            if (checks_follow && queue.empty()) wake.notify_all();
            if (queue.empty()) world_wake.notify_one();
        }
        finished.notify_all();
    }

    // Under the mutex: the stages of retired programs, out of the cache once no thread makes one that would come back into it.
    bool drop_retired(std::vector<std::shared_ptr<Shader>>& out) {
        if (forget.empty() || making != 0) return false;
        std::erase_if(made_stages.map, [&](auto& e) {
            if (std::ranges::find(forget, e.first.file) == forget.end()) return false;
            out.push_back(std::move(e.second));
            return true;
        });
        forget.clear();
        return true;
    }

    static void run(void* self) {
        const Lane& lane = *static_cast<Lane*>(self);
        PipelineMaker& m = *lane.maker;
        platform::set_current_thread_name("jage-pipelines");
        std::optional<shaders::BatchScope> sessions;  // while several lanes compile each keeps its compiler session; ended here, never by the frame
        std::optional<shaders::ChecksFollow> hands_out_first;
        if (m.checks_follow) hands_out_first.emplace();
        std::unique_lock lock(m.mutex);
        for (;;) {
            Part part;
            std::vector<std::shared_ptr<Shader>> retired;  // freed outside the mutex
            m.wake.wait(lock, [&] {
                if (m.stop || (lane.index == 0 && m.drop_retired(retired)) || (lane.index < m.threads ? m.take(part) : sessions.has_value())) return true;
                if (lane.index == 0) m.checking = m.may_check();
                return lane.index == 0 && m.checking;
            });
            if (part.job == nullptr && m.stop) return;
            const bool checks = lane.index == 0 && m.checking;
            lock.unlock();
            if (part.job != nullptr) {
                if (lane.index != 0 && !sessions) sessions.emplace();
                m.make(part);
                part = {};
            } else if (checks) {
                (void)shaders::run_later_checks([&m] {
                    const std::lock_guard asked(m.mutex);
                    return m.stop || !m.queue.empty();
                });
            } else if (lane.index != 0) sessions.reset();
            retired.clear();
            lock.lock();
            if (checks) m.checking = false;
        }
    }

    // The first lane runs from the start, the others once they are asked for; one that is asked for no more ends its part and rests.
    void allow(std::uint32_t n) {
        for (std::uint32_t i = 0; i < n; ++i) {
            if (lanes[i].thread.joinable) continue;
            lanes[i].maker = this;
            lanes[i].index = i;
            if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &PipelineMaker::run, &lanes[i], lanes[i].thread)) { n = i; break; }
        }
        {
            const std::lock_guard lock(mutex);
            threads = n;
        }
        wake.notify_all();
    }

    // Surface forms first seen in play have a thread of their own, beside the compile they stand in for.
    std::deque<std::shared_ptr<PipelineJob>> stand_ins;
    std::condition_variable stand_in_wake;
    platform::ThreadHandle stand_in_thread;

    // Under the mutex; false: no thread, the job is the lanes'.
    [[nodiscard]] bool queue_stand_in(const std::shared_ptr<PipelineJob>& job) {
        if (!stand_in_thread.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &PipelineMaker::run_stand_ins, this, stand_in_thread)) return false;
        stand_ins.push_back(job);
        if (!job->ahead) asked.fetch_add(1, std::memory_order_relaxed);
        stand_in_wake.notify_one();
        return true;
    }

    // Under the mutex, both.
    void count_made(const PipelineJob& job) { (job.stages != nullptr ? stages_made : made).fetch_add(1, std::memory_order_relaxed); }
    void count_ahead(PipelineJob& job) {
        job.ahead = false;
        asked.fetch_add(1, std::memory_order_relaxed);
        if (job.done) count_made(job);
    }

    static void run_stand_ins(void* self) {
        PipelineMaker& m = *static_cast<PipelineMaker*>(self);
        platform::set_current_thread_name("jage-stand-ins");
        std::unique_lock lock(m.mutex);
        for (;;) {
            m.stand_in_wake.wait(lock, [&] { return m.stop || !m.stand_ins.empty(); });
            if (m.stop) return;
            const std::shared_ptr<PipelineJob> job = std::move(m.stand_ins.front());
            m.stand_ins.pop_front();
            if (m.stand_ins.empty()) m.world_wake.notify_one();
            m.make_alone(job, lock);
        }
    }

    // A whole job on a thread beside the lanes; `lock` holds the mutex before and after.
    void make_alone(const std::shared_ptr<PipelineJob>& job, std::unique_lock<std::mutex>& lock) {
        lock.unlock();
        r::PipelineHandle p;
        {
            const r::ObjectCause cause(job->cause);
            const platform::CallMarksScope as_asked(job->marks);
            if (job->stages) (void)build_stages(*device, job->source, job->variant, *job->stages, job->debug_group, &job->hits);
            else p = device->create_graphics_pipeline(job->desc);
        }
        lock.lock();
        job->made = p;
        job->done = true;
        if (!job->ahead) count_made(*job);
        if (job.use_count() == 1) unclaimed.push_back(job);
        finished.notify_all();
    }

    // What the world holds out of view has a thread of its own as well. It begins nothing while a lane has work or a stand-in waits.
    std::deque<std::shared_ptr<PipelineJob>> world;
    std::shared_ptr<PipelineJob> world_now;  // the one in the making there
    std::condition_variable world_wake;
    platform::ThreadHandle world_thread;

    // Under the mutex; false: no thread, the job is the lanes'.
    [[nodiscard]] bool queue_world(const std::shared_ptr<PipelineJob>& job) {
        if (!world_thread.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &PipelineMaker::run_world, this, world_thread)) return false;
        job->number = asked.load(std::memory_order_relaxed);  // the stages it reads stay as for the jobs asked before it
        world.push_back(job);
        world_wake.notify_one();
        return true;
    }

    // Under the mutex: something drawn wants the job. True: the idle worker begins it now.
    [[nodiscard]] bool want(const std::shared_ptr<PipelineJob>& job) {
        if (!job->ahead) return false;
        const auto at = std::ranges::find(world, job);
        if (at == world.end()) { count_ahead(*job); return false; }
        world.erase(at);
        job->ahead = false;
        return queue_job(job);
    }

    static void run_world(void* self) {
        PipelineMaker& m = *static_cast<PipelineMaker*>(self);
        platform::set_current_thread_name("jage-world-programs");
        (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);
        const r::UncountedCompiles beside_play;  // made before play asks for it, like the pipeline list
        std::unique_lock lock(m.mutex);
        for (;;) {
            m.world_wake.wait(lock, [&] { return m.stop || (!m.world.empty() && m.queue.empty() && m.stand_ins.empty()); });
            if (m.stop) return;
            m.world_now = std::move(m.world.front());
            m.world.pop_front();
            if (m.delay_ns > 0) {
                lock.unlock();
                platform::sleep_ns(m.delay_ns);
                lock.lock();
            }
            m.make_alone(m.world_now, lock);
            m.world_now.reset();
        }
    }
};

void Renderer::PipelineMakerStop::operator()(PipelineMaker* maker) const noexcept {
    {
        std::lock_guard lock(maker->mutex);
        maker->stop = true;
        maker->queue.clear();  // what is not begun is dropped; a part in the making finishes
        maker->stand_ins.clear();
        maker->world.clear();
    }
    maker->wake.notify_all();
    maker->stand_in_wake.notify_all();
    maker->world_wake.notify_all();
    for (platform::ThreadHandle* beside : {&maker->stand_in_thread, &maker->world_thread}) if (beside->joinable) platform::join_thread(*beside);
    for (PipelineMaker::Lane& lane : maker->lanes) if (lane.thread.joinable) platform::join_thread(lane.thread);
    for (const std::shared_ptr<PipelineJob>& j : maker->unclaimed) if (j->made.valid()) maker->device->destroy(j->made);
    delete maker;
}

void Renderer::set_threaded_pipelines(bool on, std::int64_t wait_ns, std::int64_t worker_delay_ns) {
    // the renderer's own pipelines of a feature first turned on go to the lazy pipelines' worker too (manual 15, "Pipelines off the frame")
    lazy_pipelines_.reset(on ? &device_ : nullptr);
    if (!on) {
        groups_ask_pipelines_.store(false, std::memory_order_release);
        side_lanes_.reset();
        // the worker stops first; then a made one is the map's, and a key it never began is asked again on the frame
        pipeline_maker_.reset();
        for (auto& [k, job] : pending_pipelines_) { if (job != nullptr && job->done && job->made.valid()) pipelines_[k] = job->made; else pipelines_.erase(k); }
        for (auto& [k, job] : pending_depth_normals_) { if (job != nullptr && job->done && job->made.valid()) depth_normals_pipelines_[k] = job->made; else depth_normals_pipelines_.erase(k); }
        for (auto& [k, job] : pending_stage_shadow_) { if (job != nullptr && job->done && job->made.valid()) stage_shadow_pipelines_[k] = job->made; else stage_shadow_pipelines_.erase(k); }
        pending_pipelines_.clear();
        pending_depth_normals_.clear();
        pending_stage_shadow_.clear();
        for (auto& [k, job] : pending_shadow_) { if (job != nullptr && job->done && job->made.valid()) shadow_pipelines_[k] = job->made; else shadow_pipelines_.erase(k); }
        pending_shadow_.clear();
        skipped_shadow_stages_.clear();
        shadow_pipeline_skipped_ = false;
        shadow_skipped_ids_.clear();
        forward_skip_.clear();
        for (const OwedForward& o : forward_owed_) { owed_whole_ = owed_whole_ || o.whole; owed_boxes_.insert(owed_boxes_.end(), o.boxes.begin(), o.boxes.end()); }
        forward_owed_.clear();
        drain_occlusion_pending();
        drain_view_mode_pending();
        for (auto& [k, job] : pending_skybox_) { if (job != nullptr && job->done && job->made.valid()) skybox_pipelines_[k] = job->made; else skybox_pipelines_.erase(k); }
        pending_skybox_.clear();
        for (auto& [k, job] : pending_background_) { if (job != nullptr && job->done && job->made.valid()) background_pipelines_[k] = job->made; else background_pipelines_.erase(k); }
        pending_background_.clear();
        drain_decal_pending();
        drain_skin_scatter_pending();
        for (auto& [k, job] : pending_stages_) if (job != nullptr && job->done && job->stages != nullptr) merge_made_stages(*job->stages);
        pending_stages_.clear();
        if (stencil_turn_ != nullptr) drop_stencil_turn();  // the frame that ends the turn makes them
        return;
    }
    worker_wait_ns_ = wait_ns;
    if (pipeline_maker_ != nullptr) { pipeline_maker_->wait_ns = wait_ns; return; }
    worker_delay_ns_ = worker_delay_ns;
    pipeline_maker_ = start_lanes(wait_ns, worker_delay_ns, checks_follow_, picture_threads());
    if (pipeline_maker_ != nullptr) groups_ask_pipelines_.store(true, std::memory_order_release);
}

std::unique_ptr<Renderer::PipelineMaker, Renderer::PipelineMakerStop> Renderer::start_lanes(std::int64_t wait_ns, std::int64_t delay_ns, bool checks_follow, std::uint32_t threads) {
    std::unique_ptr<PipelineMaker, PipelineMakerStop> maker(new PipelineMaker);
    maker->device = &device_;
    maker->wait_ns = wait_ns;
    maker->delay_ns = delay_ns;
    maker->checks_follow = checks_follow;
    maker->allow(threads);
    if (maker->lanes[0].thread.joinable) return maker;
    core::emit(core::Severity::Warning, "renderer", "the pipeline worker thread did not start: pipelines are made on the frame");
    delete maker.release();
    return {};
}

// The lanes for one asking; behind it the frame goes on without workers and finds what they made.
struct Renderer::SideLanes {
    // a face that is drawn once asks for all of it too, where it else waits for one after the other
    explicit SideLanes(Renderer& renderer) : r(renderer), warming(std::exchange(renderer.warming_, true)), beside(std::exchange(renderer.capture_beside_, true)) {
        if (r.side_lanes_ == nullptr) r.side_lanes_ = r.start_lanes(0, 0, false, most_threads());
        r.pipeline_maker_.swap(r.side_lanes_);
    }
    ~SideLanes() {
        r.pipeline_maker_.swap(r.side_lanes_);
        r.warming_ = warming;
        r.capture_beside_ = beside;
    }
    SideLanes(const SideLanes&) = delete;
    SideLanes& operator=(const SideLanes&) = delete;

    static std::uint32_t most_threads() noexcept { return std::clamp(platform::hardware_threads() / 2, 1u, kPictureThreads); }

    // Until nothing new is asked for: a pipeline needs its stages, and the last round takes what the one before asked for.
    void make_all(const std::function<void()>& ask) const {
        PipelineMaker* const m = r.pipeline_maker_.get();
        if (m == nullptr) return;
        for (;;) {
            const std::uint64_t before = m->asked.load(std::memory_order_relaxed);
            ask();
            if (m->asked.load(std::memory_order_relaxed) == before) return;
            const core::ScopedZone zone("pipeline-worker-wait", "renderer");
            const core::LoadWait held("the programs of a picture that waits for them");
            std::unique_lock lock(m->mutex);
            m->finished.wait(lock, [&] { return m->queue.empty(); });
            r.side_most_ = std::max(r.side_most_, m->most_making);
        }
    }

    Renderer& r;
    bool warming, beside;
};

void Renderer::make_side_by_side(std::size_t missing, const std::function<void()>& ask) {
    if (missing > 1) SideLanes(*this).make_all(ask);
    side_lanes_.reset();
}

void Renderer::make_graph_programs(std::vector<std::uint32_t> materials) {
    std::ranges::sort(materials);
    materials.erase(std::unique(materials.begin(), materials.end()), materials.end());
    std::vector<std::string> fresh;
    for (const std::uint32_t m : materials) {
        const std::string_view shader = materials_->shader_of(m);
        if (is_graph_shader(shader) && materials_->record(m) != nullptr && !graph_programs_.contains(shader) && std::ranges::find(fresh, shader) == fresh.end()) fresh.emplace_back(shader);
    }
    if (fresh.size() < 2) return;
    const SideLanes lanes(*this);
    if (pipeline_maker_ == nullptr) return;
    std::vector<std::uint32_t> programs;
    for (const std::string& shader : fresh) programs.push_back(material_program(shader));
    lanes.make_all([&] { for (const std::uint32_t p : programs) if (p >= kMaterialPrograms) (void)material_stages(p, 0); });
    // one that does not compile draws as lit.slang, as when it is made alone
    for (std::size_t i = 0; i < fresh.size(); ++i)
        if (programs[i] >= kMaterialPrograms && lit_stands_for(programs_[programs[i]]->domain) && material_stages(programs[i], 0) == nullptr) graph_programs_.find(fresh[i])->second = kLitProgram;
}
std::int64_t Renderer::exchange_frame_wait(std::int64_t left_ns) {
    PipelineMaker& m = *pipeline_maker_;
    const std::lock_guard lock(m.mutex);
    if (m.wait_frame != frame_) { m.wait_frame = frame_; m.wait_left_ns = m.wait_ns; }
    return std::exchange(m.wait_left_ns, left_ns);
}
bool Renderer::step_threaded_pipelines() {
    if (pipeline_maker_ == nullptr) return false;
    PipelineMaker& m = *pipeline_maker_;
    std::unique_lock lock(m.mutex);
    if (m.queue.empty()) return false;
    // the one a frame's wait let through and the worker still makes, else the first as the last frame ordered them
    const auto held = std::ranges::find_if(m.queue, [](const std::shared_ptr<PipelineJob>& j) { return j->begun; });
    const std::shared_ptr<PipelineJob> job = held != m.queue.end() ? *held : m.queue.front();
    job->stepped = true;
    m.wake.notify_all();
    m.finished.wait(lock, [&] { return job->done; });
    return true;
}

// One fewer than a waiting picture's while a debug view prepares: somebody works in that window.
std::uint32_t Renderer::picture_threads() const noexcept {
    const std::uint32_t most = SideLanes::most_threads();
    return picture_waits_ ? most : view_prepares_ ? std::max(1u, most - 1) : 1u;
}

void Renderer::set_picture_waits(bool on) {
    if (picture_waits_ == on) return;
    picture_waits_ = on;
    if (pipeline_maker_ != nullptr) pipeline_maker_->allow(picture_threads());
}

void Renderer::set_view_prepares(bool on) {
    if (view_prepares_ == on) return;
    view_prepares_ = on;
    if (pipeline_maker_ != nullptr) pipeline_maker_->allow(picture_threads());
}

std::uint32_t Renderer::prepass_variant(const Bucket& b) const {
    const std::uint32_t own = depth_normals_variant(b.program, b.variant), lit = own & ~static_cast<std::uint32_t>(kLitDebug);
    if (lit == own || b.program >= programs_.size() || programs_[b.program] == nullptr) return own;
    const std::uint32_t kept = program_variant(program_row(programs_, b.program), lit);
    return stages_in_making(b.program, kept) || drawn_stages(b.program, kept) != nullptr ? lit : own;
}

std::uint32_t Renderer::threaded_most_at_once() const {
    if (pipeline_maker_ == nullptr) return 0;
    const std::lock_guard lock(pipeline_maker_->mutex);
    return pipeline_maker_->most_making;
}
std::uint64_t Renderer::threaded_pipelines_made() const noexcept { return pipeline_maker_ != nullptr ? pipeline_maker_->made.load(std::memory_order_relaxed) : 0; }
std::uint64_t Renderer::threaded_pipelines_late() const noexcept { return pipeline_maker_ != nullptr ? pipeline_maker_->late.load(std::memory_order_relaxed) : 0; }
std::uint64_t Renderer::threaded_waits() const noexcept { return pipeline_maker_ != nullptr ? pipeline_maker_->waits.load(std::memory_order_relaxed) : 0; }
std::uint64_t Renderer::threaded_jobs_asked() const noexcept { return pipeline_maker_ != nullptr ? pipeline_maker_->asked.load(std::memory_order_relaxed) : 0; }
std::uint64_t Renderer::threaded_jobs_unfinished() const noexcept {
    if (pipeline_maker_ == nullptr) return 0;
    const std::uint64_t finished = pipeline_maker_->made.load(std::memory_order_relaxed) + pipeline_maker_->stages_made.load(std::memory_order_relaxed) +
                                   pipeline_maker_->fragments_made.load(std::memory_order_relaxed);
    const std::uint64_t asked = pipeline_maker_->asked.load(std::memory_order_relaxed);
    return asked > finished ? asked - finished : 0;
}
rhi::LazyWork Renderer::off_frame_work() const {
    rhi::LazyWork all = pipeline_maker_ != nullptr ? rhi::lazy_work() : rhi::LazyWork{};
    all.asked += threaded_jobs_asked() + physical_asks_.load(std::memory_order_relaxed);
    all.unfinished += threaded_jobs_unfinished() + (physical_waits_.load(std::memory_order_relaxed) ? 1u : 0u);
    return all;
}
std::uint64_t Renderer::threaded_stages_made() const noexcept { return pipeline_maker_ != nullptr ? pipeline_maker_->stages_made.load(std::memory_order_relaxed) : 0; }

bool Renderer::request_stages(const StageKey& key, const std::string& cause, MaterialStagesOut& out, MaterialPass first_pass) {
    const auto& [program, variant, debug_group, pass] = key;
    const core::ScopedZone zone("stage-request", "renderer");
    if (stage_cache_ == nullptr) stage_cache_ = std::make_unique<StageCache>();
    StageSource source = stage_source(program);
    source.fragment_only = pass != MaterialPass::Forward && pass != MaterialPass::Shadow;
    source.pass = pass == MaterialPass::Forward ? first_pass : pass;
    const bool pending = pending_stages_.contains(key);
    const bool sync = pipeline_maker_ == nullptr || (!pending && (!warming_ || capture_waits() || census_running_));
    if (sync && pipeline_maker_ != nullptr) {
        for (const auto& [pk, pjob] : pending_stages_)
            if (pjob != nullptr && job_done(*pjob) && pjob->stages != nullptr) merge_made_stages(*pjob->stages);
    }
    StageCache hits;
    std::vector<StageAsk> asks;
    if (!pending) {
        asks = StageSource::asks_for(device_, source, variant, debug_group);
        bool all_cached = !asks.empty();
        for (const StageAsk& a : asks) {
            const StageRequest rk = StageSource::key_of(a);
            if (const auto cit = stage_cache_->map.find(rk); cit != stage_cache_->map.end() && cit->second != nullptr) {
                hits.map.try_emplace(rk, cit->second);
            } else {
                all_cached = false;
            }
        }
        if (all_cached) {
            for (const StageAsk& a : asks) out.stages.stage(a.slot) = hits.map[StageSource::key_of(a)];
            out.ok = true;
            return true;
        }
        if (!source.fragment_only && pass == MaterialPass::Forward) {
            const auto take = [&](std::uint32_t v, StageGroup g) {
                for (const StageAsk& a : StageSource::asks_for(device_, source, v, g)) {
                    const StageRequest rk = StageSource::key_of(a);
                    if (const auto cit = stage_cache_->map.find(rk); cit != stage_cache_->map.end() && cit->second != nullptr)
                        hits.map.try_emplace(rk, cit->second);
                }
            };
            for (StageForm at{variant, debug_group}, next;; at = next) {
                const StageGroup forms = form_turns(*source.info, at.variant);
                if (at.variant != variant) take(at.variant, at.group);
                if (!shaders::compiler_available()) for (const StageGroup turn : {kNoClipmapStages, kCoveredStages, static_cast<StageGroup>(kNoClipmapStages | kCoveredStages)}) if ((turn & ~forms) == 0) take(at.variant, static_cast<StageGroup>(at.group ^ turn));
                if ((next = next_form(*source.info, source.graph, at, debug_group, 0)) == at) break;
            }
        }
    }
    if (sync) {
        const r::ObjectCause asked(cause);
        source.on_first_use = census_running_;
        (void)build_stages(device_, source, variant, out, debug_group, &hits);
        merge_made_stages(out);
        return true;
    }
    auto& job = pending_stages_[key];
    bool next = false;
    if (job == nullptr) {
        job = std::make_shared<PipelineJob>();
        job->variant = variant;
        job->debug_group = debug_group;
        job->source = std::move(source);
        job->hits = std::move(hits);
        job->cause = cause;
        job->stages = std::make_unique<MaterialStagesOut>();
        job->asks = std::move(asks);
        job->ahead = asks_ahead_;
        PipelineMaker& m = *pipeline_maker_;
        const std::lock_guard lock(m.mutex);
        next = m.queue_job(job, asks_stand_in_);
    } else want(job);
    if (capture_waits() || census_running_) wait_made(*job);
    else if (!warming_ || !made_in_frame(*job, next)) { note_lack(job); return false; }
    const std::shared_ptr<PipelineJob> made = std::move(job);
    pending_stages_.erase(key);
    out = std::move(*made->stages);
    merge_made_stages(out);
    return true;
}

// The frame waits only for a job the idle worker begins now (`next`): one the pack, the archive or the driver's cache holds is made within it.
bool Renderer::made_in_frame(const PipelineJob& job, bool next) {
    PipelineMaker& m = *pipeline_maker_;
    std::unique_lock lock(m.mutex);
    if (m.wait_frame != frame_) { m.wait_frame = frame_; m.wait_left_ns = m.wait_ns; }
    if (job.done || !next || asks_together_ || m.wait_left_ns <= 0) return job.done;
    const core::ScopedZone zone("pipeline-worker-wait", "renderer");
    m.waits.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t from = platform::monotonic_ns();
    const bool made = m.finished.wait_for(lock, std::chrono::nanoseconds(m.wait_left_ns), [&] { return job.done; });
    m.wait_left_ns -= platform::monotonic_ns() - from;
    return made;
}

void Renderer::wait_made(const PipelineJob& job) {
    PipelineMaker& m = *pipeline_maker_;
    std::unique_lock lock(m.mutex);
    ++pipeline_maker_->waited_for;
    pipeline_maker_->wake.notify_all();
    m.put_first(job);
    m.finished.wait(lock, [&] { return job.done; });
    --pipeline_maker_->waited_for;
}

void Renderer::want(const std::shared_ptr<PipelineJob>& job) {
    if (asks_ahead_ || job == nullptr || pipeline_maker_ == nullptr) return;
    const bool next = [&] {
        const std::lock_guard lock(pipeline_maker_->mutex);
        return pipeline_maker_->want(job);
    }();
    if (next && warming_) (void)made_in_frame(*job, true);
}

bool Renderer::world_job_waits() const {
    const std::lock_guard lock(pipeline_maker_->mutex);
    return !pipeline_maker_->world.empty();
}

void Renderer::make_next(PipelineJob& job) {
    const std::lock_guard lock(pipeline_maker_->mutex);
    job.first = true;
    pipeline_maker_->put_first(job);
}

void Renderer::note_lack(const std::shared_ptr<PipelineJob>& job) {
    if (capture_lacks_ != nullptr && std::ranges::find(*capture_lacks_, job) == capture_lacks_->end()) capture_lacks_->push_back(job);
}

void Renderer::make_first(std::span<const std::shared_ptr<PipelineJob>> jobs) {
    if (pipeline_maker_ == nullptr || jobs.empty()) return;
    const std::lock_guard lock(pipeline_maker_->mutex);
    for (const std::shared_ptr<PipelineJob>& job : jobs) job->first = true;
    std::ranges::stable_partition(pipeline_maker_->queue, [](const std::shared_ptr<PipelineJob>& job) { return job->first || job->begun; });
}

std::size_t Renderer::jobs_left(std::span<const std::weak_ptr<PipelineJob>> jobs) const {
    if (pipeline_maker_ == nullptr || jobs.empty()) return 0;
    const std::lock_guard lock(pipeline_maker_->mutex);
    return static_cast<std::size_t>(std::ranges::count_if(jobs, [](const std::weak_ptr<PipelineJob>& w) { const auto job = w.lock(); return job != nullptr && !job->done; }));
}

std::string Renderer::first_job_left(std::span<const std::weak_ptr<PipelineJob>> jobs) const {
    if (pipeline_maker_ == nullptr) return {};
    const std::lock_guard lock(pipeline_maker_->mutex);
    for (const std::weak_ptr<PipelineJob>& w : jobs)
        if (const auto job = w.lock(); job != nullptr && !job->done) return (job->stages != nullptr ? "the stages of " : job->fragment != nullptr ? "" : "the pipeline of ") + job->cause;
    return {};
}

const Renderer::PipelineJob* Renderer::forward_job(const PipelineKey& key) const {
    if (const auto it = pending_pipelines_.find(key); it != pending_pipelines_.end() && it->second != nullptr) return it->second.get();
    if (key.program >= programs_.size() || programs_[key.program] == nullptr) return nullptr;
    const auto stages = [&](std::uint32_t variant, StageGroup group, MaterialPass pass) -> const PipelineJob* {
        const auto it = pending_stages_.find({key.program, variant, group, pass});
        return it != pending_stages_.end() ? it->second.get() : nullptr;
    };
    const std::uint32_t variant = program_variant(program_row(programs_, key.program), key.stage_variant());
    const StageGroup group = stage_debug_group(program_row(programs_, key.program), variant, key.stage_group());
    if (const PipelineJob* job = stages(variant, group, MaterialPass::Forward)) return job;
    const MaterialPass pass = forward_pass_of(key);
    const MaterialStages* st = pass == MaterialPass::Forward ? nullptr : drawn_stages(key.program, variant, group);
    return st != nullptr ? stages(st->variant, st->debug_group, pass) : nullptr;
}

void Renderer::make_largest_first(std::vector<std::pair<float, PipelineKey>>& waits) {
    if (pipeline_maker_ == nullptr || waits.empty()) return;
    std::ranges::stable_sort(waits, std::ranges::greater{}, &std::pair<float, PipelineKey>::first);
    std::unordered_map<const PipelineJob*, std::size_t> places;
    for (const auto& [size, key] : waits) if (const PipelineJob* job = forward_job(key)) places.try_emplace(job, places.size() + 1);
    const auto place = [&](const std::shared_ptr<PipelineJob>& job) {
        if (job->first || job->begun) return std::size_t{0};
        const auto it = places.find(job.get());
        return it != places.end() ? it->second : places.size() + 1;
    };
    PipelineMaker& m = *pipeline_maker_;
    const std::lock_guard lock(m.mutex);
    if (!std::ranges::is_sorted(m.queue, {}, place)) std::ranges::stable_sort(m.queue, {}, place);
}

void Renderer::take_ready_shadow_pipelines() {
    if (capturing_) return;
    bool arrived = false;
    for (auto it = pending_shadow_.begin(); it != pending_shadow_.end();) {
        r::PipelineHandle& dst = shadow_pipelines_[it->first];
        if (take_made(it->second, dst)) { it = pending_shadow_.erase(it); arrived = true; }
        else ++it;
    }
    for (auto it = pending_stage_shadow_.begin(); it != pending_stage_shadow_.end();) {
        r::PipelineHandle& dst = stage_shadow_pipelines_[it->first];
        if (take_made(it->second, dst)) { it = pending_stage_shadow_.erase(it); arrived = true; }
        else ++it;
    }
    for (auto it = skipped_shadow_stages_.begin(); it != skipped_shadow_stages_.end();) {
        const StageKey sk{it->first, it->second, std::uint8_t{0}, MaterialPass::Shadow};
        const auto pit = pending_stages_.find(sk);
        if (pit == pending_stages_.end() || pit->second == nullptr || job_done(*pit->second)) {
            if (pit != pending_stages_.end()) {
                const std::shared_ptr<PipelineJob> made = std::move(pit->second);
                pending_stages_.erase(pit);
                if (made != nullptr && made->stages != nullptr) {
                    MaterialStagesOut built = std::move(*made->stages);
                    install_shadow_stages(it->first, it->second, built);
                }
            }
            it = skipped_shadow_stages_.erase(it);
            arrived = true;
        } else {
            ++it;
        }
    }
    if (arrived && shadow_pipeline_skipped_) {
        // casters still skipped for their forward pipeline redraw their own boxes when it is made: only the others need the whole redraw
        const bool owed = !shadow_skipped_ids_.empty() && std::all_of(shadow_skipped_ids_.begin(), shadow_skipped_ids_.end(), [&](const CasterId& id) { return std::any_of(forward_owed_.begin(), forward_owed_.end(), [&](const OwedForward& o) { return o.id == id && !o.whole; }); });
        if (!owed) {
            sun_cache_emptied_ = true;
            if (local_shadow_cache_) local_shadow_cache_->mark_all_dirty();
        }
        if (pending_shadow_.empty() && pending_stage_shadow_.empty() && skipped_shadow_stages_.empty()) { shadow_pipeline_skipped_ = false; shadow_skipped_ids_.clear(); }
    }
    // a skipped caster's forward pipeline that is made, refused or no longer asked for: the boxes it was skipped in draw again
    std::erase_if(forward_owed_, [&](const OwedForward& o) {
        const auto pending = pending_pipelines_.find(o.key);
        bool done = !o.asked;
        if (pending != pending_pipelines_.end()) done = done || pending->second == nullptr || job_done(*pending->second);
        else done = done || (pipelines_.contains(o.key) && !stages_in_making(o.key.program, o.key.stage_variant(), o.key.stage_group(), forward_pass_of(o.key)));
        if (!done) return false;
        owed_whole_ = owed_whole_ || o.whole;
        owed_boxes_.insert(owed_boxes_.end(), o.boxes.begin(), o.boxes.end());
        return true;
    });
}

bool Renderer::record_stage_shadow_pending(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped) {
    const std::uint32_t v = program_variant(program_row(programs_, program), lit_caster_variant(variant));
    const std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, bool> key{program, v, cull, layout, flipped};
    if (pending_stage_shadow_.contains(key)) return true;
    if (stages_in_making(program, v, 0, MaterialPass::Shadow)) { skipped_shadow_stages_.emplace(program, v); return true; }
    return false;
}

bool Renderer::stage_shadow_made(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped) const {
    const auto it = stage_shadow_pipelines_.find({program, program_variant(program_row(programs_, program), lit_caster_variant(variant)), cull, layout, flipped});
    return it != stage_shadow_pipelines_.end() && it->second.valid();
}

bool Renderer::stages_in_making(std::uint32_t program, std::uint32_t variant, StageGroup debug_group, MaterialPass pass) const {
    if (program >= programs_.size() || programs_[program] == nullptr) return false;
    const std::uint32_t pv = program_variant(program_row(programs_, program), pass == MaterialPass::Shadow ? lit_caster_variant(variant) : variant);
    if (pass == MaterialPass::Shadow) return pending_stages_.contains({program, pv, StageGroup{0}, MaterialPass::Shadow});
    const StageGroup group = debug_group == kPassStages ? pass_group(program, pv) : stage_debug_group(program_row(programs_, program), pv, debug_group);
    if (pending_stages_.contains({program, pv, group, MaterialPass::Forward})) return true;
    if (pass == MaterialPass::Forward) return false;
    const MaterialStages* st = drawn_stages(program, pv, group);
    return st != nullptr && pending_stages_.contains({program, st->variant, st->debug_group, pass});
}

namespace {
// tests: a pipeline whose cause holds JAGE_RENDERER_FAIL_PIPELINE is refused, as a driver would refuse it
const std::string& refused_pipelines() {
    static const std::string refused = [] {
        std::string v;
        (void)platform::get_fault_switch("JAGE_RENDERER_FAIL_PIPELINE", v);
        return v;
    }();
    return refused;
}
}  // namespace

r::PipelineHandle Renderer::create_on_frame(const r::GraphicsPipelineDesc& desc, std::string_view cause) {
    const std::string& refused = refused_pipelines();
    const bool refuse = (!refused.empty() && cause.find(refused) != std::string_view::npos) || (!refused_pipelines_.empty() && cause.find(refused_pipelines_) != std::string_view::npos);
    const r::PipelineHandle p = refuse ? r::PipelineHandle{} : device_.create_graphics_pipeline(desc);
    if (!p.valid()) failed_pipelines_.emplace_back(cause);
    return p;
}

r::PipelineHandle Renderer::make_pipeline(const r::GraphicsPipelineDesc& desc, std::string_view cause, std::shared_ptr<PipelineJob>& pending, std::string_view census_group) {
    // a census's pipeline that play makes off the frame, so the pipeline list may leave it out (manual 26, "Prewarm")
    if (census_running_) {
        const r::RecordGroup group(census_group);
        std::string named;
        if (!census_material_file_.empty()) {
            named.assign(cause).append(" from assets/").append(census_material_file_);
            cause = named;
        }
        r::GraphicsPipelineDesc listed = desc;
        listed.listed_only = true;
        listed.given_back = census_gives_back_;
        const r::PipelineHandle p = create_on_frame(listed, cause);
        if (p.valid()) (census_pipelines_.emplace_back(PipelineJob::of(listed, cause)))->made = p;
        return p;
    }
    // a reflection probe bake or a capture is drawn once: it waits for its pipelines
    if (pipeline_maker_ == nullptr || !warming_ || capture_waits()) return create_on_frame(desc, cause);
    PipelineMaker& m = *pipeline_maker_;
    auto job = PipelineJob::of(desc, cause);
    job->ahead = asks_ahead_;
    bool next = false;
    {
        const std::lock_guard lock(m.mutex);
        next = m.queue_job(job, asks_stand_in_);
    }
    if (made_in_frame(*job, next)) return job->made;
    note_lack(job);
    pending = std::move(job);
    return {};
}

void Renderer::make_listed_pipelines() {
    if (census_list_only_ || census_stopped_) census_pipelines_.clear();
    if (census_pipelines_.empty()) return;
    JAGE_PROFILE_ZONE("renderer.listed-pipelines", "renderer");
    const std::vector<std::shared_ptr<PipelineJob>> listed = std::exchange(census_pipelines_, {});
    // one thread makes all pipelines of the same two stages: a driver's cache answers the later ones, and no two threads compile the same programs
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<PipelineJob*>> by_stages;
    for (const std::shared_ptr<PipelineJob>& job : listed) by_stages[{job->desc.vertex->code_hash(), job->desc.fragment != nullptr ? job->desc.fragment->code_hash() : 0}].push_back(job.get());
    std::vector<std::span<PipelineJob* const>> groups;
    for (const auto& [stages, same] : by_stages) groups.emplace_back(same);
    std::ranges::stable_sort(groups, std::ranges::greater{}, [](std::span<PipelineJob* const> g) { return g.size(); });  // the longest first, so none is left alone at the end
    std::mutex asks;
    std::size_t begun = 0;
    const auto goes_on = [&] {
        const std::lock_guard lock(asks);
        return census_goes_on(begun++);
    };
    on_makers("listed-pipelines", groups.size(), [&](std::size_t i) {
        // the one before goes after its successor is made: a driver may keep what the two share only while one of them lives
        r::PipelineHandle held;
        for (PipelineJob* job : groups[i]) {
            if (!goes_on()) break;
            const r::ObjectCause asked(job->cause);
            job->done = device_.make_listed(job->made, job->desc);
            job->refused = !job->done;
            if (!census_gives_back_) continue;
            if (held.valid()) device_.unmake_listed(held);
            held = job->made;
        }
        if (held.valid()) device_.unmake_listed(held);
    });
    for (const std::shared_ptr<PipelineJob>& job : listed) if (job->refused) failed_pipelines_.push_back(job->cause);
}

bool Renderer::finish_pending_job(const std::shared_ptr<PipelineJob>& job, r::PipelineHandle& out) noexcept {
    if (job == nullptr || !job->done || !job->made.valid()) return false;
    out = job->made;
    return true;
}

bool Renderer::make_fragment(std::shared_ptr<PipelineJob>& pending, std::string_view file, const std::string& entry, const std::vector<std::string>& defines, std::unique_ptr<Shader>& out, std::string& error) {
    if (pipeline_maker_ == nullptr) {
        out = std::make_unique<Shader>();
        if (!build_shader(device_, file, entry, r::ShaderStage::Fragment, defines, *out, error)) out.reset();
        return true;
    }
    if (pending == nullptr) {
        pending = std::make_shared<PipelineJob>();
        pending->fragment = std::make_unique<Shader>();
        pending->file = std::string(file);
        pending->entry = entry;
        pending->defines = defines;
        pending->cause = "fragment " + entry;
        const std::lock_guard lock(pipeline_maker_->mutex);
        (void)pipeline_maker_->queue_job(pending);
        note_lack(pending);
        return false;
    }
    if (!job_done(*pending)) { note_lack(pending); return false; }
    const std::shared_ptr<PipelineJob> made = std::move(pending);
    error = made->error;
    if (error.empty()) out = std::move(made->fragment);
    return true;
}

bool Renderer::job_done(const PipelineJob& job) const {
    if (pipeline_maker_ == nullptr) return true;
    const std::lock_guard lock(pipeline_maker_->mutex);
    return job.done;
}

namespace {
template <typename Map, typename Of, typename Gone>
void erase_of_program(Map& map, Of&& of_program, Gone&& gone) {
    for (auto it = map.begin(); it != map.end();) {
        if (!of_program(it->first)) { ++it; continue; }
        gone(it->second);
        it = map.erase(it);
    }
}
}  // namespace

void Renderer::retire_graph_programs() {
    settle_retired_programs();
    if (materials_ == nullptr || materials_->shader_departures() == graph_departures_seen_) return;
    // a census and a capture draw with the programs they listed
    if (census_running_ || census_collecting_ || capturing_) return;
    graph_departures_seen_ = materials_->shader_departures();
    if (graph_programs_.empty()) return;
    JAGE_PROFILE_ZONE("renderer.retire-graph-programs", "renderer");
    const std::vector<std::string> used = materials_->graph_shaders_in_use();
    const auto named = [&](std::string_view shader) { return std::binary_search(used.begin(), used.end(), shader, std::less<>{}); };
    for (std::uint32_t p = kMaterialPrograms; p < programs_.size(); ++p)
        if (programs_[p] != nullptr && !named(programs_[p]->shader)) retire_graph_program(p);
    std::erase_if(graph_programs_, [&](const auto& e) { return !named(e.first); });
}

void Renderer::retire_graph_program(std::uint32_t program) {
    const std::unique_ptr<MaterialProgram> gone = std::move(programs_[program]);
    programs_[program] = nullptr;
    RetiredStages kept;
    const auto keep = [&](const std::shared_ptr<Shader>& s) { if (s != nullptr) kept.stages.push_back(s); };
    for (const auto& [key, st] : gone->variants) { keep(st.vs); keep(st.vs_covered); keep(st.fs); keep(st.dn); keep(st.shadow_vs); keep(st.shadow_fs); keep(st.dn_layers); keep(st.fs_motion); keep(st.fs_depth); keep(st.fs_ldr); }
    for (const auto& [variant, st] : gone->shadow_variants) { keep(st.vs); keep(st.fs); }
    // the generated file's stages leave both caches unless another live program was generated into the same file
    const bool file_shared = std::any_of(programs_.begin(), programs_.end(), [&](const std::unique_ptr<MaterialProgram>& o) { return o != nullptr && o->graph && o->source_path == gone->source_path; });
    if (!file_shared && !gone->source_path.empty()) {
        if (stage_cache_ != nullptr)
            std::erase_if(stage_cache_->map, [&](const auto& e) { if (e.first.file != gone->source_path) return false; keep(e.second); return true; });
        if (pipeline_maker_ != nullptr) {
            { const std::lock_guard lock(pipeline_maker_->mutex); pipeline_maker_->forget.push_back(gone->source_path); }
            pipeline_maker_->wake.notify_all();
        }
    }
    const auto drop = [&](r::PipelineHandle& h) { if (h.valid()) device_.destroy(h); };
    const auto later = [&](std::shared_ptr<PipelineJob>& job) { if (job != nullptr) retired_jobs_.push_back(std::move(job)); };
    erase_of_program(pipelines_, [&](const PipelineKey& k) { return k.program == program; }, drop);
    erase_of_program(pending_pipelines_, [&](const PipelineKey& k) { return k.program == program; }, later);
    if (stencil_turn_ != nullptr) {
        erase_of_program(stencil_turn_->pipelines, [&](const PipelineKey& k) { return k.program == program; }, drop);
        erase_of_program(stencil_turn_->pending_pipelines, [&](const PipelineKey& k) { return k.program == program; }, later);
    }
    erase_of_program(target_pipelines_, [&](const auto& k) { return k.first.program == program; }, drop);
    erase_of_program(depth_normals_pipelines_, [&](const auto& k) { return std::get<0>(k) == program; }, drop);
    erase_of_program(pending_depth_normals_, [&](const auto& k) { return std::get<0>(k) == program; }, later);
    erase_of_program(stage_shadow_pipelines_, [&](const auto& k) { return std::get<0>(k) == program; }, drop);
    erase_of_program(pending_stage_shadow_, [&](const auto& k) { return std::get<0>(k) == program; }, later);
    erase_of_program(pending_stages_, [&](const StageKey& k) { return std::get<0>(k) == program; }, later);
    occlusion_retire_program(program);
    view_modes_retire_program(program);
    std::erase_if(skipped_shadow_stages_, [&](const std::pair<std::uint32_t, std::uint32_t>& k) { return k.first == program; });
    // a caster skipped for a pipeline that is no longer asked for: its boxes draw again
    std::erase_if(forward_owed_, [&](const OwedForward& o) {
        if (o.key.program != program) return false;
        owed_whole_ = owed_whole_ || o.whole;
        owed_boxes_.insert(owed_boxes_.end(), o.boxes.begin(), o.boxes.end());
        return true;
    });
    census_groups_.erase(program);
    census_feature_programs_.erase(program);
    census_content_programs_.erase(program);
    ++graph_remaps_;
    ++graph_programs_retired_;
    // a pipeline job the worker has queued reads its stages by pointer: they stay until every job asked so far is made
    if (pipeline_maker_ != nullptr && !kept.stages.empty()) {
        kept.maker = pipeline_maker_.get();
        kept.asked = pipeline_maker_->asked.load(std::memory_order_relaxed);
        retired_stages_.push_back(std::move(kept));
    }
}

void Renderer::settle_retired_programs() {
    if (retired_jobs_.empty() && retired_stages_.empty()) return;
    // stages the worker made after their program was retired leave its cache as well
    std::vector<std::string> forget;
    std::erase_if(retired_jobs_, [&](const std::shared_ptr<PipelineJob>& job) {
        if (!job_done(*job)) return false;
        if (job->made.valid()) device_.destroy(job->made);
        if (job->stages != nullptr && job->source.graph) forget.push_back(job->source.file);
        return true;
    });
    if (pipeline_maker_ != nullptr && !forget.empty()) {
        { const std::lock_guard lock(pipeline_maker_->mutex); pipeline_maker_->forget.insert(pipeline_maker_->forget.end(), forget.begin(), forget.end()); }
        pipeline_maker_->wake.notify_all();
    }
    std::uint64_t unmade = std::numeric_limits<std::uint64_t>::max();  // the first job asked that is not made: several threads end them out of order
    if (pipeline_maker_ != nullptr) {
        const std::lock_guard lock(pipeline_maker_->mutex);
        for (const std::shared_ptr<PipelineJob>& job : pipeline_maker_->queue) unmade = std::min(unmade, job->number);
        for (const std::shared_ptr<PipelineJob>& job : pipeline_maker_->world) unmade = std::min(unmade, job->number);
        if (pipeline_maker_->world_now != nullptr) unmade = std::min(unmade, pipeline_maker_->world_now->number);
    }
    std::erase_if(retired_stages_, [&](const RetiredStages& r) { return pipeline_maker_.get() != r.maker || unmade > r.asked; });
}

Renderer::GraphProgramCounts Renderer::graph_program_counts() const {
    GraphProgramCounts c;
    for (std::size_t p = kMaterialPrograms; p < programs_.size(); ++p) if (programs_[p] != nullptr) ++c.programs;
    for (const auto& [k, h] : pipelines_) if (k.program >= kMaterialPrograms && h.valid()) ++c.pipelines;
    for (const auto& [k, h] : target_pipelines_) if (k.first.program >= kMaterialPrograms && h.valid()) ++c.pipelines;
    for (const auto& [k, h] : depth_normals_pipelines_) if (std::get<0>(k) >= kMaterialPrograms && h.valid()) ++c.pipelines;
    for (const auto& [k, h] : stage_shadow_pipelines_) if (std::get<0>(k) >= kMaterialPrograms && h.valid()) ++c.pipelines;
    c.cached_stages = stage_cache_ != nullptr ? stage_cache_->map.size() : 0;
    c.waiting = retired_jobs_.size() + retired_stages_.size();
    c.retired = graph_programs_retired_;
    return c;
}

bool Renderer::take_made(std::shared_ptr<PipelineJob>& pending, r::PipelineHandle& out) {
    if (pending == nullptr || pipeline_maker_ == nullptr) return false;
    std::unique_lock lock(pipeline_maker_->mutex);
    // a capture is drawn once: it waits for one the worker is still making
    if (capture_waits()) {
        ++pipeline_maker_->waited_for;
        pipeline_maker_->wake.notify_all();
        pipeline_maker_->finished.wait(lock, [&] { return pending->done; });
        --pipeline_maker_->waited_for;
    }
    if (!pending->done) { note_lack(pending); return false; }
    if (!pending->ahead) pipeline_maker_->late.fetch_add(1, std::memory_order_relaxed);
    out = pending->made;
    pending.reset();
    return true;
}

std::size_t Renderer::make_switched_pipelines(const RenderSettings* player_settings) {
    std::vector<PipelineKey> forward;
    for (const auto& [key, handle] : pipelines_) if (handle.valid() && key.depth_equal != kEqualDepth && forward_only_bits(info_of(key.program)) != 0) forward.push_back(key);
    std::vector<ShadowCasterKey> casters;
    for (const auto& [key, handle] : shadow_pipelines_) if (handle.valid()) casters.push_back(key);
    const std::size_t before = pipelines_.size() + shadow_pipelines_.size();
    const bool warming = warming_;
    warming_ = true;
    for (PipelineKey key : forward) {
        key.variant ^= static_cast<std::uint32_t>(kLitEmission);
        (void)pipeline(key);
    }
    if (player_settings != nullptr) {
        const auto& settings = *player_settings;
        const bool low = low_forms(settings);
        const auto lit = lit_frame_bits(settings, low);
        const auto samples = forward_samples(settings, camera_.camera);
        // Build the opaque hull exactly as a draw would, including for a transparent surface.
        auto warm_hull = [&](std::uint32_t material, std::uint32_t layout, bool flipped) {
            Bucket hull = instance_bucket(material, 0, 0, true, false, flipped, settings, lit, low, false);
            hull.layout = layout;
            PipelineKey key = frame_forward_key(hull, samples);
            (void)pipeline(key);
            key.variant ^= static_cast<std::uint32_t>(kLitEmission);
            (void)pipeline(key);
        };
        for (std::uint32_t slot = 0; slot < materials_->count(); ++slot)
            if (const std::uint32_t m = materials_->handle_at(slot); materials_->shader_of(m) == "Toon" && materials_->record(m) != nullptr) warm_hull(m, 0, false);
        for (const Bucket& b : buckets_)
            if (b.shader == "Toon" && (b.layout != 0 || b.flipped)) warm_hull(b.material, b.layout, b.flipped);
    }
    for (ShadowCasterKey key : casters) {
        key.clip = !key.clip;
        (void)shadow_pipeline(key);
    }
    warming_ = warming;
    return pipelines_.size() + shadow_pipelines_.size() - before;
}

}  // namespace jage::renderer
