// source: own, manual 15 "Quality matrix"
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer {

// The variant's renderer object over the engine defaults; a scene's own keys stay out, its features join where the tier names none.
[[nodiscard]] core::json::Value quality_variant_json(const QualityScene& scene, const core::json::Value& renderer_json);
// The settings of a visit: the scene's `base` under the variant, at the size given.
[[nodiscard]] RenderSettings quality_visit_settings(Renderer& renderer, const core::json::Value& variant, std::string_view folder, const RenderSettings& base,
                                                    std::uint32_t width, std::uint32_t height, bool environment_amortised, std::vector<std::string>& issues);
// A fresh start's settings for `jage quality change`: the visit's, with the low forms of the device's shader profile as start-up and a tier change set them.
[[nodiscard]] RenderSettings quality_change_start_settings(Renderer& renderer, const core::json::Value& variant, std::string_view folder, const RenderSettings& base,
                                                           std::uint32_t width, std::uint32_t height, std::vector<std::string>& issues);
// `still` drawn once more at one sample a pixel, where the light has no bound: its infinite values and those that are no number go into `still`.
[[nodiscard]] bool keep_undefined_light(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::vector<float>& still, std::string& error);
[[nodiscard]] std::uint64_t memory_total(const std::vector<rhi::MemoryUse>& uses);

}  // namespace jage::renderer
