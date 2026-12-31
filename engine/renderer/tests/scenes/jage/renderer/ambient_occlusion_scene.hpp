#pragma once
#include "jage/renderer/ambient_occlusion.hpp"

namespace jage::renderer {

// The acceptance scenes (manual 15, "Ambient occlusion scenes"): what the CPU reference traces is what the renderer draws.
enum class AoSceneKind : std::uint8_t { Room, Corner, Contact, Foliage, Ledge, Thin };
[[nodiscard]] bool parse_ao_scene_kind(std::string_view name, AoSceneKind& out) noexcept;
[[nodiscard]] std::string_view ao_scene_kind_name(AoSceneKind kind) noexcept;
struct AoShape {
    Mat4 world;              // a unit cube, or a leaf card: a 2 m plane in its xz with uv 0..4 along x and z
    bool card = false;
    std::uint32_t id = 0;    // the scene's shape index plus one (0: the sky)
    std::string_view subject{};  // Thin: the object whose halo we measure
    std::uint32_t receiver = 0;  // its wall or ground, 0 for leaves against the sky
};
struct AoScene {
    AoSceneKind kind = AoSceneKind::Room;
    ecs::Entity camera, environment, sun;  // the sun in Contact and Foliage
    std::vector<AoShape> shapes;
    std::uint32_t foreground = 0, background = 0;  // the halo check's shapes in Contact: a post in front of a wall
    schema::Vec3 eye{};
    float pitch = 0, yaw = 0;  // the camera's start pose in degrees
};
[[nodiscard]] bool build_ao_scene(Renderer& renderer, ecs::World& world, AoSceneKind kind, AoScene& out, std::string& error);
// The camera turns 0.1 degrees per frame and, except in Thin, moves 2 cm.
void place_ao_camera(ecs::World& world, const AoScene& scene, std::uint32_t frame);
// Whether a leaf card is opaque at its texture coordinate (the alpha of the scene's leaf texture over 0.5).
[[nodiscard]] bool ao_leaf_opaque(double u, double v) noexcept;
// A pixel's cosine-weighted visibility over the hemisphere: rays of `radius` against the shapes, each hit weighted by the falloff.
struct AoReference {
    std::uint32_t width = 0, height = 0;
    std::vector<float> visibility;     // 1 where nothing is hit (the sky)
    std::vector<std::uint32_t> shape;  // the shape a pixel sees, 0 the sky
    std::vector<schema::Vec3> normal;  // the face it sees
    std::vector<std::uint32_t> footprint;  // Thin: first shape along the visible surface's normal
};
[[nodiscard]] AoReference ao_reference(const AoScene& scene, const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const AmbientOcclusionSettings& settings,
                                       std::uint32_t rays, std::uint32_t stride);

struct AoThinRegion {
    std::string_view subject, region;
    std::uint32_t frame = 0, peak_x = 0, peak_y = 0;
    std::size_t pixels = 0;
    double mean = 0, peak = 0;  // reference minus drawn visibility
};

// The scene's still frame converged against the reference, the halos and the change along the slow path.
struct AoMeasure {
    double mae = 0;  // over pixels whose neighbours see the same shape
    double mae_without = 0;  // the same with a visibility of 1 everywhere
    double mae_occluded = 0, mae_occluded_without = 0, bias_occluded = 0;  // over the pixels the reference occludes by more than 0.1
    std::size_t occluded = 0;
    AmbientOcclusionForm form = AmbientOcclusionForm::Off;  // the form the still frame drew
    std::size_t compared = 0;
    double halo = 0, halo_reference = 0;  // the wall's darkening beyond the reference beside the post, and away from it
    std::size_t halo_pixels = 0;
    std::vector<AoThinRegion> thin;
    double frame_change_mean = 0, frame_change_p95 = 0;
    std::size_t open = 0, dashes = 0, dashes_moving = 0;  // stride 1: pixels of open faces, those the still frame and the path's last frame darken by over 0.1
};
// `buffer` returns the still frame's AO buffer (debug view 9, RGBA floats); `frames` 0 skips the path.
[[nodiscard]] bool measure_ao_scene(Renderer& renderer, ecs::World& world, const AoScene& scene, AmbientOcclusionFeature& feature, const RenderSettings& settings, std::uint32_t rays, std::uint32_t stride,
                                    std::uint32_t frames, AoMeasure& out, std::vector<float>& buffer, std::string& error);

}  // namespace jage::renderer
