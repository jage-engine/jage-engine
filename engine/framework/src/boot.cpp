#include "jage/framework/session.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/window.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace jage::framework {
namespace {
using namespace jage;
using ui::Document;
using ui::Element;

std::string translated(Document& doc, const std::string& value) {
    return doc.localization()->has_term(value) ? doc.localization()->localize(value) : value;
}

struct Sequence : std::enable_shared_from_this<Sequence> {
    MenuStack& stack;
    std::vector<BootStep> steps;
    BootOptions options;
    std::size_t next = 0;
    double elapsed = 0;
    float opacity = 0;
    bool ending = false, accepted = false, changed = false, opened = false;
    int rotation = 0;
    std::string choice, problem;

    Sequence(MenuStack& menus, std::vector<BootStep> list, BootOptions config)
        : stack(menus), steps(std::move(list)), options(std::move(config)) {}

    const BootStep& step() const { return steps[next - 1]; }
    bool ready() const { return !ending && elapsed >= static_cast<double>(step().minimum); }
    void press() { if (step().skippable && ready()) ending = true; }

    bool build(Document& doc) {
        const auto& item = step();
        const bool language = item.kind == "language";
        const bool logo = !item.image.empty();
        auto* body = doc.find("body");
        auto* heading = doc.find("title");
        auto* image = doc.find("logo");
        auto* button = doc.find("continue");
        auto* languages = doc.find("languages");
        auto* stage = doc.find("stage");
        auto* icon = doc.find("icon");
        const std::pair<const char*, const Element*> parts[]{{"stage", stage}, {"icon", icon}, {"title", heading}, {"body", body},
                                                             {"logo", image}, {"continue", button}, {"languages", languages}};
        for (const auto& [name, part] : parts)
            if (!part) {
                problem = std::string("ui/menus/boot.xml has no element named ") + name;
                return false;
            }
        if (!doc.localization()) return false;
        stage->toggle_class("jage-boot--studio", item.kind == "studio");
        stage->toggle_class("jage-boot--logo", logo);
        if (item.kind != "autosave") icon->set_inline_property("display", "none");
        auto title = translated(doc, item.title);
        auto text = translated(doc, item.text);
        if (item.kind == "previous") {
            text = platform::application_name() + " " + text;
            if (!options.previous->log().empty()) text += "\n" + std::string(options.previous->log());
        }
        auto narration = title;
        if (!text.empty()) narration += (title.empty() ? "" : ". ") + text;
        if (title.empty()) heading->set_inline_property("display", "none");
        else heading->set_text(title);
        if (text.empty()) body->set_inline_property("display", "none");
        else body->set_text(text);
        if (logo) {
            narration = translated(doc, item.alt);
            image->set_attribute("src", item.image);
            image->set_attribute("alt", narration);
        } else image->set_inline_property("display", "none");
        if (language) {
            const auto names = doc.localization()->language_names();
            const auto codes = doc.localization()->languages();
            if (codes.size() < 2) { accepted = true; return false; }
            for (std::size_t i = 0; i < codes.size(); ++i) {
                auto option = ui::make_element("Button");
                option->set_name("language-" + codes[i]);
                option->add_class("jage-menu__button");
                option->set_text(names[i]);
                option->on_click = [this, code = codes[i]](Element&) {
                    if (ready()) { choice = code; ending = true; }
                };
                languages->add(std::move(option));
            }
        } else {
            languages->set_inline_property("display", "none");
            doc.root().on_pointer_bubble = [this](Element&, ui::PointerEventRef& e) {
                if (e.kind == "up" && e.button == 0) press();
            };
        }
        if (!item.skippable) button->set_inline_property("display", "none");
        else {
            button->set_attribute("loc", logo ? "jage.boot.skip" : "jage.boot.continue");
            button->on_click = [this](Element&) { press(); };
            button->set_enabled(ready());
        }
        doc.pull_localization();
        // A confirmed screen reader gets the page from the menu stack, so system speech stays quiet.
        if (options.narrate && !stack.reader_events.speaks_for_player() && !narration.empty())
            options.narrate(narration, doc.localization()->current_language());
        if (item.fade > 0) stage->set_inline_property("opacity", "0");
        return true;
    }

