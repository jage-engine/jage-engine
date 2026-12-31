#include "jage/framework/dialogs.hpp"
#include "jage/core/saturate.hpp"

#include <cmath>

namespace jage::framework {
namespace {
using jage::ui::Document;
using jage::ui::Element;

struct State {
    Dialog dialog;
    int result = -1;
    double remaining = 0;
    bool answered = false;

    void countdown(Document& doc) const {
        auto& label = *doc.find("countdown");
        if (!dialog.seconds) label.set_inline_property("display", "none");
        else {
            const auto term = doc.localization()->localize("jage.countdown");
            const auto text = term + " " + std::to_string(jage::core::saturate_cast<int>(std::ceil(remaining)));
            if (label.text() != text) label.set_text(text);
        }
    }

    bool build(Document& doc) {
        auto* buttons = doc.find("answers");
        if (!doc.localization() || !buttons || !doc.find("title") || !doc.find("body") || !doc.find("dimmer") || !doc.find("countdown")) return false;
        if (dialog.titled) doc.find("title")->set_text(dialog.title);
        else doc.find("title")->set_attribute("loc", dialog.title);
        if (!dialog.body.empty()) doc.find("body")->set_attribute("loc", dialog.body);
        else doc.find("body")->set_inline_property("display", "none");
        countdown(doc);
        auto add = [&](int index) {
            auto button = jage::ui::make_element("Button");
            button->set_name("answer-" + std::to_string(index));
            button->add_class("jage-menu__button");
            button->set_attribute("loc", dialog.answers[static_cast<std::size_t>(index)]);
            if (index == dialog.cancel) button->set_attribute("data-cancel", "true");
            button->on_click = [this, index](Element&) {
                if (answered) return;
                answered = true;
                result = index;
            };
            buttons->add(std::move(button));
        };
        const bool safe = dialog.destructive || dialog.seconds > 0;
        if (safe) add(dialog.cancel);
        for (int i = 0; i < static_cast<int>(dialog.answers.size()); ++i)
            if (!safe || i != dialog.cancel) add(i);
        doc.pull_localization();
        return true;
    }
};
}  // namespace

bool choose(MenuStack& stack, Dialog dialog, Answer answer) {
    if (dialog.title.empty() || dialog.answers.empty() || dialog.answers.size() > 4 || dialog.seconds < 0 ||
        dialog.cancel < -1 || dialog.cancel >= static_cast<int>(dialog.answers.size()) ||
        ((dialog.destructive || dialog.seconds) && dialog.cancel < 0)) return false;
    for (const auto& text : dialog.answers) if (text.empty()) return false;
    auto state = std::make_shared<State>();
    state->result = dialog.cancel;
    state->remaining = dialog.seconds;
    state->dialog = std::move(dialog);
    ScreenDesc screen;
    screen.id = "jage.dialog";
    screen.markup = "ui/menus/dialog.xml";
    screen.overlay = screen.modal = true;
    screen.default_focus = "answer-" + std::to_string(state->dialog.destructive || state->dialog.seconds ? state->dialog.cancel : 0);
    screen.prepare = [state](Document& doc) { return state->build(doc); };
    screen.frame = [state, &stack](Document& doc, float dt) {
        if (state->answered) { stack.pop(); return; }
        if (state->remaining <= 0) return;
        if (dt > 0) state->remaining -= static_cast<double>(dt);
        if (state->remaining <= 0) stack.back();
        else state->countdown(doc);
    };
    screen.completed = [state, finish = std::move(answer)] { if (finish) finish(state->result); };
    return stack.present(std::move(screen));
}

bool confirm(MenuStack& stack, Dialog dialog, std::function<void(bool)> answer) {
    if (dialog.answers.empty()) dialog.answers = {"jage.confirm", "jage.cancel"};
    if (dialog.answers.size() != 2) return false;
    dialog.cancel = 1;
    return choose(stack, std::move(dialog), [finish = std::move(answer)](int index) { if (finish) finish(index == 0); });
}

bool message(MenuStack& stack, Dialog dialog, Answer answer) {
    if (dialog.answers.empty()) dialog.answers = {"jage.ok"};
    if (dialog.answers.size() != 1) return false;
    dialog.cancel = -1;
    return choose(stack, std::move(dialog), std::move(answer));
}

}  // namespace jage::framework
