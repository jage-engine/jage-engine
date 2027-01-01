#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::ui { class Element; }

// The audition on the edit mirror and the live mix (manual 14, "Audio zones in the editor").
namespace jage::editor {

class Session;

// The audition (audio.audition): the edit mirror's world through the process's audio engine, its listener the editor's.
[[nodiscard]] bool audition_running(Session& s);
// Stops the voices, detaches the engine from the mirror, releases the mirror's physics and resets the engine; play mode calls it first.
void stop_audition(Session& s);
// The editor frame while it runs: the mirror brought up to date, its physics synced when its components moved, audio::host_frame.
void audition_frame(Session& s, double dt);
// A free pose alone has a draggable handle.
[[nodiscard]] bool audition_listener(Session& s, float out[3], bool movable_only = false);
[[nodiscard]] std::string audio_entity_name(Session& s, std::uint64_t entity);
void build_group_loudness(Session& s, ui::Element& root, const std::string& path);
void build_audio_controls(Session& s, ui::Element& root, bool inspector);
void refresh_audio_inspector(Session& s, ui::Element& root);

// The one zone the component handles edit: exactly one selected entity carries an AudioZone (shape 0 box, 1 sphere, 2 collider).
struct ZoneShape {
    scene::LocalId id;
    int shape = 0;
    float size[3] = {10, 4, 10};
    float radius = 5, blend = 1;
    scene::Mat4 world = scene::Mat4::identity();
};
[[nodiscard]] bool selected_zone(Session& s, ZoneShape& out);
// The one portal the component handles edit: exactly one selected entity carries an AudioPortal (and no AudioZone).
struct PortalShape {
    scene::LocalId id;
    float size[2] = {1, 2};
    float open = 1;
    scene::Mat4 world = scene::Mat4::identity();
};
[[nodiscard]] bool selected_portal(Session& s, PortalShape& out);

// The overlay's layers (audio.environment.overlay); a layer it does not list is refused.
inline constexpr std::string_view kAudioOverlayLayers[] = {"zones", "events", "rooms", "portals", "paths", "mix"};
struct AudioOverlayLine { float a[3] = {0, 0, 0}, b[3] = {0, 0, 0}; ui::Color colour; float width = 1; scene::LocalId owner{}; std::string_view component = "Audio"; };
struct AudioOverlayLabel { std::string text, layer; float at[3] = {0, 0, 0}; scene::LocalId owner{}; std::string_view component = "Audio"; };
struct AudioOverlay { std::vector<AudioOverlayLine> lines; std::vector<AudioOverlayLabel> labels; std::vector<std::string> mix; };
// The overlay's layers while it is on, and the selected zone's or portal's drawing always: shape, blend shell, a Collider zone's
// collider, its name; rooms with their slot, portals with their front and openness, the audition sources' paths to the listener.
void audio_overlay(Session& s, AudioOverlay& out);
struct PlacedLabel { std::string text; float x = 0, y = 0; bool mix = false; std::optional<std::uint32_t> tint{}; };
// Draws the overlay into the viewport rect `r` (points); the labels' points go into `placed` for the view's name tags.
void paint_audio_overlay(Session& s, const AudioOverlay& overlay, ui::DrawList& out, const ui::Rect& r, std::vector<PlacedLabel>* placed);

// A colour of the editor theme's :root block (engine/editor/theme/editor.uss) by its token, `--audio-zone`.
[[nodiscard]] ui::Color theme_colour(std::string_view token);

// A mixer document as the bus commands edit it: read whole, or a new one when the file is absent.
[[nodiscard]] bool read_mixer(const std::string& full, core::json::Value& doc, std::string& error);
[[nodiscard]] bool read_mixer(const Session& s, const std::string& path, core::json::Value& doc, std::string& error);
// Writes it below the project as version 2 (versions 1 and 2 read; a version 1 document is a version 2 one without effects and environment).
[[nodiscard]] bool write_mixer(Session& s, const std::string& path, core::json::Value& doc, std::string& error);
// The running engine takes one bus of the document's buses, with the parents and duck targets it lacks; its chain swaps.
[[nodiscard]] bool engine_take_bus(const core::json::Array& buses, const std::string& id, std::string& error);
inline constexpr std::string_view kMixerDocument = "assets/audio/main.mixer.json";
// A surface table document as the surface commands edit it: read whole and checked, or a new one when the file is absent.
[[nodiscard]] bool read_surface_table(const std::string& full, core::json::Value& doc, std::string& error);
[[nodiscard]] bool read_surface_table(const Session& s, const std::string& path, core::json::Value& doc, std::optional<core::ContentHash>* read_as, std::string& error);
// The surface ids of every surface table of the project, the default table's first, each once (the audio.surface picker's values).
[[nodiscard]] std::vector<std::string> project_surfaces(Session& s);

}  // namespace jage::editor
