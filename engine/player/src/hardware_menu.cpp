#include "hardware_menu.hpp"

#include <algorithm>

#include "jage/core/diagnostics.hpp"

namespace jage::player::hardware {

Menu::Menu() {
    (void)document_.load_markup(R"xml(
<VisualElement class="shade">
  <VisualElement class="card" name="card">
    <Label class="title" text="Graphics" />
    <Label name="message" class="message" />
    <Button name="action" class="primary" />
    <Button name="back" class="back" text="Back  (Esc)" />
  </VisualElement>
</VisualElement>)xml", "jage-hardware-menu");
    (void)document_.add_stylesheet(R"uss(
.shade { width: 100%; height: 100%; justify-content: center; align-items: center; background-color: rgba(3,9,16,0.65); }
.card { width: 90%; background-color: #152431; padding: 14px; border-radius: 8px; }
.title { font-size: 19px; font-weight: 600; color: #ffffff; }
.message { color: #c9dbe8; white-space: normal; margin-top: 6px; margin-bottom: 8px; }
.primary { color: #102430; background-color: #83dcc6; padding: 6px; border-radius: 4px; }
.back { color: #ffffff; background-color: #2a4153; padding: 6px; margin-top: 5px; border-radius: 4px; }
)uss", "jage-hardware-menu.uss");
    std::string error;
    if (ui::load_default_fonts(*fonts_, error)) ui::add_noto_sc_latin_scripts(*fonts_);
    else if (ui::add_system_font(*fonts_)) document_.root().set_inline_property("font-family", "system");
    else core::emit(core::Severity::Warning, "player", error);
    document_.set_measure(painter_.measure());
    document_.on_event = [this](ui::Element& el, std::string_view event) {
        if (event != "click") return;
        if (el.name() == "back") action_ = Action::Close;
        if (el.name() == "action") action_ = share_ ? Action::Share : result_ ? Action::Close : Action::Start;
    };
}

void Menu::show(std::string message, bool result, std::string_view destination) {
    document_.pointer_cancel();
    visible = true;
    result_ = result;
    share_ = !destination.empty();
    if (share_) {
        const auto origin = destination.substr(0, destination.find('/', destination.find("://") + 3));
        message += " Share frame times and machine specs with " + std::string(origin) + "?";
    }
    document_.find("message")->set_text(message);
    document_.find("action")->set_text(share_ ? "Send this result" : result ? "OK" : "Hardware test  (Enter)");
}

Menu::Action Menu::input(std::span<const platform::Event> events) {
    action_ = Action::None;
    for (const auto& event : events) {
        if (event.type == platform::EventType::KeyDown && !event.repeat) {
            if (event.key == platform::Key::Escape || event.key == platform::Key::F8) return Action::Close;
            if (event.key == platform::Key::Enter) return result_ ? Action::Close : Action::Start;
        }
        if (event.type == platform::EventType::WindowBlur) document_.window_blur();
        ui::PointerEvent p;
        p.x = event.x;
        p.y = event.y;
        p.button = ui::PointerButton::Left;
        if (event.type == platform::EventType::MouseDown && event.button == platform::MouseButton::Left) document_.pointer_down(p);
        if (event.type == platform::EventType::MouseUp && event.button == platform::MouseButton::Left) document_.pointer_up(p);
        if (event.type == platform::EventType::MouseMove) document_.pointer_move(p);
    }
    return action_;
}

const ui::DrawList& Menu::layout(std::uint32_t width, std::uint32_t height) {
    document_.find("card")->set_inline_property("width", width > 522 ? "470px" : "90%");
    document_.set_size(static_cast<float>(width), static_cast<float>(height));
    (void)document_.update(0);
    fonts_->settle();
    list_.clear();
    painter_.paint(document_, list_);
    return list_;
}

ui::CanvasRenderer& Menu::canvas_for(rhi::Device& device, rhi::Format format) {
    auto& canvas = canvases_[format];
    if (!canvas) {
        canvas = std::make_unique<ui::CanvasRenderer>(device, format);
        for (const auto& [other, made] : canvases_)
            if (made && made != canvas) { canvas->share_textures(made->shared_textures()); break; }
        canvas->register_fonts(*fonts_);
    }
    return *canvas;
}

void Menu::draw(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Device& device, rhi::Format format,
                std::uint32_t width, std::uint32_t height, float scale) {
    auto* canvas = &canvas_for(device, format);
    if (!canvas->valid()) return;
    const auto w = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(width) / scale));
    const auto h = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(height) / scale));
    layout(w, h);
    canvas->sync_fonts();
    rendergraph::PassDesc pass;
    pass.name = "jage-hardware-menu";
    rendergraph::PassAttachment attachment;
    attachment.texture = target;
    attachment.load = rhi::LoadOp::Load;
    attachment.store = rhi::StoreOp::Store;
    pass.colors = {attachment};
    pass.side_effects = true;
    pass.prologue = [canvas](rendergraph::PassContext& ctx) { (void)canvas->textures().record(ctx.list, rhi::FrameUploads::Mode::Unbounded); };
    pass.execute = [this, canvas, w, h, width, height](rendergraph::PassContext& ctx) {
        canvas->begin_frame();
        canvas->render(list_, ctx.list, w, h, width, height);
    };
    (void)graph.add_pass(std::move(pass));
}
}  // namespace jage::player::hardware
