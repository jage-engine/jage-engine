#pragma once
#include <array>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/scene/transform.hpp"

// Extraction: the transform system runs, then the world is read once per frame into flat arrays; unchanged chunks keep their cached instances.
namespace jage::renderer {

// One part of a MeshRenderer: what it draws with its material slot `slot`.
struct HeldPart {
    std::uint64_t entity = 0;
    std::uint32_t slot = 0;
    auto operator<=>(const HeldPart&) const = default;
};

struct ExtractedInstance {
    Mat4 world;
    ecs::Entity entity;
    std::uint64_t mesh_key = 0;      // AssetRef id of the mesh sub-asset
    std::uint64_t material_key = 0;  // AssetRef id of the material
    std::uint32_t layers = 1;
    std::uint32_t sorting_layer = 0;   // transparent materials: the sorting layer id and order (manual 46, "The transparent order")
    std::int16_t order_in_layer = 0;
    std::uint32_t sorting_group = 0;   // the frame's sorting group (0: none)
    float lod_bias = 0;
    ShadowCastingMode shadow_casting_mode = ShadowCastingMode::On;
    WeatherCover weather_cover = WeatherCover::Auto;
    bool receive_shadows = true;     // MeshRenderer::receive_shadows
    float lod_fade_width = 0;
    bool lod_fade_animate = false;
    std::uint64_t impostor_key = 0;  // impostor_key() of the entity's Impostor component (0: none)
    float impostor_fraction = 0;     // Impostor::screen_fraction
    std::uint32_t part_offset = 0;   // rows back to slot zero, excluding empty materials
    std::uint64_t override_block = 0;  // MaterialOverride::block (0: none)
    std::uint64_t lod_group = 0;       // LodMember::group: the entity of the instance's LOD group (0: none)
    std::uint32_t lod_level = 0;       // LodMember::level
    std::uint32_t user_value = 0;      // RendererUserValue::value
    std::uint32_t sprite_entry = 0;    // 1-based in Extractor::sprites: a SpriteRenderer's quad, whose record holds the sprite words
    bool cloth = false;
    bool skinned = false;              // the entity has a SkinnedMesh
    std::uint32_t material = 0xFFFFFFFFu;  // store index after the binding and the override, set once per frame by the renderer
    std::uint32_t graph_override = 0;      // 1-based float4 slot in the per-instance graph property override buffer (0: none)
    std::uint32_t part = 0;            // the renderer's draw: material slot `part`; past the primitives an extra pass of the last
    std::uint32_t primitive = 0;       // the primitive it draws
    std::uint64_t renderer_mesh = 0;   // MeshRenderer::mesh, which mesh_key is a primitive of
    bool is_static = false;            // MeshRenderer::is_static
    bool occluder = true, occludee = true;  // MeshRenderer::occluder, occludee
    std::int32_t hlod_cell = -1;       // the renderer's far-field cell (Renderer::hlod_cells), set once per frame; -1 none
    std::uint64_t stable = 0;          // the entity's ecs::StableId (0: none): a far-field cell names its members by it
    bool hlod_proxy = false;           // a cell's far-field proxy the renderer adds, not an entity of the world
    bool drawn = false;                // a draw without an entity (Renderer::draw_mesh): no motion history
    bool has_bounds = false;           // drawn, group_impostor: the world bounds it is culled by instead of its mesh's
    schema::Vec3 bounds_min{}, bounds_max{};
    bool group_impostor = false;       // the impostor of a whole LOD group, at the level past its last
    std::uint32_t impostor_level = 0;  // group_impostor: the group's level whose parts it was made from
};
// Whether the lights' shadows hold the instance.
[[nodiscard]] inline bool casts_in_lights(const ExtractedInstance& e) noexcept { return e.shadow_casting_mode != ShadowCastingMode::Off && e.weather_cover != WeatherCover::Only; }
// Whether the map from above holds it, its material aside; a skinned mesh moves every frame and never does.
[[nodiscard]] inline bool covers_from_above(const ExtractedInstance& e) noexcept {
    return !e.skinned && e.weather_cover != WeatherCover::Off && (e.shadow_casting_mode != ShadowCastingMode::Off || e.weather_cover != WeatherCover::Auto);
}
// The key primitive `part` of a mesh binds under (Renderer::bind_mesh_parts); part 0 is the mesh itself.
[[nodiscard]] std::uint64_t mesh_part_key(std::uint64_t mesh, std::uint32_t part) noexcept;
// The key an impostor is bound under (Renderer::bind_impostor); never 0, frames and frame_size 0 stay 0. `materials`: the
// renderer's list, its entries after the first a source of the key.
[[nodiscard]] std::uint64_t impostor_key(std::uint64_t mesh_key, std::uint64_t material_key, const Impostor& impostor, std::span<const schema::AssetRef<MaterialAssetTag>> materials = {}) noexcept;
// The impostor of a whole LOD group (manual 15, "One impostor for a whole tree") is made from the level before the one shown where it
// takes over, or from the next finer one that has parts.
[[nodiscard]] std::uint32_t group_impostor_level(const LodGroup& group, float screen_fraction) noexcept;
// The group's height it takes over at: `screen_fraction`, or the end of the last level when that lies nearer.
[[nodiscard]] float group_impostor_height(const LodGroup& group, float screen_fraction) noexcept;
// Where a part stands below its group: folded over the local transforms from the part (`below` 0) up to the group's child.
[[nodiscard]] std::uint64_t impostor_place(std::uint64_t below, const scene::Transform& local) noexcept;
[[nodiscard]] std::uint64_t impostor_place(std::uint64_t below, const scene::AffineTransform& local) noexcept;
// What one part of the level adds to the impostor's key; the parts' hashes are summed, so their order is free. Never 0.
[[nodiscard]] std::uint64_t impostor_part_hash(const MeshRenderer& renderer, std::uint64_t place) noexcept;
[[nodiscard]] std::uint64_t group_impostor_key(std::uint64_t part_sum, const Impostor& impostor) noexcept;
// The bound impostors' spheres by key: centre and radius in the space they were made in.
using ImpostorSpheres = std::unordered_map<std::uint64_t, std::array<float, 4>>;
// The world box a group's impostor is culled by, from its sphere and `instance.world`.
void place_group_impostor(ExtractedInstance& instance, const std::array<float, 4>& sphere) noexcept;
// Gives each group's impostor the far-field cell that holds every part it was made from, -1 when a part has none or another one.
void cell_group_impostors(std::span<ExtractedInstance> instances);
// A bound sprite (Renderer::bind_sprite): its page and where it lies in it (manual 46, "Drawing sprites").
struct SpriteBinding {
    std::uint64_t page = 0;            // the atlas id, or the texture id of a loose or runtime sprite
    std::uint64_t block = 0;           // the page's property block: its texture and kind
    bool array = false;                // the page is an atlas's 2D array texture
    std::uint16_t layer = 0;
    std::uint16_t x = 0, y = 0, width = 0, height = 0;  // the trimmed rect in page texels, origin top-left
    std::uint16_t page_width = 0, page_height = 0;
    std::uint16_t trim_x = 0, trim_y = 0;               // the trimmed rect's offset in the untrimmed one, origin bottom-left
    std::uint16_t untrimmed_width = 0, untrimmed_height = 0;
    std::uint16_t border[4] = {0, 0, 0, 0};             // left, bottom, right, top in texels
    schema::Vec2 pivot{0.5f, 0.5f};
    float pixels_per_unit = 100;
};
inline constexpr std::size_t kSpriteWords = 16;
// What a sprite row adds beside its ExtractedInstance: the words its record holds in place of the inverse transpose.
struct SpriteExtract {
    std::uint64_t sprite = 0;
    std::uint64_t page = 0;            // SpriteBinding::page: the atlas or texture its run keys on
    std::uint32_t words[kSpriteWords] = {};
    std::uint8_t mode = 0, sort_point = 0, interaction = 0;
    float pivot[2] = {0, 0};           // the pivot in the quad's own units (the corner at 0, the far corner at 1)
    // a SpriteMask's row (manual 46, "Sprite masks"): its range; the cutoff is word 12
    bool mask = false, custom_range = false;
    std::int16_t front_order = 0, back_order = 0;
    std::uint32_t front_layer = 0, back_layer = 0;
};
// A sorting group of the last extract (manual 46, "Sorting groups"): ExtractedInstance::sorting_group indexes the table 1-based.
struct ExtractedSortingGroup {
    std::uint64_t entity = 0;
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    std::uint32_t parent = 0;          // the enclosing group, 1-based; 0: the camera's root list
    schema::Vec3 position{};           // the entity's world position, which its unit's depth measures
};
// The sprite words of a bound sprite drawn by a SpriteRenderer (manual 46, "Sprite words"); `rank` the sorting layer's.
void sprite_words(const SpriteBinding& binding, const SpriteRenderer& renderer, std::uint32_t rank, std::uint32_t (&out)[kSpriteWords]) noexcept;
// The quad's world: L2W x S(flip) x T(trimmed rect's corner from the pivot) x S(trimmed size), all in units.
[[nodiscard]] Mat4 sprite_world(const Mat4& local_to_world, const SpriteBinding& binding, const SpriteRenderer& renderer) noexcept;
// The pivot in the quad's own units: the point of the quad sprite_world places at the entity.
void sprite_pivot(const SpriteBinding& binding, const SpriteRenderer& renderer, float (&out)[2]) noexcept;
using SpriteBindings = std::unordered_map<std::uint64_t, SpriteBinding>;

// A renderer with a primitive that draws nothing (past its materials or an empty entry), reported once per renderer and world.
struct ShortRenderer { ecs::Entity entity; std::uint64_t mesh = 0; std::uint32_t primitives = 0, materials = 0, empty = 0; std::vector<std::uint32_t> silent; };
// The first renderer of a mesh whose slot 0 holds no material: it draws with the default material, reported once per mesh and world.
struct DefaultMaterialMesh { ecs::Entity entity; std::uint64_t mesh = 0; };
struct ExtractedLight {
    Light light;
    std::uint64_t entity = 0;  // the entity id (Environment::sun)
    schema::Vec3 position{};
    schema::Vec3 direction{0, -1, 0};
    schema::Vec3 up{0, 0, -1};  // the light's own up, square to `direction`: what a cookie's top points along
};
struct ExtractedCamera {
    Camera camera;
    Mat4 world;
    bool valid = false;
    std::uint64_t entity = 0;
};

struct ExtractedEnvironment {
    Environment environment;
    bool valid = false;             // false: JAGE's defaults of a new scene
    std::uint64_t entity = 0;       // winning Environment entity id (0 when none)
    std::uint32_t owner_scene = 0;  // winning entity's SceneOwner::scene (0 when unowned)
};

// Deterministic Environment selector (manual 15, "Environment"): highest priority, then active scene, then lowest owner, then lowest entity id.
// `held` and `hidden` (sorted ids a presentation hides) take no part.
[[nodiscard]] ExtractedEnvironment select_environment(ecs::World& world, const std::unordered_set<std::uint64_t>* held = nullptr, std::span<const std::uint64_t> hidden = {});

// A reflection probe in the world: position and rotation (scale removed), influence box as centre and half size.
// An enabled LOD group: where it is and its levels.
struct ExtractedLodGroup {
    std::uint64_t entity = 0;
    Mat4 world;
    LodGroup group;
    float impostor_height = 0;  // the height below which the group's impostor draws in place of its parts (0: none is bound)
};
struct ExtractedAmbient {
    std::uint64_t entity = 0;
    schema::Vec3 center{}, extents{};
    schema::Quat to_local{};
    std::int32_t priority = 0;
    float blend_distance = 0;
    float sh[7][4]{};
};

struct ExtractedReflectionProbe {
    ReflectionProbe probe;
    std::uint64_t entity = 0;
    schema::Vec3 position{};
    schema::Quat rotation{};
    schema::Vec3 center{};   // world: position + rotation * box_offset
    schema::Vec3 extents{};  // box_size / 2
};

// A Planar Reflection Probe in the world.
struct ExtractedPlanarProbe {
    PlanarReflectionProbe probe;
    std::uint64_t entity = 0;
    schema::Vec3 position{};
    schema::Quat rotation{};
};

// A Decal Projector in the world: the component and its entity's world matrix, scale included.
struct ExtractedDecal {
    DecalProjector projector;
    std::uint64_t entity = 0;
    Mat4 world;
};

// lookups: waiting rows whose previous instances were looked up; cache_indexes: indexes built over the whole old cache for them
struct ExtractStats { std::uint32_t chunks = 0, rebuilt_chunks = 0, instances = 0, lights = 0, withheld = 0, kept = 0, lookups = 0, cache_indexes = 0; };

// The renderer's word on the asset ids a MeshRenderer names while they bind off the frame (manual 15, "Assets code names").
class AssetGate {
public:
    // the row the next `settled` calls are of: where it stands (nullptr: not known) and whether it is drawn
    virtual void row(const Mat4* /*world*/, bool /*shown*/) {}
    // true: the id draws as it is (0, script-local, bound in the table its slot reads, or its read ended); false: it is awaited
    virtual bool settled(std::uint64_t id, bool mesh) = 0;
    // the same for the skin of a mesh a SkinnedMesh draws
    virtual bool skin_settled(std::uint64_t mesh) { (void)mesh; return true; }
    // a kept row's previous key is still bound
    [[nodiscard]] virtual bool still_bound(std::uint64_t id, bool mesh) const = 0;
protected:
    AssetGate() = default;
    ~AssetGate() = default;
    AssetGate(const AssetGate&) = default;
    AssetGate& operator=(const AssetGate&) = default;
};

class Extractor;
namespace detail {
struct InstanceChunk {
    std::uint64_t world = 0;
    std::vector<ExtractedInstance> instances;
    std::vector<ExtractedLodGroup> groups;
    bool changed = true;
    std::uint64_t version = 0;  // of its last put
    static void put(Extractor& target, std::uint64_t key, InstanceChunk chunk);
    static void erase(Extractor& target, std::uint64_t key);
};
}

class Extractor {
public:
    // Fills the arrays; returns the stats. `force` rebuilds every chunk (tests, world swaps).
    ExtractStats extract(ecs::World& world, std::vector<ExtractedInstance>& instances, std::vector<ExtractedLight>& lights, ExtractedCamera& camera, bool force = false);
    ExtractedEnvironment environment;  // the scene's environment of the last extract
    std::vector<ExtractedAmbient> ambient;  // renderer values by entity, then boxes in priority order
    void clear_ambient() noexcept { ambient.clear(); ambient_overrides_ = 0; }
    [[nodiscard]] std::uint32_t ambient_at(std::uint64_t entity, schema::Vec3 center) const noexcept;
    std::vector<ExtractedReflectionProbe> reflection_probes;  // enabled probes of the last extract, by entity id
    std::vector<ExtractedPlanarProbe> planar_probes;  // enabled planar probes of the last extract, by entity id
    std::vector<ExtractedDecal> decals;  // enabled decal projectors of the last extract, by entity id
    struct WaitingLevel {
        std::uint64_t group, entity;
        std::uint32_t level;
        bool operator==(const WaitingLevel&) const = default;
    };
    std::vector<WaitingLevel> waiting_levels;
    std::vector<ExtractedLodGroup> lod_groups;  // enabled LOD groups of the last extract, kept while no group chunk changed
    std::vector<ExtractedCamera> cameras;  // enabled cameras of the last extract in render order (cameras_in_render_order)
    std::vector<ShortRenderer> short_renderers;  // renderers first seen with a primitive drawing nothing in the last extract
    std::vector<DefaultMaterialMesh> default_material_meshes;  // meshes first seen drawing with the default material in the last extract
    // A mesh whose maker means the default material: it is not listed there.
    void set_bare_mesh(std::uint64_t mesh, bool bare) { if (bare) bare_meshes_.insert(mesh); else bare_meshes_.erase(mesh); }
    std::vector<SpriteExtract> sprites;  // the sprite rows of the last extract, which ExtractedInstance::sprite_entry indexes
    std::uint32_t sprite_first = 0, sprite_rows_extracted = 0;  // the sprite rows' range of the last extract's instances
    std::vector<ecs::Entity> mesh_and_sprite;  // entities first seen with both a MeshRenderer and a SpriteRenderer (the mesh draws)
    std::vector<ecs::Entity> sprite_overrides;  // sprite entities first seen with a MaterialOverride, which a sprite ignores
    std::vector<ecs::Entity> mask_beside_renderer;  // entities first seen with a SpriteMask and a SpriteRenderer or MeshRenderer (the mask masks nothing)
    std::vector<std::uint64_t> unbound_sprites; // the sprite ids withheld rows name, every frame they wait (the gate's kSpriteSlot)

