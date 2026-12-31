#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/editor/session.hpp"

namespace jage::renderer {
class Renderer;
}
namespace jage::ui {
class Element;
}

// Post-processing volume profile metadata, commands and Inspector widgets (manual 14, "Volume profiles in the Inspector").
namespace jage::editor {

enum class VolumeParamKind : std::uint8_t { Float, Int, Bool, Enum, Color, Vec2, Vec4, Texture };

struct VolumeEnumChoice {
    std::string_view name;
    std::int64_t value = 0;
};

struct VolumeParamDesc {
    std::string_view name;
    std::string_view label;
    VolumeParamKind kind = VolumeParamKind::Float;
    double min = 0.0;
    double max = 1.0;
    bool has_range = false;
    bool hdr = false;
    std::span<const VolumeEnumChoice> choices{};
};

struct VolumeCurveDesc {
    std::string_view name;
    std::string_view label;
};

struct VolumeEffectDesc {
    std::string_view name;
    std::string_view title;
    std::span<const VolumeParamDesc> params{};
    std::span<const VolumeCurveDesc> curves{};
};

[[nodiscard]] std::span<const VolumeEffectDesc> volume_effect_descs() noexcept;
[[nodiscard]] const VolumeEffectDesc* find_volume_effect(std::string_view name) noexcept;
// Reads the project's .volume.json files into `renderer`'s VolumeStack again without rebinding textures or meshes; `seen` becomes the
// Session::volumes_revision it holds. In a window a job reads them beside the frames: false until the latest edit is in.
[[nodiscard]] bool rebind_project_volumes(Session& s, renderer::Renderer& renderer, std::uint64_t& seen);
// Renders the Volume Profile effects editor inside the Inspector (standalone or inline card on a Volume entity).
void build_volume_inspector_body(Session& s, ui::Element& root, const std::string& path, bool inline_card, const std::string& id_prefix);

}  // namespace jage::editor
