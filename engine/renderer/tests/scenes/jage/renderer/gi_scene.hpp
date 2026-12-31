#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/schema/types.hpp"

// The scenes of indirect light and their CPU reference (manual 15, "GI scenes and the reference").
namespace jage::renderer {

class Renderer;
class SceneClipmap;
class ClipmapProvider;
struct RenderSettings;

enum class GiSceneKind : std::uint8_t { Bleed, TwoWalls, Box, BoxWhite, Furnace, Emissive, Lamp, Door, Doorway, DoorwayDark, ThinWalls, ThinWallsPanel, Fog, FogOff, Cliff };
[[nodiscard]] bool parse_gi_scene_kind(std::string_view name, GiSceneKind& out) noexcept;
[[nodiscard]] std::string_view gi_scene_kind_name(GiSceneKind kind) noexcept;
[[nodiscard]] std::vector<GiSceneKind> gi_scene_kinds();

// An axis-aligned box of the scene: what the renderer draws as a scaled cube and what the reference traces.
struct GiBox {
    std::array<double, 3> lo{}, hi{};
    std::array<double, 3> albedo{0.5, 0.5, 0.5};  // linear, the material's base colour
    std::array<double, 3> emission{};             // radiance in the shaders' units, the material's emission colour times strength
    bool dynamic = false;                         // a mover or the door: drawn, left out of the reference
};
// A point light of the scene: the renderer's record values (colour times light_shader_intensity, range).
struct GiPointLight {
    std::array<double, 3> position{};
    double range = 10;
    float lumen = 800;
    std::array<float, 3> color{1, 1, 1};
};
// A point the acceptance reads: its position on a surface and the surface's normal.
struct GiPoint {
    std::string name;
    std::array<double, 3> position{}, normal{};
};

// What a scene holds, the same for the renderer and the reference.
struct GiSceneDesc {
    GiSceneKind kind = GiSceneKind::Bleed;
    std::vector<GiBox> boxes;
    bool sun = false;
    float sun_pitch = -50, sun_yaw = 30, sun_lux = 100000;  // the directional light's rotation and illuminance
    std::array<float, 3> sun_color{1, 0.96f, 0.9f};
    std::vector<GiPointLight> lights;
    std::array<double, 3> sky{};  // the sky's radiance, uniform over the sphere (the Flat ambient of its Environment)
    bool fog = false;             // drawn through the Weather's fog medium (the reference has none: it is the irradiance at the surface)
    std::vector<GiPoint> points;
    std::array<float, 3> eye{};
    float pitch = 0, yaw = 0;
    float ev100 = 13;             // the camera's fixed exposure
    std::uint32_t movers = 0;     // dynamic boxes gi_scene_step moves around the room (the full-window runs)
};
[[nodiscard]] GiSceneDesc gi_scene_desc(GiSceneKind kind);

// The scene in a renderer's world: the boxes as Lit cubes, the sun, the lights, an Environment with the sky's Flat ambient and dynamic
// GI on, a camera at the description's eye.
struct GiScene {
    GiSceneDesc desc;
    std::shared_ptr<ClipmapProvider> terrain;
    ecs::Entity camera, environment, sun, door, emitter;
    std::vector<ecs::Entity> movers, lights;
    std::uint32_t frame = 0;       // the last frame gi_scene_run stepped
    std::uint32_t door_start = 0;  // the frame after which the door turns
};
[[nodiscard]] bool build_gi_scene(Renderer& renderer, ecs::World& world, GiSceneKind kind, GiScene& out, std::string& error);
// The same from a description of the caller's own; its kind names the scene whose special parts it takes.
[[nodiscard]] bool build_gi_scene(Renderer& renderer, ecs::World& world, const GiSceneDesc& desc, GiScene& out, std::string& error);
// Frame `frame` of the scene's motion: the movers on their circles around the room, the door swinging open over 60 frames.
void gi_scene_step(ecs::World& world, const GiScene& scene, std::uint32_t frame);
// Steps and renders `frames` frames. A warm run lets the clipmap catch up and ends once its windows stand and no event set owes rounds.
[[nodiscard]] bool gi_scene_run(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, std::uint32_t frames, bool warm, std::string& error);
// Switches the scene's first point light; false without one.
bool gi_scene_light(ecs::World& world, const GiScene& scene, bool on);
// The cells' indirect irradiance over pi (luma) at surface points, each from the finest level that publishes its cell; -1 where none does.
[[nodiscard]] bool clipmap_cells_at(SceneClipmap& clipmap, std::span<const GiPoint> points, std::vector<double>& luma, std::string& error);
// The cells' response to the event of `lamp` or `door` with the boxes moving (manual 15, "Scene clipmap", the response).
struct GiResponse {
    std::uint32_t warm_frames = 0;
    std::uint32_t active = 0;         // active bricks of the windows
    std::uint32_t set_bricks = 0;     // bricks of the event sets the event marked
    std::uint32_t moving_bricks = 0;  // bricks of the moving boxes' set, the most of the run
    std::uint32_t rounds = 0;         // rounds the event's sets owed
    std::uint32_t event_frames = 0;   // frames until no event set owed a round
    std::uint32_t marks = 0;          // frames of the run in which an event set was marked
    std::uint32_t model_frames = 0;   // clipmap_response_frames of the set at albedo 0.5
    std::uint32_t round_frames = 0;   // the set's rounds times ceil(set / the events' share)
    std::uint32_t most_lit = 0;       // the most bricks a frame lit from the event on
    std::int64_t cpu_ns_median = 0, cpu_ns_worst = 0;  // the clipmap's CPU time of a frame from the event on
    // per point of the scene; arrived is the value as the set's rounds end, one ray set's, and settled the mean of the run's last 30 frames
    std::vector<double> before, arrived, settled;
    std::vector<std::uint32_t> frames;    // per point: frames until the value stays within 10 percent of its step off the arrived value, while the rounds run
};
[[nodiscard]] bool gi_response(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, std::uint32_t frames, GiResponse& out, std::string& error);

[[nodiscard]] bool gi_enable_emitter(Renderer& renderer, ecs::World& world, const GiScene& scene, std::string& error);
struct GiEmitterResponse {
    std::array<double, 2> before{}, settled{}, first_cell{}, last_cell{}, at_bound{};
    std::array<std::uint32_t, 2> frames{};
    std::uint32_t cap = 1;
    double raw_p95 = 0, p95 = 0, shorter_p95 = 0, cell_p95 = 0;
};
[[nodiscard]] bool gi_emitter_response(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, GiEmitterResponse& out, std::string& error);

// The light that reaches a direction of the scene's static boxes: direct sun and lights at each hit, emission, the sky.
struct GiReferenceOptions {
    std::uint32_t paths = 4096;    // cosine-distributed paths from the point
    std::uint32_t bounces = 16;    // hits a path follows at most
    std::uint64_t seed = 0x5d305;
};
// The indirect irradiance over pi at a point (the value the diffuse albedo multiplies; sky and bounce together), traced on the CPU in
// doubles: the same bytes on every run.
[[nodiscard]] std::array<double, 3> gi_reference(const GiSceneDesc& desc, const GiPoint& point, const GiReferenceOptions& options = {});
// The visible static surfaces on a uniform grid of the camera's image.
[[nodiscard]] double gi_reference_mean(const ecs::World& world, const GiScene& scene, std::uint32_t width, std::uint32_t height, std::uint32_t paths);
// The unit direction towards the scene's sun (the directional light's forward reversed, as the extraction computes it).
[[nodiscard]] std::array<double, 3> gi_sun_direction(const GiSceneDesc& desc);
// The distance from a point to the nearest static box's inside, negative inside one (the points' free-space check).
[[nodiscard]] double gi_box_distance(const GiSceneDesc& desc, const std::array<double, 3>& p);

}  // namespace jage::renderer
