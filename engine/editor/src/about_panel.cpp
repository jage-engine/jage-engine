// About JAGE Engine: the start window's picture over what jage version prints, with a button that copies it (manual 14, "About and the version").
#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/version.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/window.hpp"
#include "start_window.hpp"

namespace jage::editor {
namespace {

class AboutPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "about"; }

    void build(Session&, ui::Element& root) override {
        const std::string text = core::version_lines();
        ui::Element& picture = add_child(root, "Image", "about-picture", "jage-about__picture");
        picture.set_attribute("src", kStartPictureSource);
        picture.set_attribute("aria-label", "About " + std::string(core::kProductName));
        std::size_t n = 0;
        for (std::size_t from = 0, end = 0; from <= text.size(); from = end + 1) {
            end = std::min(text.find('\n', from), text.size());
            add_child(root, "Label", "about-line-" + std::to_string(n++), "jage-overlay__line", text.substr(from, end - from));
        }
        ui::Element& foot = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(foot, "Button", "about-copy", "jage-row__button", "Copy").on_click = [text](ui::Element& button) {
            platform::set_clipboard_text(text);
            button.set_text("Copied");
        };
        add_child(foot, "Button", "about-close", "", "Close").on_click = [this](ui::Element&) { if (choose) choose({}, core::json::Value()); };
    }
};

}  // namespace

std::unique_ptr<Panel> make_about_panel() { return std::make_unique<AboutPanel>(); }

}  // namespace jage::editor