    void frame(Document& doc, float dt) {
        const auto& item = step();
        const bool reduced = doc.root().has_class("jage-reduced-motion");
        const auto fade = reduced ? 0.0f : item.fade;
        for (std::uint32_t i = 0; i < platform::kMaxGamepads; ++i)
            if (platform::gamepad_pressed(i, platform::GamepadButton::Start)) press();
        elapsed += static_cast<double>(std::max(dt, 0.0f));
        if (item.duration > 0 && elapsed >= static_cast<double>(item.duration)) ending = true;
        if (item.skippable) doc.find("continue")->set_enabled(ready());
        if (item.kind == "autosave") {
            const int angle = reduced ? 0 : static_cast<int>(std::fmod(elapsed, 1.0) * 4) * 90;
            if (angle != rotation) doc.find("icon")->set_inline_property("rotate", std::to_string(angle) + "deg");
            rotation = angle;
        }
        const auto delta = fade > 0 ? dt / fade : 1.0f;
        const auto alpha = std::clamp(opacity + (ending ? -delta : delta), 0.0f, 1.0f);
        if (opacity != alpha) doc.find("stage")->set_inline_property("opacity", std::to_string(alpha));
        opacity = alpha;
        if (!ending || opacity > 0) return;
        if (!choice.empty()) {
            (void)doc.localization()->set_language(choice);
            if (options.choose_language) options.choose_language(choice);
            else {
                platform::set_preference("jage.language", choice);
                changed = true;
            }
        }
        if (item.first) {
            platform::set_preference("jage.boot/" + item.id, "1");
            changed = true;
        }
        if (item.kind == "previous") options.previous->handled();
        accepted = true;
        stack.pop();
    }

    bool advance() {
        JAGE_PROFILE_ZONE("framework.boot", "framework");
        while (next < steps.size()) {
            ++next;
            const auto& item = step();
            if (item.first && platform::preference("jage.boot/" + item.id)) continue;
            if (item.kind == "language" && (options.language_chosen ? options.language_chosen() :
                !platform::preference("jage.language").value_or("").empty())) continue;
            elapsed = 0;
            opacity = 0;
            rotation = 0;
            ending = accepted = opened = false;
            choice.clear();
            problem.clear();
            ScreenDesc screen;
            screen.id = "jage.boot." + item.id;
            screen.markup = "ui/menus/boot.xml";
            screen.modal = true;
            screen.default_focus = "continue";
            screen.back = BackBehaviour::Ignore;
            auto self = shared_from_this();
            screen.prepare = [self](Document& doc) { return self->build(doc); };
            screen.handler = [self](ScreenEvent event, std::string_view, ScreenView view, std::uint64_t) {
                if (event == ScreenEvent::Created) self->opened = true;
                if (event == ScreenEvent::Back) { self->press(); return BackAnswer::Handled; }
                if (event == ScreenEvent::Enter && self->step().kind == "language")
                    view.document->focus(view.document->find("language-" + std::string(view.document->localization()->current_language())));
                return BackAnswer::Default;
            };
            screen.frame = [self](Document& doc, float dt) { self->frame(doc, dt); };
            screen.completed = [self] {
                if (self->accepted) self->advance();
                else if (!self->opened && self->options.failed) self->options.failed("jage.boot." + self->step().id, self->problem);
            };
            return stack.present(std::move(screen));
        }
        if (changed && !platform::save_preferences())
            core::emit(core::Severity::Warning, "framework", "Cannot save boot preferences");
        if (options.finished) options.finished();
        return true;
    }
};
}  // namespace

void narrate_boot(BootOptions& options, bool narrate) {
    if (!narrate) return;
    options.narrate = read_aloud;
}

bool run_boot(MenuStack& stack, std::vector<BootStep> steps, BootOptions options) {
    for (const auto& step : steps) if (step.kind == "previous") return false;
    if (options.previous && options.previous->pending()) {
        auto& step = steps.emplace_back();
        step.kind = step.id = "previous";
        step.title = "jage.boot.closed";
        step.text = "jage.boot.unexpected";
        step.fade = 0;
    }
    return std::make_shared<Sequence>(stack, std::move(steps), std::move(options))->advance();
}
}  // namespace jage::framework
