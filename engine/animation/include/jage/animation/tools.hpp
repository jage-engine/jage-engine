#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/audio.hpp"
#include "jage/core/json.hpp"

// File helpers the CLI, the editor commands and the tests share (manual chapter 32, "CLI" and "Editor").
namespace jage::animation {

[[nodiscard]] bool bake_lipsync(const assets::AudioClip& voice, std::span<const std::string_view> names, ClipSource& out, std::string& error);

// A glTF (.gltf, .glb) or an FBX (binary or ASCII) source file.
[[nodiscard]] bool load_model_file(std::string_view path, assets::Model& model, std::string& error);
[[nodiscard]] bool load_json_file(std::string_view path, core::json::Value& out, std::string& error);
// The clips of a model file (a project's with its import settings, any other with the default ones) or a `.clip.json`, compressed against the model's skeleton (`rig`).
[[nodiscard]] bool clips_of(std::string_view path, std::vector<Clip>& out, Skeleton* rig, std::string& error);
[[nodiscard]] bool clips_of_model(const assets::Model& model, std::vector<Clip>& out, Skeleton* rig, std::string& error);
// A project's model (assets-relative) as its import makes it: the source with the manifest entry's import settings applied.
[[nodiscard]] bool project_model_of(std::string_view project, std::string_view asset_path, assets::Model& out, std::string& error);
// The clips of a project's model (assets-relative) as its import makes them (take settings: what play samples), or of a `.clip.json`.
[[nodiscard]] bool project_clips_of(std::string_view project, std::string_view asset_path, std::vector<Clip>& out, Skeleton* rig, std::string& error);
// Takes of a project's models by name (none: a `.clip.json`, or a model's first), from the derivations play samples and no other take's.
// `ended` hears each one in order, `failure` empty when it is there; false from it stops the rest.
struct ProjectTake { std::string path, take; };
void project_takes_of(std::string_view project, std::span<const ProjectTake> takes, const std::function<bool(std::size_t index, Clip& clip, const std::string& failure)>& ended);
// Every clip sub-asset of a project's model derived into the project's cache now, as the runtime derives it; the files, for `jage build`.
// `rig` takes the file of the model's rig: what a built game reads in place of the source, below the path model_rig_path gives.
[[nodiscard]] bool derive_model_clips(std::string_view project_folder, std::string_view model_path, std::vector<std::string>& files, std::string& error, std::string* rig = nullptr);
[[nodiscard]] std::string model_rig_path(std::uint64_t model);  // where a package holds the rig of the model with this id, below the project
// Each clip document (`.clip.json`, assets-relative) derived into the project's cache now, as the runtime derives it; one file per path, for `jage build`.
[[nodiscard]] bool derive_clip_documents(std::string_view project_folder, std::span<const std::string> clip_paths, std::vector<std::string>& files, std::string& error);
// Clips and pose databases by id derived into the project's cache now, as the runtime derives them. `ended` hears each one in order:
// whether the cache lacked it and why it failed (empty: it did not); false from it stops the rest. False when the project does not open.
struct MotionId { std::uint64_t id = 0; bool pose_database = false; };
[[nodiscard]] bool derive_motion(std::string_view project_folder, std::span<const MotionId> ids, const std::function<bool(std::size_t index, bool derived, const std::string& failure)>& ended, std::string& error);
// The clips a project's loads compressed in this process (derivation cache misses): a built game's binds add none.
[[nodiscard]] std::uint64_t clip_compressions() noexcept;
// How often this process read a model's source, or a file beside it, for its clips and skeletons, and how often it parsed one: a start does each once a file.
[[nodiscard]] std::uint64_t model_sources_read() noexcept;
[[nodiscard]] std::uint64_t model_sources_parsed() noexcept;
// A clip's summary as the CLI and the editor show it: duration, frames, bones, kept keys, bytes, events, markers.
[[nodiscard]] core::json::Value clip_summary(const Clip& clip);

}  // namespace jage::animation
