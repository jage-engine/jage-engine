#pragma once
#include "jage/assets/skin_fit.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/scene/document.hpp"
#include "jage/renderer/cloth_solver.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/schema/schema.hpp"

namespace jage::renderer {

struct ClothBone {
    std::uint32_t joint = 0;
    schema::Vec3 a{}, b{0, 0.25f, 0};
    float radius = 0.1f;
};

struct ClothTag { static constexpr std::string_view name = "cloth"; };
struct Cloth {
    schema::AssetRef<ClothTag> asset{};
    float wind_scale = 1;
    bool enabled = true;
    bool ground = true;
};

struct ClothAsset {
    std::uint32_t primitive = 0, channel = 0;
    float max_distance = 2, stretch = 0.98f, shear = 0.8f, bend = 0.08f;
    float damping = 3, thickness = 0.006f, gust = 0.2f;
    float weight = 0.8f;  // kilograms a square metre
    float bone_radius = 0.06f;
    float lod_distance = 20, sleep_distance = 50;
    schema::Buffer<float, 8> pins;
    schema::Buffer<ClothBone, 2> capsules;
};

struct PreparedCloth {
    std::uint64_t id = 0, mesh = 0;
    std::string key, path;
    core::ContentHash read_as{};
    ClothAsset settings;
    assets::MeshPrimitive region;
    std::vector<std::string> joints;
    std::vector<int> parents;
    std::vector<schema::StringId> joint_ids;
};
bool cloth_region(assets::Database& db, PreparedCloth& asset, std::string& error);
bool load_cloth(assets::Database& db, const scene::Entity& entity, PreparedCloth& asset, std::string& error);
core::json::Value cloth_json(const PreparedCloth& asset);

// Capsules along each joint's skin, side by side where it is wider than deep; a small joint's skin counts to its parent.
// skin (in model space), parents and inverse_bind go by joint.
std::vector<ClothBone> fit_cloth_capsules(std::vector<std::vector<assets::SkinSpot>> skin, std::span<const int> parents, std::span<const scene::Mat4> inverse_bind);
// Fits asset.settings.capsules to the skinned meshes the cloth hangs on and turns the automatic ones off. bone_frame is the
// SkinnedMesh's. False when the meshes share no joint with the cloth's.
bool fit_cloth(assets::Database& db, std::span<const std::uint64_t> meshes, schema::Quat bone_frame, PreparedCloth& asset, std::string& error);

float pin_weight(const ClothAsset& cloth, const assets::MeshPrimitive& mesh, std::size_t vertex);

// Presentation state belongs to the drawing instance, outside the world.
class ClothSurface {
public:
    bool bind(const assets::MeshPrimitive& mesh, const ClothAsset& cloth);
    // moved takes the last update's mesh space into this one's, for an entity that goes through the world; metres is what one of its units measures.
    bool update(const ClothAsset& cloth, std::span<const scene::Mat4> palette, std::span<const ClothCapsule> capsules,
                schema::Vec3 wind, schema::Vec3 gravity, double time, float distance, unsigned influences = 8, const scene::Mat4& moved = {},
                std::span<const ClothGround> ground = {}, float metres = 1);
    // The box around the vertices as shown, in mesh space.
    std::pair<schema::Vec3, schema::Vec3> box() const noexcept;
    // The surface's rest under blend shapes, one weight per channel in import order; the next update takes it.
    void shape(std::span<const float> weights);
    const assets::MeshPrimitive& mesh() const noexcept { return mesh_; }
    std::uint64_t revision() const noexcept { return revision_; }
    bool sleeping() const noexcept { return sleeping_; }
    void wake() noexcept { sleeping_ = false; calm_ = 0; }
private:
    std::unique_ptr<ClothSolver> body_;
    assets::MeshPrimitive mesh_;
    std::vector<schema::Vec3> base_, rest_, targets_, points_, normals_;
    std::vector<assets::ShapeFrame> shapes_;
    std::vector<std::size_t> shape_ends_;
    std::vector<float> shape_weights_;
    bool shape_changed_ = false;
    std::vector<scene::Mat4> palette_;
    unsigned influences_ = 0;
    std::vector<ClothCapsule> previous_, support_;
    std::uint64_t revision_ = 0;
    double last_ = -1;
    float calm_ = 0;
    bool sleeping_ = false, distant_ = false;
};
}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::ClothAsset, "ClothAsset");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::ClothBone, "ClothBone");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Cloth, "Cloth");
