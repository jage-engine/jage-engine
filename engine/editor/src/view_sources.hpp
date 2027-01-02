#pragma once
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include "jage/editor/extensions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::renderer { class StreamedAssets; }

namespace jage::editor {

// The Scene view's display transfer with its overlays switched off.
struct ViewDisplay {
    renderer::Renderer::PostProgram* program = nullptr;
    std::string error;
    void make(renderer::Renderer& renderer);
    void record(renderer::Renderer& renderer, rendergraph::Graph& graph, rendergraph::TextureId scene,
                rendergraph::TextureId target, std::uint32_t width, std::uint32_t height) const;
};
void retire_view(std::unique_ptr<renderer::RendererStart> start, std::unique_ptr<renderer::Renderer> renderer,
                 std::unique_ptr<renderer::StreamedAssets> assets);

class ViewImages {
public:
    explicit ViewImages(Session& session);
    ~ViewImages();
    void use_device(rhi::Device* device);
    bool resolve(const ViewSource& entry, std::string_view source, ui::TextureRef& out);
    void painted(const ui::HostWindow& window, const ui::DrawList& list);
    void begin_frame();
    [[nodiscard]] bool stale(const ui::HostWindow& window) const;
    void draw(ui::CanvasRenderer& canvas);
    void picture();
    void show(ui::CanvasRenderer& canvas) const;
    void retain(const std::set<std::string, std::less<>>& active, ui::CanvasRenderer* canvas);
    [[nodiscard]] rhi::TextureHandle texture(std::string_view source) const;

private:
    struct Slot;
    Session& session_;
    rhi::Device* device_ = nullptr;
    std::map<std::string, std::unique_ptr<Slot>, std::less<>> slots_;
};

}  // namespace jage::editor
