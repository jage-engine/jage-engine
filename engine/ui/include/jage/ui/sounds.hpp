#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "jage/audio/audio.hpp"

// Theme sound items for common UI events (manual 13, "Theme sounds").
namespace jage::ui {

inline constexpr std::string_view kDefaultUiSoundBus = "interface";

enum class UiSoundEvent : std::uint8_t {
    Focus = 0,
    Press = 1,
    Confirm = 2,
    Cancel = 3,
};

struct UiSoundStats {
    std::uint64_t events = 0;
    std::uint64_t played = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t cache_misses = 0;
    std::uint64_t missing = 0;
};

[[nodiscard]] std::string_view ui_sound_event_name(UiSoundEvent event) noexcept;
[[nodiscard]] bool parse_ui_sound_event(std::string_view name, UiSoundEvent& out) noexcept;

// What loads a theme's clip: run on a background job, null with the reason in `error`.
struct UiSoundLoad {
    std::function<audio::ClipRef(std::string& error)> load;
    bool here = false;  // a run on a fixed clock loads in the call: the clip sounds in the same frame on every machine
};
// Names the load of a theme clip reference (asset path, asset:<path> or asset id) in the bound project, and reads nothing itself.
using UiSoundAssetResolver = std::function<UiSoundLoad(std::string_view reference)>;
void set_ui_sound_asset_resolver(UiSoundAssetResolver resolver);

// Registers or removes a clip in memory under a name a stylesheet or theme can reference directly.
void register_ui_sound_clip(std::string_view name, audio::ClipRef clip);
void unregister_ui_sound_clip(std::string_view name);

// Forgets the loaded file and asset clips and the ones that did not load (called on project reset).
void clear_ui_sound_cache();
// Blocks until every load started so far ended and its clip is derived (tools and tests; a game's frame never waits).
void wait_ui_sounds();

// Starts the load of a file or asset clip a stylesheet names on a job, so its first play finds it.
void prewarm_ui_sound(std::string_view clip_ref, audio::Engine* target = nullptr);

// Resolves and ensures the UI audio bus on `engine` (explicit bus, else "interface").
[[nodiscard]] std::string resolve_ui_sound_bus(audio::Engine& engine, std::string_view requested_bus);

// Plays one theme sound item on the UI bus (2D, ignore_pause); invalid handle when empty, stopped, missing or not loaded yet: that play starts the load and stays silent.
audio::VoiceHandle play_ui_sound(std::string_view clip_ref, std::string_view requested_bus = {},
                                 UiSoundStats* stats = nullptr, audio::Engine* target = nullptr);

}  // namespace jage::ui
