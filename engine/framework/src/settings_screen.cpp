#include "screen_controls.hpp"
#include "jage/framework/dialogs.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ui/choices.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

namespace jage::framework {
namespace {
using jage::ui::append_choice;
using jage::ui::Document;
using jage::ui::Element;
constexpr std::array types{"Toggle", "Dropdown", "Slider", "TextField", "TextField"};
constexpr std::array files{"bool.xml", "choice.xml", "range.xml", "binding.xml", "text.xml"};

// a binding is a text field for a control path, or a button that a presenter fills and listens for
bool fits(const Element& control, SettingKind kind) {
    return control.type() == types[static_cast<std::size_t>(kind)] || (kind == SettingKind::Binding && control.type() == "Button");
}

// What a row's page holds that the engine leaves out: one warning for a place, however often the screen opens.
void warn_row_page(const std::string& path, const jage::ui::MarkupDocument& page) {
    static auto* told = new std::set<std::string>;
    for (const auto& issue : page.issues) {
        const auto text = path + ":" + std::to_string(issue.line) + ": " + issue.message;
        if (told->insert(text).second) jage::core::emit(jage::core::Severity::Warning, "ui", text);
    }
}

void show(Element& element, bool visible) {
    if (visible) element.remove_inline_property("display");
    else element.set_inline_property("display", "none");
}

const Setting* bound(const Settings& registry, const Element& control) {
    const auto it = control.attributes().find("data-jage-setting");
    if (it == control.attributes().end() || control.password()) return nullptr;
    const auto* row = registry.find(it->second);
    return row && row->visible && fits(control, row->desc.kind) ? row : nullptr;
}

void sync(Element& element, const Setting& row, bool force = false) {
    const auto& d = row.desc;
    auto& doc = *element.document();
    if (d.kind == SettingKind::Bool) {
        const auto on = std::get<bool>(row.value);
        if (element.checked() != on) element.set_checked(on);
    } else if (d.kind == SettingKind::Choice) {
        const auto index = static_cast<std::size_t>(std::get<std::int64_t>(row.value));
        if (element.selected_index() != index) element.set_selected_index(index);
        auto* language = doc.localization();
        const auto revision = language ? std::to_string(language->version()) : "0";
        if (element.attribute("data-jage-locale") != revision) {
            std::string choices;
            for (const auto& item : d.choices) {
                const auto own = d.key + "." + item.value;
                if (language && language->has_term(item.term)) append_choice(choices, language->localize(item.term));
                else if (language && language->has_term(own)) append_choice(choices, language->localize(own));
                else append_choice(choices, item.term.starts_with(d.key + ".") ? item.value : item.term);
            }
            element.set_attribute("choices", choices);
            element.set_attribute("data-jage-locale", revision);
            element.mark_layout_dirty();
        }
    } else if (d.kind == SettingKind::Range) {
        const double value = std::get<double>(row.value);
        if (element.value() != value) element.set_value(value);
    } else if (element.type() == "Button") {
        const auto& path = std::get<std::string>(row.value);
        if (element.attribute("data-jage-path") != path) element.set_attribute("data-jage-path", path);
    } else if (force || doc.focused() != &element) {
        const auto& text = std::get<std::string>(row.value);
        if (text != element.text()) element.set_text(text);
    }
    if (!element.parent()) return;
    if (!d.colors.empty()) {
        const auto& id = d.choices[element.selected_index()].value;
        const auto it = d.colors.find(id);
        if (auto* swatch = element.parent()->find("swatch." + d.key.substr(21)); swatch && it != d.colors.end())
            swatch->set_inline_property("background-color", it->second);
    }
    if (auto* value = element.parent()->find("value." + d.key)) {
        const auto text = d.kind == SettingKind::Bool && doc.localization() ? doc.localization()->localize(element.checked() ? "jage.settings.on" : "jage.settings.off")
                                                       : setting_text(d, row.value) + d.unit;
        if (value->text() != text) value->set_text(text);
    }
}

std::string translated(Document& doc, std::string_view key) {
    return doc.localization()->has_term(key) ? doc.localization()->localize(key) : std::string(key);
}

void preview(Document& doc, const Settings& registry) {
    auto* label = doc.find("subtitle-preview");
    if (!label) return;
    const auto style = subtitle_style(registry);
    std::string line = style.speaker ? translated(doc, "jage.subtitle.speaker") + ": " : "";
    line += translated(doc, "jage.subtitle.sample");
    if (style.captions) line += " " + translated(doc, "jage.subtitle.sound");
    if (label->text() != line) label->set_text(line);
    label->set_inline_property("font-size", jage::core::json::shortest_number(22 * style.scale * std::max(1.0, static_cast<double>(doc.height()) / 1080.0)) + "px");
    label->set_inline_property("color", style.color);
    constexpr char hex[] = "0123456789abcdef";
    const auto alpha = (style.opacity * 255 + 50) / 100;
    label->set_inline_property("background-color", std::string("#000000") + hex[alpha / 16] + hex[alpha % 16]);
}

void toggle_mute(Settings& registry, const std::string& key) {
    const auto* value = registry.get(key);
    std::string error;
    if (value && std::get_if<bool>(value)) (void)registry.set_value(key, !std::get<bool>(*value), error);
}

struct Page {
    MenuStack& stack;
    Settings& registry;
    std::string group;
    enum class Action { None, Apply, Group, All };
    Action action = Action::None;
    std::vector<std::string> groups;
    std::vector<const Setting*> rows;
    std::string hint, hovered;
    const Setting* hinted = nullptr;
    std::vector<const Setting*> conditional;

