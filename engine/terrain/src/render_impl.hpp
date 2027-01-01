#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/terrain/render.hpp"
#include "relief.hpp"
#include "render_internal.hpp"

namespace jage::terrain {

namespace detail {
inline constexpr std::uint32_t kFacePatchVertices = 4 * (25 + 9);
inline constexpr std::uint32_t kFramesInFlight = 3;
inline constexpr std::uint32_t kFlagLevelTint = 1, kFlagNoMorph = 2, kFlagNoLayers = 4, kFlagNoNormalMaps = 8, kFlagMixedSpecularOff = 16, kFlagAllSpecularOff = 32, kFlagNoMasks = 64, kFlagSoft = 128;

inline std::uint32_t float_bits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }

struct Probe {
    shaders::CompileResult result, vertex_result;
    std::vector<rhi::ShaderBinding> bindings, vertex_bindings;
    std::unique_ptr<rhi::ShaderObject> shader, vertex;
    rhi::PipelineHandle pipeline;
    bool tried = false, supported = false;
};

// A slot's words in the sample's record buffer: (side * side + 1) / 2 words of two codes, then the surface map's bytes four a word
[[nodiscard]] constexpr std::uint32_t sample_slot_word_count(std::uint32_t samples) noexcept {
    const std::uint32_t side = samples + 2, qside = samples + 1;
    return (side * side + 1) / 2 + (qside * qside + 3) / 4;
}
[[nodiscard]] bool run_sample_fragment(rhi::Device& dev, Probe& p, std::vector<std::uint32_t> in, std::uint32_t count, std::span<const std::uint32_t> records,
                                       std::uint32_t window, std::uint64_t slot_copy, std::vector<float>& out, std::string& error);
[[nodiscard]] bool run_probe(rhi::Device& dev, Probe& p, const char* entry, std::vector<std::uint32_t> in, std::uint32_t count,
                             std::uint32_t floats, rhi::BufferHandle layers, rhi::TextureHandle heights, std::uint64_t slot_copy, std::vector<float>& out,
                             std::string& error);
}  // namespace detail

class JageTerrainClipmap final : public renderer::ClipmapProvider {
public:
    using Box = renderer::ClipmapBox;
    JageTerrainClipmap(const scene::WorldTerrain& t, const scene::WorldGrid& grid, const TerrainMaterial& material, const detail::LayerArrays& layers);
    void bounds(double lo[3], double hi[3]) const noexcept override;
    void take_changes(std::vector<Box>& out) override;
    void voxelise(std::uint32_t level, const renderer::ClipmapInt3& brick, renderer::ClipmapBrick& rows, std::span<renderer::ClipmapCellSum> sums) const override;
    void set(std::size_t cell, std::shared_ptr<const RenderTile> tile);
    // the same tile with other codes or surface inside `rect`: only its bricks change
    void edit(std::size_t cell, std::shared_ptr<const RenderTile> tile, const TileRect& rect);
    void set_far(const std::shared_ptr<JageTerrainClipmap>& near);
    [[nodiscard]] std::uint64_t cpu_bytes() const noexcept override;
    // Keeps the colour map's mip of 512 texels a side at most, as encoded; its texels exist while a clipmap reads the terrain.
    void colour_map(const assets::TextureBlob& blob, bool srgb);
    void observed(bool on) override;
    [[nodiscard]] std::uint64_t colour_bytes() const noexcept { return palette_->source.bytes.capacity() + palette_->map.capacity() * sizeof(Colour); }
private:
    using Colour = std::array<std::uint8_t, 3>;
    struct Palette {
        std::array<Colour, 256> layers{};
        std::vector<Colour> map;
        std::uint32_t width = 0, height = 0;
        double extent_x = 0, extent_z = 0;
        rhi::Format format = rhi::Format::RGBA8Unorm;
        assets::TextureMip source;
        bool srgb = false;
        std::uint32_t readers = 0;  // clipmaps that read the terrain or its far one
        void read(bool on, std::uint32_t count);
    };
    struct Slot { std::shared_ptr<const RenderTile> tile; Box box; };
    scene::WorldGrid grid_;
    double base_, quantum_;
    std::shared_ptr<Palette> palette_;
    std::uint32_t readers_ = 0;
    std::shared_ptr<JageTerrainClipmap> near_;
    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::map<std::size_t, Box> changes_;
    mutable Box bounds_{};
    mutable bool bounds_dirty_ = true;
    void change(std::size_t cell, const Box& box);
    [[nodiscard]] Box box_of(const RenderTile& t) const;
    [[nodiscard]] std::shared_ptr<const RenderTile> at(double x, double z) const;
};

