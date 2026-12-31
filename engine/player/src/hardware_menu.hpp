#pragma once
#include <map>
#include <memory>
#include <span>
#include <string>

#include "jage/platform/window.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"

namespace jage::player::hardware {

class Menu {
public:
    enum class Action { None, Start, Share, Close };
    Menu();
    void show(std::string message, bool result, std::string_view destination = {});
    [[nodiscard]] Action input(std::span<const platform::Event> events);
    const ui::DrawList& layout(std::uint32_t width, std::uint32_t height);
    ui::CanvasRenderer& canvas_for(rhi::Device& device, rhi::Format format);
    void draw(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Device& device, rhi::Format format,
              std::uint32_t width, std::uint32_t height, float scale);
    bool visible = false;

private:
    ui::Document document_;
    std::shared_ptr<ui::FontSet> fonts_ = std::make_shared<ui::FontSet>();
    ui::Painter painter_{fonts_};
    ui::DrawList list_;
    std::map<rhi::Format, std::unique_ptr<ui::CanvasRenderer>> canvases_;
    bool result_ = false, share_ = false;
    Action action_ = Action::None;
};

}  // namespace jage::player::hardware