    void availability(Document& doc) const {
        for (const auto* row : conditional) {
            const auto info = describe(*row);
            const auto* flag = info.find("enabled");
            const bool active = !flag || flag->as_bool();
            const auto& d = row->desc;
            auto& control = *doc.find(d.key);
            if (control.enabled() == active) continue;
            control.set_enabled(active);
            if (auto* note = doc.find("note." + d.key)) {
                note->set_attribute("loc", active ? "jage.settings.restart" : info.find("hint")->as_string());
                show(*note, !active || d.apply == Apply::AtRestart);
            }
            doc.pull_localization();
        }
    }

    void select(Document& doc, const std::string& id) {
        group = id;
        hovered.clear();
        if (auto* sample = doc.find("subtitle-preview")) show(*sample, id == "subtitles");
        for (const auto& name : groups)
            doc.find("tab." + name)->toggle_class("jage-settings__tab--active", id == name);
        for (const auto* row : rows)
            show(*doc.find("row." + row->desc.key), row->desc.group == id);
        auto& scroll = *doc.find("rows");
        scroll.box().scroll_y = 0;
        scroll.mark_layout_dirty();
    }

    void navigate(Document& doc, jage::ui::NavigationEvent& event) {
        using Direction = jage::ui::NavigationDirection;
        if (event.kind != jage::ui::NavigationEvent::Kind::Move || event.prevented || groups.empty()) return;
        const bool down = event.direction == Direction::Down;
        if (!down && event.direction != Direction::Up) return;
        auto* from = event.target;
        const bool tab = from->attribute("navigation") == "tab";
        auto* previous = doc.find("tab." + group);
        if (tab && !down) return;
        if (!tab && !bound(registry, *from)) {
            if (down) return;
            const auto* above = doc.navigation_neighbour(*from, Direction::Up);
            if (above && above->parent() == from->parent()) return;
        }
        Element* to = nullptr;
        for (const auto* row : rows) {
            if (row->desc.group != group) continue;
            auto* next = doc.find(row->desc.key);
            if (!next->enabled()) continue;
            if (down && (tab || previous == from)) { to = next; break; }
            if (!down && next == from) { to = previous; break; }
            previous = next;
        }
        if (!to) to = down ? doc.find("back") : previous;
        doc.focus(to);
        event.prevented = event.stopped = true;
    }

    static void reveal(Element& view, const Element& item) {
        const auto& viewport = view.box().world;
        const auto& bounds = item.box().world;
        const float delta = bounds.y - viewport.y;
        if (delta < 0) view.document()->scroll_by(view, delta);
        else if (delta + bounds.height > viewport.height) view.document()->scroll_by(view, delta + bounds.height - viewport.height);
    }