struct TerrainRenderer::Impl final : renderer::ProceduralSource, renderer::TerrainSampleSource {
    renderer::Renderer& rnd;
    rhi::Device& dev;
    scene::WorldTerrain terrain;
    scene::WorldGrid grid;
    std::uint32_t samples = 0, levels = 0, slots = 0;
    rhi::TextureHandle array, surface;
    rhi::TextureHandle blends;  // each quad's second layer and its share; made with the first tile that holds one
    bool soft = false;          // the device and the profile draw soft borders
    std::uint32_t array_index = 0, surface_index = 0, blends_index = 0;
    rhi::ResourceState array_state = rhi::ResourceState::Common, surface_state = rhi::ResourceState::Common, blends_state = rhi::ResourceState::Common;
    std::uint32_t mesh = 0, face_mesh = 0, material = 0, holes_material = 0, plain_material = 0, plain_holes_material = 0, albedo = 0;
    std::string key_name;
    std::vector<std::uint8_t> remap;           // world layer to array layer, kCutQuad kept
    std::array<std::uint8_t, 256> layer_present{};
    bool layered = false, hole_casters = true, all_specular_off = false, mixed_specular_off = false, heights_only = false;
    std::function<void(rhi::CommandList&)> upload_prologue;
    float colour_start = 0, colour_inverse = 0, world_inverse_x = 0, world_inverse_z = 0;
    std::uint32_t rendering_layers = 1;        // the lights and decals the terrain takes
    mutable std::mutex contact_mutex;
    std::uint64_t tile_revision = 0;
    std::vector<std::shared_ptr<RenderTile>> tiles;
    std::shared_ptr<JageTerrainClipmap> clipmap;
    std::vector<std::uint32_t> slot_by_chunk;  // per grid chunk, its slot or kNoSlot
    std::vector<std::uint8_t> drawn;           // per grid chunk, 1 while resident (a far terrain's cover)
    Impl* near_of = nullptr;                   // set: this is the far terrain around that near one
    Impl* far_of = nullptr;                    // set: paired far terrain around this near one
    bool orphaned = false;                     // set when near dies before far: draws nothing, cannot re-pair
    [[nodiscard]] std::uint32_t layers() const noexcept { return near_of != nullptr ? near_of->rendering_layers : rendering_layers; }
    FarCover cover;
    float range_scale = 1;                     // the far terrain's levels start this many times further out
    bool morph_top = false;
    struct Pending { rhi::BufferHandle buffer; rhi::CommandList* list = nullptr; std::uint64_t fence = 0; };
    std::vector<Pending> pending;              // staging buffers of slot copies the GPU has not finished
    std::vector<std::uint32_t> free_after;
    std::vector<const RenderTile*> view;
    bool tint = false, morph = true;
    int uniform = -1;
    TerrainStats stats;
    SampleFrame frame;
    LodRanges ranges;
    std::vector<TerrainNode> nodes;
    std::vector<std::uint32_t> order, draw_order;  // the selection front to back, and the nodes of it the camera draws, in draw order
    std::vector<float> nearest;               // each node's box, its squared distance to the camera
    schema::Vec3 camera{};
    std::uint32_t selected_frame = 0xFFFFFFFFu;
    float face_distance = 0;                  // the level distance of the selection when a probe's face made it, else 0
    std::uint32_t probe_frame = 0xFFFFFFFFu;  // the frame stats.probe_nodes counts
    bool shadows_on = true, stochastic_on = true;
    std::uint64_t array_bytes = 0, mesh_bytes = 0;
    // the tests' compute probes
    std::unique_ptr<detail::Probe> normals_probe = std::make_unique<detail::Probe>();
    std::unique_ptr<detail::Probe> surface_probe = std::make_unique<detail::Probe>();
    std::unique_ptr<detail::Probe> sample_probe = std::make_unique<detail::Probe>();
    float first_inverse_tile = 0.25f;
    std::uint32_t stochastic_cells = 0;  // stochastic sampling: its cells in kLayerWrap (manual 15, "Stochastic sampling"), 0 when off
    // Global bindless texture aliases created on first sample-block write (released with the textures)
    bool aliases_ready = false;
    bool warned_grid_overflow = false, warned_tex_full = false, warned_buf_full = false;
    std::uint32_t alias_splat = 0, alias_normal = 0, alias_colour = 0, alias_image = 0, alias_mask = 0;
    std::vector<std::uint32_t> last_sample_words;
    std::uint32_t sample_revision = 0;
    // texture slots: the slots whose texels the sample's record buffer does not hold yet, and the layout it was last written in
    std::vector<std::uint8_t> sample_stale;
    std::vector<std::uint32_t> slot_edits;     // per slot, its in-place updates: part of what a shadow cache compares
    std::uint64_t sample_layout = 0;
    bool warned_records_size = false;
    struct SampleRecordLayout { std::uint32_t block = 0, layers = 0, near_first = 0, near_words = 0, far_first = 0, far_words = 0, words = 0; std::uint64_t id = 0; };
    [[nodiscard]] bool sample_records_layout(std::span<const std::uint32_t> block, SampleRecordLayout& out);
    void sample_slot_words(std::uint32_t slot, std::vector<std::uint32_t>& out) const;
    void build_sample_records(renderer::Renderer& renderer, const renderer::RenderSettings& settings, bool all, bool consume, renderer::TerrainSampleRecords& out,
                              std::uint32_t* collisions_out);
    std::uint32_t material_flags = 0;
    // what the two materials were made of: a far terrain on a texture slots device makes its own pair from the near one's
    struct MaterialSource {
        renderer::GpuMaterial record;
        std::vector<renderer::GpuTerrainLayer> layers;
        bool has_graph = false;
        core::json::Value graph;
        std::shared_ptr<const std::array<renderer::PreparedTerrainGraph, 2>> graphs;
        std::string assets_dir;
        renderer::MaterialTextureLoader load;
        renderer::MaterialTextureImportLoader load_import;
    };
    MaterialSource source;
    // `source` with the sampler its layers have now: another filtering gives the store's records new samplers and frees the old ones
    [[nodiscard]] MaterialSource source_now() const;
    // the surface graph has its own word on puddles
    [[nodiscard]] bool graph_puddles() const noexcept { return source.graphs != nullptr && ((*source.graphs)[0].generated.blocks & shadergraph::kBlockPuddle) != 0; }
    [[nodiscard]] bool make_materials(const MaterialSource& from, std::string& error);
    [[nodiscard]] bool make_pair(const MaterialSource& from, const renderer::GpuMaterial& record, const char* name, const char* holes_name, std::uint32_t& solid, std::uint32_t& holes, std::string& error);
    [[nodiscard]] static renderer::GpuMaterial plain_record(renderer::GpuMaterial record) noexcept;  // without stochastic sampling
    struct GpuMaterialView { const renderer::GpuMaterial* record = nullptr; };
    [[nodiscard]] GpuMaterialView record() const { return GpuMaterialView{rnd.materials().record(material)}; }

