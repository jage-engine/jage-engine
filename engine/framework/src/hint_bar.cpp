#include "jage/framework/hints.hpp"

#include <utility>
#include "framework_assets.hpp"
#include "jage/ui/check.hpp"

namespace jage::framework {
namespace ui = jage::ui;

JAGE_ENGINE_WORDS("framework/menus.uss", Sheet, [] { return assets::menu_style; });

void add_hint(ui::Document& doc, const Hint& hint, std::function<void()> activate) {
    auto* bar = doc.find("jage-hints");
    if (!bar) return;
    auto& prompt = bar->add(ui::make_element("InputPrompt"));
    prompt.set_name(hint.name);
    prompt.add_class("jage-hint");
    prompt.set_text(hint.label);
    if (hint.name == "jage-confirm" || hint.name == "jage-back") {
        prompt.set_attribute("role", "presentation");
        const std::string_view term = hint.name == "jage-back" ? "jage.back" : "jage.confirm";
        prompt.set_attribute("loc", term);
        if (const auto* language = doc.localization(); language && language->has_term(term)) prompt.set_text(language->localize(term));
    }
    prompt.set_attribute("glyph-keyboard", hint.keyboard);
    prompt.set_attribute("glyph-gamepad", hint.gamepad);
    prompt.set_attribute("glyph-touch", hint.touch);
    if (activate) prompt.on_click = [fn = std::move(activate)](ui::Element&) { fn(); };
}

void install_hint_bar(ui::Document& doc) {
    if (doc.find("jage-hints")) return;
    (void)doc.add_stylesheet(assets::menu_style, "jage/menus.uss");
    auto& bar = doc.root().add(ui::make_element("VisualElement"));
    bar.set_name("jage-hints");
    bar.add_class("jage-hints");
    if (!doc.query(".jage-settings").empty()) bar.add_class("jage-hints--flow");
    add_hint(doc, {"jage-confirm", "Confirm", "key/enter", "pad/south", ""}, [&doc] {
        if (auto* focused = doc.focused()) (void)doc.submit(*focused);
    });
    add_hint(doc, {"jage-back", "Back", "key/escape", "pad/east", ""}, [&doc] {
        auto* focused = doc.focused();
        (void)doc.cancel(focused ? *focused : doc.root());
    });
}
}  // namespace jage::framework
