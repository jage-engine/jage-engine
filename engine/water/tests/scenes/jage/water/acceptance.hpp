#pragma once
#include "jage/water/water.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::water {

// Drift debris (manual 37, "Buoyancy cost"): `bodies` crates of 1, 4 or 6 points over a 1 km route on a Swell sea (seed 2026, a Custom
// 6 m/s), `steps` steps at `base_hz` on the job system as started; afloat, on a dock 5 m up, dropped or on a lake 5 m over the sea.
enum class DebrisPlace : std::uint8_t { Sea = 0, Dock = 1, Drop = 2, Lake = 3 };
struct DebrisReport {
    std::uint64_t hash = 0;            // physics state hash after the last step
    std::uint32_t steps = 0, bodies = 0, points = 0, afloat = 0, workers = 0;  // afloat: the crate's uppermost face over the water there
    double buoyancy_us = 0, time_terms_us = 0, points_us = 0, forces_us = 0;  // mean wall time a step: the system and its parts
    double median_us = 0;              // the median of the means of the run's blocks of 60 steps
    std::uint64_t sampled = 0, dry = 0;  // points through the sampler and short-pathed over the run (its first step makes the bodies)
    float crest = 0;                   // crest_bound of the sea
};
[[nodiscard]] DebrisReport run_debris(std::uint32_t bodies, std::uint32_t points, std::uint32_t steps, std::uint32_t base_hz = 60, DebrisPlace place = DebrisPlace::Sea);

// The open-sea scene (manual 37, "The open-sea scene"; the river-map game's first playable shape): a boat on Buoyant points over the ocean
// drives around a graybox tower to a dock carved from a CsgBody, in a given weather.
struct OpenSeaReport {
    std::uint64_t hash = 0;            // physics state hash after the last step
    std::uint32_t steps = 0;
    Vec3 boat{};
    float max_roll = 0, max_pitch = 0; // degrees after settling
    float turn_roll = 0, wave_roll = 0; // the largest roll while the pilot turns the hull to a waypoint over 10 degrees off, and on its course
    float mean_freeboard = 0;          // m of the hull's deck above the water, mean over the run
    bool boat_hit_dock = false, afloat = true;
    float significant_wave_height = 0;
    double step_us = 0, buoyancy_us = 0;  // mean wall time of a step and of the buoyancy system in it
};
[[nodiscard]] OpenSeaReport run_open_sea(std::uint32_t steps, std::uint32_t weather_preset, std::uint32_t base_hz = 30);
// Builds the scene's entities into a world (the render captures use it): returns the boat.
ecs::Entity build_open_sea(ecs::World& world, std::uint32_t weather_preset);
// What runs after a scene's last step while its simulation is alive (the CSG results and the colliders belong to it): captures.
using AfterRun = std::function<void(ecs::World&)>;
// Builds the scene into `world` and runs it `steps` steps with its pilot: the boat where the simulation put it (physics::release after).
ecs::Entity simulate_open_sea(ecs::World& world, std::uint32_t weather_preset, std::uint32_t steps, std::uint32_t base_hz = 30, const AfterRun& then = {});

// The slice's highest sea state (manual 37, "The slice's highest sea"): its map edge's sea as the world's weather, a Swell sea
// (seed 2026) following a Custom 14 m/s wind from 40 degrees; returns the Ocean entity.
ecs::Entity highest_sea(ecs::World& world);
// The open-sea boat at that sea with a character on its deck, `steps` at `base_hz`: still with its motor idle, or driven at 3 m/s
// through a 90 degree turn. The character's height is over the deck under it in the boat's space at each motor step.
struct DeckReport {
    std::uint64_t hash = 0;            // the physics state hash and the character's pose and motor after the last step
    std::uint32_t steps = 0, workers = 0;
    bool afloat = false, finite = true, on_deck = true;  // the deck over the water at the end; no NaN in either body; carried throughout
    float max_roll = 0;                // degrees, after the first 3 s
    float rest_height = 0;             // m above the deck when settled (the motor's skin)
    float height_low = 0, height_high = 0;  // the least and most height above the deck after settling
    float max_penetration = 0;         // m the capsule's lowest point went below the deck
    float speed = 0, heading_change = 0;  // driven: the mean speed over the last 10 s, the heading turned in degrees
    float significant_wave_height = 0, peak_period = 0;  // the sampled sea's Hs (m) and the spectrum's peak period (s)
};
[[nodiscard]] DeckReport run_deck(std::uint32_t steps, bool drive, std::uint32_t base_hz = 60);

// The row's acceptance scenes (manual 37, "Acceptance scenes"): the open sea, crates carried down the canal city's canal past a plaza
// pool in the rain, and a boat beaching on the coast (a terrain tile as a static heightfield) as the weather turns from overcast to rain.
enum class AcceptanceScene : std::uint8_t { OpenSea = 0, CanalCity = 1, Coast = 2 };
struct SceneReport {
    std::uint64_t hash = 0;            // physics state hash after the last step
    std::uint32_t steps = 0, buoyant = 0, afloat = 0;  // the floating bodies and those still afloat at the end
    float travelled = 0;               // m: canal city the lead crate downstream along the canal, coast the boat towards the beach
    bool reached = false;              // open sea: the dock; canal city: the ball floats in the pool; coast: the boat lies aground, not under it
    float ground = 0;                  // coast: the ground's height under the boat
    Vec3 subject{};                    // coast: the boat
    float rain = 0, significant_wave_height = 0;
    double step_us = 0, buoyancy_us = 0;
};
// The coast's ground: 257 x 257 heights at 2 m, rows along +z (the rows reversed into JAGE's right-handed frame), centred
// on the origin, in the tile's own metres (sea level 48.83 m).
struct CoastGround { std::uint32_t samples = 0; float spacing = 2; std::vector<float> heights; };
[[nodiscard]] std::string coast_path();  // coast.png by data_path
[[nodiscard]] bool load_coast(CoastGround& out, std::string& error);
[[nodiscard]] std::string data_path(std::string_view name);
// The canal city without its weather, sky and floating bodies: the canal, the CSG slab with the canal and pool carved, the pool, the towers.
void build_canal_city(ecs::World& world);
// Builds a scene into `world` and runs it `steps` steps with its pilot: the subject (boat or lead crate) where the simulation put it.
ecs::Entity simulate_scene(ecs::World& world, AcceptanceScene scene, std::uint32_t steps, std::uint32_t base_hz = 30, const CoastGround* ground = nullptr, const AfterRun& then = {});
[[nodiscard]] SceneReport run_scene(AcceptanceScene scene, std::uint32_t steps, std::uint32_t base_hz = 30);

}  // namespace jage::water
JAGE_FP_STRICT_END
