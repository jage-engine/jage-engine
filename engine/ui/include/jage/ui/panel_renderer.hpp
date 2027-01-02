#pragma once
#include "jage/renderer/renderer.hpp"
#include "jage/ui/world_panels.hpp"

namespace jage::ui {
// One set of panel targets per renderer. The document host writes the targets before the cameras.
class PanelRenderer : public renderer::ProceduralSource {
public:
    static std::unique_ptr<PanelRenderer> make(renderer::Renderer& renderer);
    virtual void start(std::uint64_t world) = 0;
    virtual std::uint64_t target(const PanelSurface& surface, float scale) = 0;
    virtual void finish() = 0;
    virtual bool empty() const = 0;
    virtual std::uint64_t bytes() const = 0;
};
}  // namespace jage::ui
