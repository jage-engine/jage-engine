#include "jage/framework/credits.hpp"

namespace jage::framework {

ScreenDesc credits_screen() {
    ScreenDesc screen;
    screen.id = "jage.credits";
    screen.markup = "ui/menus/credits.xml";
    screen.default_focus = "credits-page";
    screen.modal = screen.pauses = true;
    screen.handler = [](ScreenEvent event, std::string_view, ScreenView view, std::uint64_t) {
        if (event == ScreenEvent::Created && view.document) view.document->root().add_class("jage-credits");
        return BackAnswer::Default;
    };
    return screen;
}

bool open_credits(MenuStack& stack) { return stack.present(credits_screen()); }

}  // namespace jage::framework
