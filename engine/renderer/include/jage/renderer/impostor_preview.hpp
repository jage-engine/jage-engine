#pragma once
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/scene/project.hpp"

namespace jage::assets { class Database; }
namespace jage::core { class Progress; }
namespace jage::rhi { class Device; }

// A tree beside its impostor where one takes over from the other (manual 15, "One impostor for a whole tree").
namespace jage::renderer {

struct ImpostorPreview {
    assets::Image picture;     // the meshes at the left, the impostor at the right, one pixel as in a frame 1080 pixels high
    core::json::Value report;  // the level, the distance, and triangles, draws and bytes of both
};
// `tree`: one entity as a document writes it with what stands below it, switched on in a copy where it is not. Its first LOD group is drawn by a renderer of its own on `device`.
[[nodiscard]] bool draw_impostor_preview(rhi::Device& device, scene::Project& project, assets::Database& db, const core::json::Value& tree, std::optional<float> screen_fraction, std::string_view profile,
                                         ImpostorPreview& out, std::string& error);

// `jage impostor preview`, with `args` from the word preview on.
int cmd_impostor_preview(std::span<const std::string_view> args, core::Progress& progress);

}  // namespace jage::renderer
