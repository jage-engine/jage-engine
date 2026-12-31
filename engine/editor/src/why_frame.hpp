#pragma once
#include <memory>
#include <vector>
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
struct WhyQuery;
struct CameraEvidence {
    std::uint64_t frame = 0, pixels = 0, silhouette = 0, cover = 0;
    std::uint32_t width = 0, height = 0, x = 0, y = 0, layers = 0;
    renderer::Renderer::CameraDecision decision = renderer::Renderer::CameraDecision::Unknown;
    bool transparent = false, pipeline = false;
};
void explain_camera(WhyQuery& query, const CameraEvidence& picture);
void why_asked(Session& s);
struct WhyRead;
[[nodiscard]] bool why_wants(const Session& s, bool game);
[[nodiscard]] std::shared_ptr<WhyRead> why_begin(Session& s, renderer::FeatureFrame& frame, std::uint32_t w, std::uint32_t h,
                                               std::vector<std::uint32_t>& slots, bool waiting, rhi::Device& device);
void why_copy(WhyRead& read, rendergraph::Graph& graph, rendergraph::TextureId ids, rendergraph::TextureId alone);
}  // namespace jage::editor