    Impl(renderer::Renderer& r_, const scene::WorldTerrain& t, const scene::WorldGrid& g) : rnd(r_), dev(r_.device()), terrain(t), grid(g) {}
    ~Impl() override;
    [[nodiscard]] std::shared_ptr<RenderTile> retire_slot(std::uint32_t slot) noexcept;

    [[nodiscard]] std::string_view key() const noexcept override { return key_name; }
    [[nodiscard]] std::vector<std::uint32_t> build_header(const SampleFrame& f, std::uint32_t flags, const schema::Vec3& cam,
                                                          const LodRanges& r, float c_start, float c_inv) const;
    [[nodiscard]] std::vector<std::uint32_t> header() const;
    static void append(std::vector<std::uint32_t>& w, const TerrainNode& n);
    [[nodiscard]] renderer::ProceduralDraw draw(rhi::BufferHandle buffer, std::uint32_t first_node, std::uint32_t count,
                                                const schema::Vec3& lo, const schema::Vec3& hi, bool holes, bool camera_pass,
                                                std::uint64_t content = 0) const;
    void reclaim();
    [[nodiscard]] bool in_probes() const noexcept override { return true; }
    void collect(renderer::Renderer& renderer, const renderer::ProceduralView& v, std::vector<renderer::ProceduralDraw>& out) override;
    void collect_camera(const renderer::ProceduralView& v, std::vector<renderer::ProceduralDraw>& out);
    void collect_casters(const renderer::ProceduralView& v, std::span<const renderer::ProceduralShadowView> views, std::vector<std::vector<renderer::ProceduralDraw>>& out);
    void note_face(const renderer::ProceduralView& v, const TerrainStats& before);  // the figures go to the probes', the others stay the cameras'
    [[nodiscard]] float level_distance(const renderer::ProceduralView& v) const;
    void collect_shadows(renderer::Renderer& renderer, const renderer::ProceduralView& v, std::span<const renderer::ProceduralShadowView> views,
                         std::vector<std::vector<renderer::ProceduralDraw>>& out) override;
    void collect_view_nodes(std::span<const renderer::ProceduralShadowView> views, std::span<std::vector<renderer::ProceduralDraw>> out,
                            const std::vector<TerrainNode>& from, bool own);
    void frame_flags(const renderer::RenderSettings& s);
    // the relief near the camera (manual 42, "Relief"); null without a depth or a patch
    std::unique_ptr<detail::ReliefState> relief;
    [[nodiscard]] detail::ReliefState& relief_state() { if (relief == nullptr) relief = std::make_unique<detail::ReliefState>(); return *relief; }
    [[nodiscard]] bool relief_wanted(const renderer::RenderSettings& s) const noexcept;
    [[nodiscard]] bool relief_asked(const renderer::RenderSettings& s) const noexcept;   // by the world and the settings, whatever the device can
    [[nodiscard]] std::optional<std::size_t> relief_form(const renderer::RenderSettings& s) const noexcept;  // of ReliefState::forms, none for the plain ground
    bool relief_told = false;  // that the device cannot
    [[nodiscard]] bool relief_make(bool flat, std::string& error);           // the mesh and the materials, once
    [[nodiscard]] detail::ReliefField* relief_field(const renderer::ProceduralView& v, std::vector<renderer::ProceduralDraw>& out);  // this camera's, its tiles of the frame listed; null: the plain ground
    void relief_scroll(detail::ReliefField& f);
    void detail_scroll(detail::ReliefField& f);
    void relief_tile(std::vector<std::uint32_t>& out, std::uint32_t level, std::int32_t tx, std::int32_t tz, std::int32_t span) const;
    void relief_mirrors(detail::ReliefField& f);
    void relief_dirty(const TileRect& samples);                   // the field over these samples of the world is composed anew
    void relief_chunk(std::uint32_t cx, std::uint32_t cz);        // the chunk came or went: its place and its neighbours' borders
    void relief_heights_changed() noexcept;
    void relief_head(std::vector<std::uint32_t>& w, const detail::ReliefField& f) const;
    void relief_draws(const std::vector<TerrainNode>& nodes, const detail::ReliefField& f, const std::function<bool(const TerrainNode&)>& sees, bool cuts, bool content, bool rings, std::vector<renderer::ProceduralDraw>& out);
    void relief_casters(const detail::ReliefNodes& n, const detail::ReliefField& f, const renderer::ProceduralShadowView& view, std::vector<renderer::ProceduralDraw>& out);
    // A cached sun level the relief casts into: every node of it drawn from the camera's place, held on a grid; false: the level sees none
    [[nodiscard]] bool relief_shadows(const detail::ReliefField& f, const renderer::ProceduralShadowView& view, std::vector<renderer::ProceduralDraw>& out);
    void relief_release(detail::ReliefField& f);
    void relief_release();
    void record_ahead(renderer::Renderer& renderer, rendergraph::Graph& graph, std::vector<rendergraph::ResourceUse>& reads) override;
    void record(renderer::Renderer& renderer, const renderer::ProceduralView& v, std::vector<rendergraph::ResourceUse>& reads) override {
        (void)renderer; (void)v; (void)reads;
    }
    void next_materials(std::uint32_t present, const renderer::RenderSettings& next, std::vector<std::uint32_t>& out) const override;
    [[nodiscard]] bool reaches_shadow_distance(const renderer::RenderSettings& s) const noexcept override {
        return !orphaned && s.terrain && stats.resident != 0;
    }
    void build_sample_words(renderer::Renderer& renderer, const renderer::RenderSettings& settings, std::vector<std::uint32_t>& words,
                            std::uint32_t* collisions_out);
    [[nodiscard]] renderer::TerrainLayerMask terrain_layer_mask(std::uint32_t index) const noexcept override;
    [[nodiscard]] renderer::TerrainContact terrain_contact(double x, double z) const noexcept override;
    [[nodiscard]] bool terrain_relief(double x, double z, float& ground, float& height) const noexcept override;
    [[nodiscard]] bool terrain_cells(const renderer::RenderSettings& settings) const noexcept override;
    void write_terrain_sample(renderer::Renderer& renderer, const renderer::RenderSettings& settings, std::vector<std::uint32_t>& words) override;
    void write_terrain_sample_records(renderer::Renderer& renderer, const renderer::RenderSettings& settings, bool all, renderer::TerrainSampleRecords& out) override;
    [[nodiscard]] bool upload(std::uint32_t slot, const RenderTile& t, std::string& error);
    [[nodiscard]] bool make_blends(const RenderTile& t);  // true: the tile is the first with a soft border and the map is there now
    [[nodiscard]] std::uint8_t array_layer(std::uint8_t v) const noexcept { return remap.empty() || v == kCutQuad ? v : remap[v]; }
    void put_blend(const RenderTile& t, std::size_t i, std::uint8_t* texel) const noexcept;
    [[nodiscard]] bool upload_surface(std::uint32_t slot, const RenderTile& t, const TileRect& rect, std::string& error);
    [[nodiscard]] bool upload_heights(std::uint32_t slot, const RenderTile& t, const TileRect& rect, std::string& error);
    [[nodiscard]] bool copy_slot(std::span<const std::uint8_t> staging, const std::function<void(rhi::CommandList&, rhi::BufferHandle)>& copies, bool surface_too, std::string& error);
};

}  // namespace jage::terrain
