#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/core/engine_pin.hpp"
#include "jage/core/json.hpp"

namespace jage::core {

// The files of a project and of a player that carry a version, each with the newest one this engine reads and writes (manual 11, "Files of a newer engine").
struct FileFormat {
    std::string_view tag;   // the document's "format"; a file of `file`'s name needs none
    std::int64_t version;
    std::string_view file;  // the one name such a file has, empty for any
};
inline constexpr FileFormat kFileFormats[] = {
    {"jage-project", 1, "project.json"},
    {"jage-asset-manifest", 1, "assets.manifest.json"},
    {"jage-package-lock", 1, "packages.lock.json"},
    {"jage-scene", 5, ""},
    {"jage-material", 3, ""},
    {"jage-shadergraph", 1, ""},
    {"jage-vfxgraph", 4, ""},
    {"jage-particles", 1, ""},
    {"jage-volume-profile", 1, ""},
    {"jage-diffusion-profile", 1, ""},
    {"jage-cloth", 1, ""},
    {"jage-physics-material", 1, ""},
    {"jage-tileset", 1, ""},
    {"jage-anim-graph", 1, ""},
    {"jage-avatar", 1, ""},
    {"jage-avatar-mask", 1, ""},
    {"jage-skeleton-profile", 1, ""},
    {"jage-clip", 1, ""},
    {"jage-pose-db", 1, ""},
    {"jage-part-catalog", 1, ""},
    {"jage-move-modifier", 1, ""},
    {"jage-appearance", 1, ""},
    {"jage-character", 1, ""},
    {"jage-character-layer", 1, ""},
    {"jage-piece", 1, ""},
    {"jage-ragdoll", 1, ""},
    {"jage-sequence", 1, ""},
    {"jage-sound-group", 1, ""},
    {"jage-music-track", 1, ""},
    {"jage-audio-mixer", 2, ""},
    {"jage-audio-effects", 1, ""},
    {"jage-audio-surfaces", 1, ""},
    {"jage-room-description", 1, ""},
    {"jage-key-preset", 1, ""},
    {"jage-credits", 1, ""},
    {"jage-localization", 1, ""},
    {"jage-language", 1, ""},
    {"jage-menus", 1, ""},
    {"jage-slot", 1, ""},
    {"jage-graphics", 1, ""},
    {"jage-input-overrides", 1, ""},
    {"jage-save", 1, ""},
    {"jage-shader-globals", 1, ""},
    {"jage-package-links", 1, ""},
    {"jage-annotation", 1, ""},
    {"jage-settings", 1, ""},
    {"jage-hlod-index", 1, ""},
    {"jage-survey-buildings", 1, ""},
    {"jage-terrain-layers", 1, "terrain.layers.json"},  // its "format" is the number itself
    {"JAGEHGHT", 1, "terrain.heights"},
    {"JAGEPANT", 1, "terrain.paint"},
    {"JAGEHOLE", 1, "terrain.holes"},
    {"JAGEBLND", 1, "terrain.blend"},
    {"SFCG", 4, "corridors.base"},
    {"JAGEVEGC", 1, "vegetation.cells"},
    {"JAGETREE", 1, "survey.trees"},
};

[[nodiscard]] constexpr const FileFormat* file_format(std::string_view tag) noexcept {
    for (const FileFormat& f : kFileFormats) if (tag == f.tag) return &f;
    return nullptr;
}
// The version of a listed tag, as its writer writes it; an unlisted tag does not compile.
[[nodiscard]] consteval std::int64_t format_version(std::string_view tag) { return file_format(tag)->version; }

// Whether a newer engine wrote the document: `why` names its version, the one this engine reads and what to do.
[[nodiscard]] bool newer_format(const json::Value& document, std::string_view tag, std::string& why);
// The engine the open project names, which every text below then tells to install; a project opened later replaces it, one without a pin clears it.
void note_project_engine(const EnginePin& pin);
[[nodiscard]] std::string newer_format_text(std::string_view tag, std::int64_t version, std::int64_t reads);
// The same of a file by its name and its text, as a writer asks before it replaces one. Every writer of the engine puts format and version
// first, so kFormatHead bytes answer; `cut` tells that `head` ended before both were found, and the whole text then answers.
inline constexpr std::size_t kFormatHead = 4096;
[[nodiscard]] bool newer_file(std::string_view name, std::string_view head, std::string& why, bool* cut = nullptr);

}  // namespace jage::core
