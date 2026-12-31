#pragma once
#include "jage/editor/session.hpp"

namespace jage::renderer { class Renderer; }

namespace jage::editor {

struct GraphPreview final : CommandState {
    struct Frame;
    std::unique_ptr<Frame> frame;
    bool enabled = false, all = false, playing = false, invalid = false;
    double time = 0, speed = 1, duration = 10;
    std::uint64_t revision = 0;
    GraphPreview();
    ~GraphPreview() override;
    bool running() const { return enabled && playing; }
    void advance(Session& s, float seconds, bool wanted = true);
    void attach(Session& s, renderer::Renderer& renderer);
    void detach(renderer::Renderer& renderer) const;
    bool rebuild(Session& s, double seek, std::string& error, bool gpu = false);
    core::json::Value report() const;
    std::string readout(std::string_view path, std::string_view init) const;
};

GraphPreview& graph_preview(Session& session);
void release_graph_preview(Session& session);

}  // namespace jage::editor