    void steps(Element& control, const Setting& row) {
        using namespace jage::ui;
        control.on_pointer_trickle = [this, &row, start = Point{}, finger = std::optional<std::uint32_t>{}]
                (Element& el, PointerEventRef& event) mutable {
            if (event.prevented || !el.enabled() || el.document() != stack.view().document) return;
            const bool right = event.button == static_cast<int>(PointerButton::Right);
            if (event.kind == "down") {
                if (right || event.button == static_cast<int>(PointerButton::Left)) {
                    finger = event.pointer_id;
                    start = {event.x, event.y};
                }
                if (!right) return;
            } else if (event.kind != "up" || right || finger != event.pointer_id) return;
            finger.reset();
            const auto& box = el.box().world;
            const float dx = event.x - start.x, dy = event.y - start.y;
            if (std::abs(dy) > 8 && std::abs(dy) > std::abs(dx)) return;
            const bool forward = !right && (std::abs(dx) > 12 ? dx > 0 : event.x > box.x + box.width * 0.5f);
            const auto index = std::get<std::int64_t>(row.value);
            const auto last = static_cast<std::int64_t>(row.desc.choices.size()) - 1;
            const auto next = std::clamp(index + (forward ? 1 : -1), std::int64_t{0}, last);
            event.stopped = event.prevented = true;
            el.document()->focus(&el);
            std::string error;
            if (next != index && registry.set_value(row.desc.key, next, error)) {
                sync(el, row);
                stack.feedback.request(Cue::Tick, {}, &el);
            }
        };
    }

    bool build(Document& doc) {
        if (!doc.localization()) return false;
        auto* tabs = doc.find("tabs");
        auto* content = doc.find("rows");
        if (!tabs || !content || !doc.find("apply") || !doc.find("restore-group") || !doc.find("restore-all") ||
            !doc.find("hint") || !doc.find("back")) return false;
        rows = registry.rows();
        std::erase_if(rows, [&](const Setting* row) {
            return row->desc.key.starts_with("audio.mute.") && registry.visible("audio.volume." + row->desc.key.substr(11));
        });
        std::map<SettingKind, jage::ui::MarkupDocument> templates;
        for (const auto* row : rows) {
            const auto& d = row->desc;
            if (describe(*row).find("enabled")) conditional.push_back(row);
            if (groups.empty() || groups.back() != d.group) {
                groups.push_back(d.group);
                auto tab = jage::ui::make_element("Button");
                tab->set_name("tab." + d.group);
                tab->add_class("jage-menu__button");
                tab->set_attribute("navigation", "tab");
                const auto term = "jage.group." + d.group;
                tab->set_attribute("loc", doc.localization()->has_term(term) ? term : d.group);
                tab->on_click = [this, id = d.group](Element& el) { select(*el.document(), id); };
                tab->on_focus = [this, tabs, id = d.group](Element& el) {
                    if (group != id) select(*el.document(), id);
                    reveal(*tabs, el);
                };
                tabs->add(std::move(tab));
            }
            const bool listens = d.kind == SettingKind::Binding && stack.listening_rows;
            auto& shape = templates[d.kind];
            if (!shape.root) {
                const auto path = std::string("ui/menus/") + (listens ? "binding-key.xml" : files[static_cast<std::size_t>(d.kind)]);
                std::string xml;
                if (!stack.reader() || !stack.reader()(path, xml)) xml = menu_asset(path);
                const bool whole = jage::ui::parse_markup(xml, shape, path);
                warn_row_page(path, shape);
                if (!whole || shape.root->child_count() != 1) return false;
            }
            std::unordered_map<const Element*, Element*> copies;
            auto body = shape.root->child(0)->clone(copies);
            auto* control = body->find("control");
            auto* label = body->find("label");
            if (!control || !label || !fits(*control, d.kind)) return false;
            body->set_name("row." + d.key);
            label->set_name("label." + d.key);
            if (d.key.starts_with("controls.hold_mash.") || d.key.starts_with("controls.toggle_hold.")) {
                const auto prefix = d.key.substr(0, d.key.find('.', 9));
                label->set_text(translated(doc, d.label) + ": " + translated(doc, prefix));
            } else if (doc.localization()->has_term(d.label)) label->set_attribute("loc", d.label);
            else label->set_text(d.label);
            if (!d.colors.empty()) {
                auto swatch = jage::ui::make_element("VisualElement");
                swatch->set_name("swatch." + d.key.substr(21));
                swatch->set_inline_style("width: 26px; height: 26px; margin: 4px; border-width: 1px; border-color: white;");
                body->add(std::move(swatch));
            }
            if (!d.descriptions.empty()) {
                for (auto* item : {label, control}) item->on_hover = [this, key = d.key](Element&, bool over) {
                    hovered = over ? key : std::string{};
                };
            }
            if (d.key.starts_with("audio.volume.")) {
                const auto mute = "audio.mute." + d.key.substr(13);
                if (registry.visible(mute)) {
                    label->set_picking(true);
                    label->on_click = [this, mute](Element&) { toggle_mute(registry, mute); };
                    control->on_navigation = [this, mute](Element& el, jage::ui::NavigationEvent& event) {
                        if (el.enabled() && event.kind == jage::ui::NavigationEvent::Kind::Submit && !event.prevented) {
                            toggle_mute(registry, mute);
                            event.prevented = event.stopped = true;
                        }
                    };
                }
            }
            if (d.kind == SettingKind::Choice) steps(*control, *row);
            control->set_name(d.key);
            control->on_focus = [content, item = body.get()](Element&) { reveal(*content, *item); };
            control->set_attribute("bind", "settings:" + d.key);
            if (auto* note = body->find("note")) {
                note->set_name("note." + d.key);
                show(*note, d.apply == Apply::AtRestart);
            }
            if (auto* value = body->find("value")) value->set_name("value." + d.key);
            content->add(std::move(body));
        }
        if (std::ranges::find(groups, "subtitles") != groups.end()) {
            auto sample = jage::ui::make_element("Label");
            sample->set_name("subtitle-preview");
            sample->set_inline_style("white-space: normal; padding: 6px;");
            content->add(std::move(sample));
            preview(doc, registry);
        }
        if (!groups.empty()) {
            select(doc, std::ranges::find(groups, group) == groups.end() ? groups.front() : group);
        } else {
            show(*tabs, false);
            show(*doc.find("restore-group"), false);
            show(*doc.find("restore-all"), false);
            doc.find("hint")->set_attribute("loc", "jage.settings.empty");
        }
        availability(doc);
        doc.root().on_navigation_trickle = [this](Element& el, jage::ui::NavigationEvent& event) { navigate(*el.document(), event); };
        show(*doc.find("apply"), registry.pending());
        doc.find("apply")->on_click = [this](Element&) { action = Action::Apply; };
        doc.find("restore-group")->on_click = [this](Element&) { action = Action::Group; };
        doc.find("restore-all")->on_click = [this](Element&) { action = Action::All; };
        doc.pull_localization();
        return true;
    }

