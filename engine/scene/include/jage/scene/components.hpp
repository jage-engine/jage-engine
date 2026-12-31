#pragma once
#include <cstdint>

#include "jage/core/rng.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Built-in scene components; every entity that exists in space carries a Transform.
namespace jage::scene {

// Local position, rotation and scale relative to the parent; Unity's LocalTransform with a per-axis scale.
struct Transform {
    schema::Vec3 position{};
    schema::Quat rotation{};
    schema::Vec3 scale{1, 1, 1};
    [[nodiscard]] static constexpr Transform identity() noexcept { return Transform{}; }
    [[nodiscard]] static constexpr Transform from_position(schema::Vec3 p) noexcept { return Transform{p, {}, {1, 1, 1}}; }
    [[nodiscard]] static constexpr Transform from_position(float x, float y, float z) noexcept { return from_position(schema::Vec3{x, y, z}); }
    [[nodiscard]] static constexpr Transform from_rotation(schema::Quat r) noexcept { return Transform{{}, r, {1, 1, 1}}; }
    [[nodiscard]] static constexpr Transform from_scale(float s) noexcept { return Transform{{}, {}, {s, s, s}}; }
    [[nodiscard]] static constexpr Transform from_position_rotation(schema::Vec3 p, schema::Quat r) noexcept { return Transform{p, r, {1, 1, 1}}; }
    [[nodiscard]] static constexpr Transform from_position_rotation_scale(schema::Vec3 p, schema::Quat r, float s) noexcept { return Transform{p, r, {s, s, s}}; }
};

// Optional local 3x4 column-major affine matrix (m[col * 3 + row]: X, Y, Z basis axes, then translation); authoritative over Transform when present.
struct AffineTransform {
    double matrix[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    [[nodiscard]] static constexpr AffineTransform identity() noexcept { return AffineTransform{}; }
};

// Coordinate space of a world (manual 18, manual 27): Local uses float Transform, Flat uses double metres in engine axes, Geodetic uses WGS84 ECEF.
enum class WorldSpace : std::uint8_t { Local = 0, Flat = 1, Geodetic = 2 };

[[nodiscard]] constexpr std::string_view world_space_name(WorldSpace s) noexcept {
    switch (s) {
        case WorldSpace::Flat: return "flat";
        case WorldSpace::Geodetic: return "geodetic";
        case WorldSpace::Local: break;
    }
    return "local";
}

[[nodiscard]] constexpr bool parse_world_space(std::string_view text, WorldSpace& out) noexcept {
    if (text == "local" || text == "Local") { out = WorldSpace::Local; return true; }
    if (text == "flat" || text == "Flat") { out = WorldSpace::Flat; return true; }
    if (text == "geodetic" || text == "Geodetic") { out = WorldSpace::Geodetic; return true; }
    return false;
}

// World position in double metres and orientation in double (ECEF + level frame in Geodetic, engine axes in Flat); root entities only.
struct WorldPosition {
    schema::Vec3d ecef{0.0, 0.0, 0.0};
    schema::Quatd rotation{};
};

// Runtime singleton declaring the coordinate space of a world (server and client alike, without requiring a SceneOrigin).
struct WorldSpaceConfig {
    WorldSpace space = WorldSpace::Local;
};

// The floating origin every root Transform is relative to (manual 18, "Positions kept across steps"); a world without one has none.
struct SceneOrigin {
    schema::Vec3d ecef{};
    schema::Vec3d frame_ecef{};
    std::uint64_t moves = 0;
    WorldSpace space = WorldSpace::Geodetic;
};

struct Enabled { bool value = true; };  // the hierarchy's eye: saved, not a play-mode flag

struct SceneOwner { std::uint32_t scene = 0; };  // handle of the loaded scene that owns the entity (SceneManager), 0 for none
// SceneOwner values from kChunkOwnerBase up name a streamed chunk (manual 41), the SceneManager's handles stay below it.
inline constexpr std::uint32_t kChunkOwnerBase = 0x80000000u;
[[nodiscard]] constexpr std::uint32_t chunk_owner(std::uint32_t chunk) noexcept { return kChunkOwnerBase | chunk; }

struct PrefabTemplate {};  // an entity of a prefab loaded as a template: disabled, left out of its instances (ecs prefab marker)
struct PrefabTemplateHidden {};  // a template entity its document hides: its instances start disabled (ecs prefab marker)

// A name code gave an entity at run time (GameObject.name); entities from scene documents answer their document name through the scene flow.
struct EntityName { schema::StringId name{}; };

// A point of a scene tool's stroke (manual 14, "Scene tools"), in its object's space; the points of a stroke follow each other.
struct SceneToolPoint {
    schema::Vec3 position{}, normal{0, 1, 0};
    float radius = 0.5f;
    float density = 1;
    std::uint32_t stroke = 0;
    bool erase = false;  // of an eraser stroke
};
// What a scene tool of the project made its object's children from; the editor alone reads it.
struct SceneToolRecipe {
    schema::StringId tool{};
    std::uint32_t version = 0;  // the tool's when it made them
    std::uint32_t seed = 0;
    std::uint64_t made = 0;     // the hash of the points, the seed and the settings they were made from
    std::uint64_t owner = 0;    // the object its mesh file is for: a copy gets a file of its own once it changes
    schema::Buffer<SceneToolPoint, 2> points;
};

// What the object brush painted in one chunk with one set (manual 14, "Paint Objects"): the strokes, for painting them again; the painted
// objects are the children, each with a PaintedBy. The editor alone reads both.
struct PaintedStroke {
    std::uint32_t mode = 0;             // 0 paints, 1 erases, 2 thins out, 3 replaces
    float density = 0.6f, soft = 0.5f;  // the share of the places that is taken, the share of the brush that fades out
    schema::StringId only{};            // the one entry of the set it was for; empty: all
    bool terrain = true, objects = true;  // what it painted on
    std::uint32_t layers = ~0u;         // of the objects: their render layers
    std::uint32_t points = 0;           // how many of the object's points are its, after those of the strokes before it
    bool goes_on = false;               // the rest of the last stroke of the set's object before this one
};
struct PaintedSpot {                    // in the world: what stood there was taken away by hand
    float x = 0, z = 0, radius = 1;
    std::uint32_t kind = 0;             // its own keeps the radius away: 0 trees, 1 rocks, 2 bushes, 3 undergrowth
};
struct PaintedObjects {
    schema::StringId set{};             // assets/paint/<set>.paint.json
    std::uint32_t seed = 1;
    float density = 1;                  // times the strokes'
    schema::Vec3 origin{};              // where the object stood when it was made: one moved since is not painted again
    schema::Buffer<PaintedStroke, 1> strokes;
    schema::Buffer<float, 1> points;    // nine for each: x, y, z, the ground's normal, the radius, how far above it the ground is looked for, 1 when the stroke went there from the point before
    schema::Buffer<PaintedSpot, 1> kept_free;
};
struct PaintedBy {
    schema::StringId entry{};           // of the set
    std::uint64_t place = 0;            // the place of the set's pattern it stands on
    std::uint32_t seed = 1;             // of that pattern
    float spacing = 0;                  // of that pattern, in metres
    std::uint64_t made = 0;             // a hash of what the brush made: anything else is a change by hand
};

// Position of one deterministic random stream (core::Rng); world snapshots save and restore it.
struct RngStream {
    std::uint64_t seed = 0;
    std::uint64_t subsystem = 0;
    std::uint64_t entity = 0;
    std::uint64_t index = 0;
    std::uint64_t block = 0;
    std::uint32_t position = 0;
};
[[nodiscard]] inline core::RngState to_rng_state(const RngStream& s) noexcept { return {s.seed, s.subsystem, s.entity, s.index, s.block, s.position}; }
[[nodiscard]] inline RngStream from_rng_state(const core::RngState& s) noexcept { return {s.key0, s.key1, s.entity, s.index, s.block, s.position}; }

// Active scene handle id (SceneOwner::scene) of an ecs::World (SceneManager::make_active), 0 when none.
void set_active_scene_id(std::uint64_t world_id, std::uint32_t scene_id) noexcept;
[[nodiscard]] std::uint32_t active_scene_id(std::uint64_t world_id) noexcept;

void link_builtin_components() noexcept;  // keeps the registrations in static-library links

}  // namespace jage::scene

template <> struct jage::schema::EnumTraits<jage::scene::WorldSpace> {
    static constexpr std::string_view name = "WorldSpace";
    static inline const ::jage::schema::EnumEntry entries[] = {{"Local", 0}, {"Flat", 1}, {"Geodetic", 2}};
};
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::Transform, "Transform");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::AffineTransform, "AffineTransform");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::WorldPosition, "WorldPosition");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::WorldSpaceConfig, "WorldSpaceConfig");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::SceneOrigin, "SceneOrigin");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::Enabled, "Enabled");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::SceneOwner, "SceneOwner");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PrefabTemplate, "PrefabTemplate");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PrefabTemplateHidden, "PrefabTemplateHidden");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::EntityName, "EntityName");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::SceneToolPoint, "SceneToolPoint");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::SceneToolRecipe, "SceneToolRecipe");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PaintedStroke, "PaintedStroke");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PaintedSpot, "PaintedSpot");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PaintedObjects, "PaintedObjects");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::PaintedBy, "PaintedBy");
JAGE_SCHEMA_TRAITS_NAMED(jage::scene::RngStream, "RngStream");

JAGE_FP_STRICT_END