    // The enabled sorting groups by entity id; sorting_group_of maps every entity under one (itself included) to it, 1-based.
    std::vector<ExtractedSortingGroup> sorting_groups;
    [[nodiscard]] std::uint32_t sorting_group_of(std::uint64_t entity) const noexcept {
        const auto it = group_members_.find(entity);
        return it == group_members_.end() ? 0u : it->second;
    }
    [[nodiscard]] std::uint64_t sorting_group_rebuilds() const noexcept { return group_rebuilds_; }
    // Per chunk of the last extract its range of `instances` and whether it was rebuilt; a kept chunk's instances are the last extract's.
    struct Span { std::uint64_t serial = 0; std::uint32_t first = 0, count = 0; bool rebuilt = true; };
    std::vector<Span> spans;
    std::vector<std::uint32_t> fade_indices;  // MeshRenderer instances with CameraFade, including all material slots
    // A mesh's primitive count by MeshRenderer::mesh (absent: one); a new `version` rebuilds every chunk.
    void set_mesh_parts(const std::unordered_map<std::uint64_t, std::uint32_t>* parts, std::uint64_t version) noexcept { parts_ = parts; parts_version_ = version; }
    // The bound sprites, the quad (Simple) and the 4 x 4 grid (Sliced, Tiled) and the material a SpriteRenderer draws with; a new
    // `version` rebuilds the sprite chunks.
    void set_sprite_bindings(const SpriteBindings* bindings, std::uint64_t version, std::uint64_t quad_mesh, std::uint64_t grid_mesh, std::uint64_t default_material, std::uint64_t mask_material) noexcept {
        sprite_bindings_ = bindings; sprite_version_ = version; sprite_quad_ = quad_mesh; sprite_grid_ = grid_mesh; sprite_material_ = default_material; mask_material_ = mask_material;
    }
    // The impostors a LOD group with an Impostor may draw with (nullptr: none) and the shared quad; a new `version` asks every group again.
    void set_impostors(const ImpostorSpheres* spheres, std::uint64_t version, std::uint64_t quad_mesh) noexcept {
        if (spheres == impostor_spheres_ && version == impostor_serial_) return;
        impostor_spheres_ = spheres; impostor_serial_ = version; impostor_quad_ = quad_mesh;
        ++impostor_version_;
    }
    [[nodiscard]] bool impostor_stands(std::uint64_t group) const noexcept { return !impostor_heights_.empty() && impostor_heights_.contains(group); }  // in the last extract
    [[nodiscard]] std::uint64_t impostor_groups_version() const noexcept { return impostor_groups_version_; }  // moves with the set of those groups and their heights
    // The sorting layers whose ranks the sprite words hold; the renderer moves the sprite version when they change.
    void set_sorting_layers(const SpriteSettings* settings) noexcept { sorting_ = settings; }
    // Entities held back from drawing while their prefab's visual assets commit (skipped across every pass).
    void set_held_entities(const std::unordered_set<std::uint64_t>* held, std::uint64_t version) noexcept {
        held_ = held;
        if (held_revision_ != version) { held_revision_ = version; ++hold_version_; }
    }
    // Single parts held back while the rest of their entity draws (Renderer::hold_parts), sorted; the version above moves with them.
    void set_held_parts(std::span<const HeldPart> sorted) noexcept { held_parts_ = sorted; }
    void set_presented_hidden(std::span<const std::uint64_t> sorted_ids);
    // The frame's presented worlds, read by lights, reflection probes and decals in the next extract; nullptr: their LocalToWorld.
    void set_presented_worlds(const std::unordered_map<std::uint64_t, Mat4>* worlds) noexcept { presented_worlds_ = worlds; }
    [[nodiscard]] bool presented_hidden(std::uint64_t id) const noexcept;
    // Unsettled rows wait (manual 15, "Assets code names"): withheld when never drawn, else kept with their previous assets.
    // `version` moves with every binding and every end of a read; nullptr: every row draws as it is.
    void set_asset_gate(AssetGate* gate, std::uint64_t version) noexcept;
    void clear() { clear_ambient(); cache_.clear(); mesh_chunks_.clear(); group_members_.clear(); sorting_groups.clear(); group_signature_ = 0; group_moved_.clear(); group_moved_any_ = false; world_id_ = 0; group_chunks_.clear(); lod_group_changes_.clear(); lod_groups_whole_ = true; ++lod_groups_version_; lod_groups.clear(); waiting_levels.clear(); world_changed_ = false; transforms_.reset(); group_parts_.clear(); touched_groups_.clear(); impostor_heights_.clear(); ++impostor_groups_version_; warned_.clear(); warned_meshes_.clear(); warned_both_.clear(); warned_masks_.clear(); }
    // The cache is keyed by ChunkView::chunk_serial and dropped when world.id() differs from the last extract's.
    [[nodiscard]] std::uint64_t world_id() const noexcept { return world_id_; }
    // True when the last extract saw a different world than the one before (the first included).
    [[nodiscard]] bool world_changed() const noexcept { return world_changed_; }
    [[nodiscard]] std::uint64_t cache_bytes() const noexcept;  // the heap of the chunks' kept rows
    [[nodiscard]] std::size_t cached_chunks() const noexcept { return cache_.size(); }
    // Moves whenever `lod_groups` changed; the worlds in it are never moved to the render origin. The last change made the ranges
    // `lod_group_changes` names; the others hold what they held, at other places when groups came or left (`lod_groups_whole`).
    [[nodiscard]] std::uint64_t lod_groups_version() const noexcept { return lod_groups_version_; }
    [[nodiscard]] bool lod_groups_whole() const noexcept { return lod_groups_whole_; }
    [[nodiscard]] std::span<const std::array<std::uint32_t, 2>> lod_group_changes() const noexcept JAGE_LIFETIMEBOUND { return lod_group_changes_; }
    // The transform system's work in the last extract.
    [[nodiscard]] const scene::TransformStats& transform_stats() const noexcept JAGE_LIFETIMEBOUND { return transform_stats_; }
    // The world matrix composed on demand through the Parent chain (scene::world_matrix), for tools between frames.
    [[nodiscard]] static Mat4 world_matrix(const ecs::World& world, ecs::Entity e) { return scene::world_matrix(world, e); }
private:
    // A renderer of a LOD group as the group's impostor counts it; hash 0: it does not stand below its group.
    struct GroupPart {
        std::uint64_t group = 0, hash = 0;
        std::uint32_t level = 0, layers = 1;
        ShadowCastingMode casts = ShadowCastingMode::On;
        WeatherCover cover = WeatherCover::Auto;
        bool receives = true, is_static = false;
        bool operator==(const GroupPart&) const = default;
    };
    struct ChunkCache {
        std::uint64_t local_to_world_version = 0, renderer_version = 0, enabled_version = 0, impostor_version = 0, override_version = 0, member_version = 0, user_version = 0, skin_version = 0, stable_version = 0;
        std::uint32_t rows = 0;
        bool part_gone = false;  // a renderer's first part is held, so its others name its mesh
        std::uint64_t parts_version = 0, hold_version = 0, gate_version = 0, sprite_version = 0;
        std::vector<ExtractedInstance> instances;
        std::vector<SpriteExtract> sprites;  // a sprite chunk's rows; sprite_entry counts within it until the frame's copy
        std::vector<WaitingLevel> waiting_levels;
        std::vector<std::uint64_t> withheld, kept;  // sorted entity ids: rows the gate has not settled
        std::vector<std::uint64_t> unbound;         // sorted sprite ids of a sprite chunk's withheld rows
        bool parts_changed = false;
        bool waits = false;                         // a sprite's material was still read: built again with the gate's next version
        std::vector<GroupPart> group_parts;         // of a chunk of LOD members, once a group's impostor asks for them
        bool parts_read = false;
        std::vector<std::pair<std::uint64_t, float>> heights;  // a chunk of groups: the ones with a bound impostor and its height
        std::uint64_t group_version = 0, impostor_serial = 0, heights_version = 0;
    };
    // An entity's instances in one chunk entry: its first and count.
    struct Rows { std::uint64_t entity = 0; std::uint32_t first = 0, count = 0; const ChunkCache* chunk = nullptr; };
    static void index_rows(const ChunkCache& c, std::vector<Rows>& out);
    void read_group_parts(ecs::World& world, ecs::ChunkView& v, std::vector<GroupPart>& out) const;
    void keep_group_parts(std::uint64_t serial, std::vector<GroupPart>& had, std::vector<GroupPart>&& now);
    void extract_group_impostors(ecs::World& world, std::vector<ExtractedInstance>& instances, std::map<std::uint64_t, ChunkCache>& next, ExtractStats& stats, bool force);
    const ImpostorSpheres* impostor_spheres_ = nullptr;
    std::uint64_t impostor_serial_ = 0, impostor_version_ = 0, impostor_quad_ = 0, heights_serial_ = 0, impostor_groups_version_ = 0;
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint64_t, GroupPart>>> group_parts_;  // by group: its parts with their chunk
    std::unordered_set<std::uint64_t> touched_groups_;                                                 // whose parts changed in this extract
    friend class Renderer;
    std::unordered_map<std::uint64_t, float> impostor_heights_;                                        // by group with a bound impostor
    AssetGate* gate_ = nullptr;
    std::uint64_t gate_version_ = 0;
    std::map<std::uint64_t, ChunkCache> cache_;  // key: ChunkView::chunk_serial
    const std::unordered_map<std::uint64_t, std::uint32_t>* parts_ = nullptr;
    std::uint64_t parts_version_ = 0;
    std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>> mesh_chunks_;
    void mesh_parts_changed(std::uint64_t mesh);
    void forget_meshes(std::uint64_t serial, const ChunkCache& chunk);
    const std::unordered_set<std::uint64_t>* held_ = nullptr;
    std::span<const HeldPart> held_parts_;
    std::vector<std::uint64_t> part_groups_;  // the LOD groups with a member of these, sorted: no impostor stands for one
    const SpriteBindings* sprite_bindings_ = nullptr;
    std::uint64_t sprite_version_ = 0, sprite_quad_ = 0, sprite_grid_ = 0, sprite_material_ = 0, mask_material_ = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> group_members_;
    std::uint64_t group_signature_ = 0, group_rebuilds_ = 0;
    std::vector<std::uint8_t> group_moved_;  // by entity index: its group changed in this extract
    bool group_moved_any_ = false;
    void update_sorting_groups(ecs::World& world);
    [[nodiscard]] bool group_moved_in(ecs::ChunkView& v) const noexcept {
        if (!group_moved_any_) return false;
        for (const ecs::Entity e : v.entities()) if (e.index < group_moved_.size() && group_moved_[e.index] != 0) return true;
        return false;
    }
    const SpriteSettings* sorting_ = nullptr;
    std::unordered_set<std::uint64_t> warned_both_;  // entities of this world reported in mesh_and_sprite or sprite_overrides
    std::unordered_set<std::uint64_t> warned_masks_;  // entities of this world reported in mask_beside_renderer
    std::uint64_t hold_version_ = 0, held_revision_ = 0;
    std::vector<std::uint64_t> presented_hidden_;
    const std::unordered_map<std::uint64_t, Mat4>* presented_worlds_ = nullptr;
    [[nodiscard]] Mat4 drawn_world(const ecs::World& world, ecs::Entity e) const;
    [[nodiscard]] bool hidden(std::uint64_t id) const noexcept;
    std::unordered_set<std::uint64_t> warned_;  // entities of this world reported in short_renderers
    std::unordered_set<std::uint64_t> warned_meshes_;  // meshes of this world reported in default_material_meshes
    std::unordered_set<std::uint64_t> bare_meshes_;
    scene::TransformSystem transforms_;
    scene::TransformStats transform_stats_;
    std::optional<ecs::Query> ambient_renderers_, ambient_volumes_;
    std::size_t ambient_overrides_ = 0;
    void extract_ambient(ecs::World& world);
    std::uint64_t world_id_ = 0;
    struct GroupChunk { std::uint64_t serial = 0, enabled_version = 0, group_version = 0, world_version = 0, heights_version = 0; std::uint32_t rows = 0, first = 0, enabled = 0; bool composed = false; };
    friend struct detail::InstanceChunk;
    std::map<std::uint64_t,detail::InstanceChunk> derived_;
    std::uint64_t derived_serial_ = 0;
    std::vector<GroupChunk> group_chunks_;  // the LOD group chunks of the last extract and their ranges of `lod_groups`
    std::vector<ExtractedLodGroup> lod_groups_were_;
    std::vector<std::array<std::uint32_t, 2>> lod_group_changes_;  // first and count
    std::uint64_t lod_groups_version_ = 0;
    bool lod_groups_whole_ = true;
    bool world_changed_ = false;
};

}  // namespace jage::renderer