    void update(Document& doc) {
        const auto requested = std::exchange(action, Action::None);
        if (requested == Action::Apply && !registry.apply()) {
            stack.feedback.request(Cue::Error, {});
            Dialog error;
            error.title = "jage.settings.save_failed";
            message(stack, std::move(error));
        }
        if (requested == Action::Group || requested == Action::All) {
            const bool all = requested == Action::All;
            Dialog question;
            question.title = all ? "jage.settings.ask_all" : "jage.settings.ask";
            question.destructive = true;
            confirm(stack, std::move(question), [target = &registry, filter = all ? std::string() : group](bool yes) {
                if (yes) target->reset(filter);
            });
        }
        auto& apply = *doc.find("apply");
        const bool pending = registry.pending();
        if (!pending && doc.focused() == &apply) doc.focus(doc.find("back"));
        show(apply, pending);
        if (rows.empty()) return;
        availability(doc);
        if (group == "subtitles") preview(doc, registry);
        const auto* row = !hovered.empty() && !doc.focus_visible() ? registry.find(hovered) :
            doc.focused() ? bound(registry, *doc.focused()) : nullptr;
        // a presenter's message stays while it listens, afterwards until the player moves to another row
        auto& label = *doc.find("hint");
        const auto status = label.attribute("data-jage-status");
        if (status == "listening" || status == "shown") {
            if (status == "shown") label.set_attribute("data-jage-status", "kept");
            hinted = row;  // also for a row that got the focus with the press that wrote the message
            return;
        }
        if (!status.empty() && row == hinted) return;
        hinted = row;
        const std::string_view next = row ? setting_hint(*row) : std::string_view{};
        if (hint != next || !status.empty()) {
            hint = next;
            label.set_attribute("data-jage-status", "");
            label.set_attribute("loc", doc.localization()->has_term(hint) ? hint : "");
            label.set_text(translated(doc, hint));
        }
    }
};
}  // namespace

bool open_settings(MenuStack& stack, std::string_view group) {
    JAGE_PROFILE_ZONE("framework.settings_screen", "framework");
    if (!stack.registry()) return false;
    auto page = std::make_shared<Page>(stack, *stack.registry(), std::string(group));
    ScreenDesc screen;
    screen.id = "jage.settings";
    screen.markup = "ui/menus/settings.xml";
    screen.default_focus = "tab." + std::string(group);
    screen.prepare = [page](Document& doc) { return page->build(doc); };
    screen.frame = [page](Document& doc, float) { page->update(doc); };
    screen.handler = [page](ScreenEvent event, std::string_view, ScreenView, std::uint64_t) {
        if (event == ScreenEvent::Exit) page->registry.revert();
        return BackAnswer::Default;
    };
    return stack.present(std::move(screen));
}

bool bind_controls(MenuStack& stack, Document& doc) {
    if (!stack.registry()) return false;
    bool any = false;
    doc.root().visit([&](Element& el) {
        const auto path = el.attribute("bind");
        if (!path.starts_with("settings:")) return;
        const auto key = path.substr(9);
        el.set_attribute("bind", "");
        const auto* row = stack.registry()->find(key);
        if (!row || !row->visible || el.password() || !fits(el, row->desc.kind)) {
            el.set_enabled(false);
            show(el, false);
            return;
        }
        el.set_attribute("data-jage-setting", key);
        const auto& d = row->desc;
        if (d.kind == SettingKind::Range) {
            el.set_attribute("low", jage::core::json::shortest_number(d.min));
            el.set_attribute("high", jage::core::json::shortest_number(d.max));
            el.set_attribute("step", jage::core::json::shortest_number(d.step));
        }
        if ((d.kind == SettingKind::Binding && el.type() != "Button") || d.kind == SettingKind::Text) el.set_attribute("is-delayed", "true");
        if (d.kind == SettingKind::Text && d.max_length > 0) el.set_attribute("max-length", std::to_string(d.max_length));
        sync(el, *row, true);
        any = true;
    });
    return any;
}

void refresh_controls(MenuStack& stack, Document& doc) {
    if (!stack.registry()) return;
    doc.root().visit([&](Element& el) {
        if (const auto* row = bound(*stack.registry(), el)) {
            sync(el, *row);
            if (row->desc.key.starts_with("audio.volume.")) {
                const auto* mute = stack.registry()->get("audio.mute." + row->desc.key.substr(13));
                if (mute && std::get_if<bool>(mute) && std::get<bool>(*mute) && el.parent())
                    if (auto* value = el.parent()->find("value." + row->desc.key))
                        value->set_text(translated(doc, "jage.reader.muted"));
            }
        }
    });
}

bool edit_control(MenuStack& stack, Element& control) {
    auto* registry = stack.registry();
    const auto* row = registry ? bound(*registry, control) : nullptr;
    if (!row) return true;
    const auto& d = row->desc;
    SettingValue next;
    switch (d.kind) {
    case SettingKind::Bool: next = control.checked(); break;
    case SettingKind::Choice: next = static_cast<std::int64_t>(control.selected_index()); break;
    case SettingKind::Range: {
        const double index = std::round((control.value() - d.min) / d.step);
        next = std::clamp(d.min + index * d.step, d.min, d.max);
        break;
    }
    case SettingKind::Binding:
        if (control.type() == "Button") return false;
        next = control.text();
        break;
    case SettingKind::Text: next = control.text(); break;
    }
    if (d.key.starts_with("audio.volume.")) {
        const auto mute = "audio.mute." + d.key.substr(13);
        std::string ignored;
        if (registry->visible(mute)) (void)registry->set_value(mute, false, ignored);
    }
    const bool changed = next != row->value;
    std::string error;
    const bool ok = registry->set_value(d.key, std::move(next), error);
    if (!ok) {
        stack.feedback.request(Cue::Error, {}, &control);
        jage::core::emit(jage::core::Severity::Warning, "framework", d.key + ": " + error);
    }
    sync(control, *row, true);
    return ok && changed;
}

}  // namespace jage::framework
