#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/audio/audio.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/types.hpp"

// The surface table and its events (manual 30, "Surface table and events"): footsteps, landings, impacts and slides pick their
// sounds by the physics material under them, through mix_surface and the play path AudioDirector.PlaySurface runs.
namespace jage::audio {

enum class SurfaceKind : std::uint8_t { FootstepWalk = 0, FootstepRun = 1, Land = 2, Impact = 3, Slide = 4 };
inline constexpr std::uint32_t kSurfaceKinds = 5;
inline constexpr std::uint32_t kMaxContactSurfaces = 4;
inline constexpr std::string_view kSurfaceTableDocument = "assets/audio/main.surfacetable.json";
inline constexpr std::string_view kSurfaceTableFormat = "jage-audio-surfaces";
[[nodiscard]] std::string_view surface_kind_name(SurfaceKind kind) noexcept;  // footstep_walk, footstep_run, land, impact, slide
[[nodiscard]] bool surface_kind_from_name(std::string_view name, SurfaceKind& out) noexcept;

// One moisture stop: a sound group (its asset id as 16 hex digits, a path under assets/, or a group the engine defined) and a gain.
struct SurfaceStop {
    std::string group;
    float gain = 1;
};
struct SurfaceProfileDesc {
    std::array<SurfaceStop, 3> stops{};  // dry, damp, wet
    [[nodiscard]] bool empty() const noexcept { return stops[0].group.empty() && stops[1].group.empty() && stops[2].group.empty(); }
};
struct SurfaceDesc {
    std::string id;
    std::array<SurfaceProfileDesc, kSurfaceKinds> kinds{};
};
// A kind's strength law: speed in m/s mapped linearly onto a volume range, nothing below the lower speed.
struct SurfaceKindRange {
    bool set = false;
    float speed_low = 0, speed_high = 1;
    float volume_low = 1, volume_high = 1;
};
struct SurfaceTable {
    std::string default_surface;
    std::array<SurfaceKindRange, kSurfaceKinds> kinds{};
    std::vector<SurfaceDesc> surfaces;
    [[nodiscard]] const SurfaceDesc* find(std::string_view id) const noexcept JAGE_LIFETIMEBOUND;
    // A kind with a range: the volume its speed maps to, 0 below the lower speed; without one the strength is the volume (0 to 4).
    [[nodiscard]] float volume(SurfaceKind kind, float strength) const noexcept;
    // The profile a surface plays for a kind: its own, else the default surface's; null when neither has one.
    [[nodiscard]] const SurfaceProfileDesc* profile(std::string_view surface, SurfaceKind kind) const noexcept JAGE_LIFETIMEBOUND;
};
// The document's text: false with the reason for another format, a version other than 1, an unknown kind or a non-finite number.
[[nodiscard]] bool surface_table_from_json(const core::json::Value& doc, SurfaceTable& out, std::string& error);
[[nodiscard]] core::json::Value surface_table_to_json(const SurfaceTable& table);

// Loads a project's table into the engine: `asset` 0 the project's kSurfaceTableDocument, else that surface_table asset.
[[nodiscard]] bool load_surface_table(std::string_view project, std::uint64_t asset, std::string& error);
// A table made in code under an id (0: the project's), its groups resolved against `project`.
void set_surface_table(const SurfaceTable& table, std::uint64_t asset = 0, std::string_view project = {});
void clear_surface_tables();
// A copy of the table under `asset` (0: the project's); false when none is loaded.
[[nodiscard]] bool surface_table(std::uint64_t asset, SurfaceTable& out);

// Every stop of a loaded table and whether its sound group loads (`jage audio surfaces`, audio.surface.list); defines the groups it loads.
struct SurfaceGroupCheck {
    std::string surface;
    SurfaceKind kind = SurfaceKind::FootstepWalk;
    std::uint32_t stop = 0;            // 0 dry, 1 damp, 2 wet
    std::string group;
    bool found = false;
};
[[nodiscard]] std::vector<SurfaceGroupCheck> check_surface_groups(std::uint64_t table = 0);

// Up to four surfaces with weights: what an event stands on.
struct SurfaceContact {
    std::array<schema::StringId, kMaxContactSurfaces> surface{};
    std::array<float, kMaxContactSurfaces> weight{};
    std::uint32_t count = 0;
    void include(schema::StringId s, float w) noexcept;  // the same surface twice adds its weight
};
// The surface of a physics material (its MaterialValues::surface; the default's for 0): one surface at weight 1.
[[nodiscard]] SurfaceContact surface_contact_of_material(std::uint64_t material);
// What lies under a point: a ray straight down 2 m from 0.5 m above it, a terrain quad's blend of materials (terrain_materials).
[[nodiscard]] SurfaceContact surface_contact_at(ecs::World& world, Vec3 position, ecs::Entity ignore = {}, ecs::Entity ignore_below = {});

struct SurfaceEventDesc {
    SurfaceKind kind = SurfaceKind::FootstepWalk;
    SurfaceContact contact;            // count 0: the table's default surface
    Vec3 position{};
    float strength = 1;                // a kind with a range in the table's kinds: its speed in m/s, else the volume
    float moisture = -1;               // 0 dry to 1 wet; below 0: the value set_surface_moisture set
    float volume = 1;                  // a factor on top (SurfaceFootsteps.volume)
    std::uint64_t entity = 0;          // the order key of a frame's events, with the step
    std::uint64_t step = 0;            // 0: the world's last step
    std::uint64_t table = 0;           // 0: the project's table
};
// Queues an event of `world`; the system audio.surfaces orders a frame's events, takes the strongest within the budget and plays them.
void raise_surface_event(ecs::World& world, const SurfaceEventDesc& event);
// Plays an event now (the editor, tools): zones at its position, the table's profiles through mix_surface; the voices started.
std::uint32_t play_surface_event(const SurfaceEventDesc& event);
// The moisture of the events the engine raises itself (SurfaceSounds.Moisture): 0 until a game sets it; the engine derives none.
void set_surface_moisture(float moisture);
[[nodiscard]] float surface_moisture();

// The player library's systems hand over what animation gives: a named animation event at a tick (player.foot_events), and the two
// foot contact levels of a frame (player.foot_contacts); audio keeps the last tick and level per entity.
void queue_foot_event(ecs::World& world, std::uint64_t entity, std::uint32_t tick);
void report_foot_contacts(ecs::World& world, std::uint64_t entity, float left, float right);

// The frame of the system audio.surfaces (Presentation): strides, landings, foot events and contacts, impacts from the contact log,
// slides from the active contacts, then the frame's events in order within the budget. `step` is the world's last step, `seconds` the frame's.
void surfaces_frame(ecs::World& world, std::uint64_t step, double seconds = 1.0 / 60);

// The events of the last seconds as they played (the editor's overlay and panel, audio.surface.play's answer).
struct SurfaceEventRecord {
    double time = 0;                   // the engine's time
    SurfaceKind kind = SurfaceKind::FootstepWalk;
    SurfaceContact contact;            // as it played: a zone's override in place of the contact
    Vec3 position{};
    float volume = 0;                  // the event's linear volume after the strength law and the zones
    float lowpass_hz = 0, pitch = 1;   // the zones' share
    std::uint32_t voices = 0;
    std::uint64_t entity = 0;
    bool overridden = false;
};
[[nodiscard]] std::vector<SurfaceEventRecord> recent_surface_events(double seconds);
[[nodiscard]] core::json::Value surface_event_value(const SurfaceEventRecord& record);
// The zones' share of an event at a point: the top zone of weight 0.5 or more with Surfaces and an override, volume, low-pass, pitch.
struct SurfaceZoneEffect {
    schema::StringId override_surface{};
    float volume_db = 0, lowpass_hz = 0, pitch = 1;
};
[[nodiscard]] SurfaceZoneEffect surface_zone_effect(const ZoneFold& fold, std::span<const ZoneState> zones) noexcept;

}  // namespace jage::audio
