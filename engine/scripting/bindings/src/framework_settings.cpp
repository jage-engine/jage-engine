#include "internal.hpp"
#include <charconv>
#include "jage/core/diagnostics.hpp"
#include "jage/framework/runtime.hpp"
#include "jage/framework/standard_settings.hpp"
#include "jage/audio/audio.hpp"
#include "jage/text/localization.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::framework {
namespace {
namespace detail = jage::scripting::bindings::detail;

struct Session {
    bool checked = false;
    bool confirming = false, focused = false;
    int seconds = 0;
    std::unique_ptr<StandardSettings> standard;
    std::unique_ptr<Settings> registry;
    JageSettingFn listener = nullptr;
    std::map<std::string, InputTiming, std::less<>> timing;
};

Session& session() {
    static auto* s = new Session;
    return *s;
}

enum Event : std::uint32_t { Read, Changed, Applied, Refused, Declared };

void notify(Event event, std::string_view text) {
    if (const auto callback = session().listener) jage::scripting::managed_call(callback, event, text.data(), static_cast<std::uint32_t>(text.size()));
}

void report(Event event, std::string_view key) {
    if (!session().listener) return;
    if (const auto* row = session().registry->find(key)) notify(event, jage::core::json::write_line(describe(*row)));
}

bool open_window(std::string_view project, jage::platform::WindowId window, std::uint32_t& width,
                 std::uint32_t& height, std::string& error) {
    if (!jage::scripting::framework_enabled(std::string(project))) return true;
    jage::platform::ResolvedRoot root{std::string(project)};
    std::string path, json;
    if (!root.inside("assets/" + std::string(settings_path), path, error)) return false;
    if (jage::platform::exists(path) && !jage::platform::read_text(path, json)) { error = "cannot read settings.json"; return false; }
    if (json.starts_with("\xef\xbb\xbf")) json.erase(0, 3);
    StandardOptions options;
    options.window = window;
    options.width = width;
    options.height = height;
    StandardSettings standard(std::move(options));
    if (!standard.open_window(json, error)) return false;
    const DisplayChoice chosen = standard.display();
    if (chosen.width != 0 && (chosen.width != width || chosen.height != height)) width = height = 0;
    return true;
}

bool load(std::string& error) {
    auto& s = session();
    const auto& project = detail::host().project;
    if (s.checked || project.empty()) return true;
    s.checked = true;
    if (!jage::scripting::framework_enabled(std::string(project))) return true;
    std::vector<std::uint8_t> data;
    std::string json;
    if (detail::asset_read_by_path(settings_path, data)) {
        if (data.empty()) { error = "empty settings/settings.json"; return false; }
        json.assign(reinterpret_cast<const char*>(data.data()), data.size());
        if (json.starts_with("\xef\xbb\xbf")) json.erase(0, 3);
    }
    std::string product;
    if (detail::host().editor && !settings_product(project, product, error)) return false;
    auto registry = std::make_unique<Settings>(settings_profile(), std::move(product));
    StandardOptions options;
    options.project = project;
    options.editor = detail::host().editor;
    options.window = detail::host().window;
    options.opened = options.window != 0;
    options.quality = detail::game_quality();
    options.mixer = &jage::audio::engine();
    options.languages = detail::project_localization().get();
    s.standard = std::make_unique<StandardSettings>(std::move(options));
    if (!registry->install(json, error, s.standard.get())) return false;
    registry->on_changed({}, [](std::string_view key) { report(Changed, key); });
    registry->on_applied([](std::string_view key) { report(Applied, key); });
    registry->on_default([](std::string_view key) { report(Read, key); });
    s.registry = std::move(registry);
    return true;
}

void reset() {
    auto& s = session();
    s.listener = nullptr;
    if (s.registry && !s.registry->save()) jage::core::emit(jage::core::Severity::Error, "framework", "cannot save game settings");
    s = {};
}

enum Operation : std::uint32_t { Attach, Register, Inspect, Set, Reset, ApplyChanges, Revert, Pending, Save, Detach, KeepDisplay, DisplaySeconds, Bindings,
    Announce = 100, Signal, Handheld, ResetTiming, Held, Presses, Sample = 112 };

std::int32_t command(std::uint32_t op, const char* name, std::uint32_t size, const char* text, std::uint32_t length, JageSettingFn callback) {
    auto* r = settings();
    if (!r) return 0;
    const std::string_view key(name ? name : "", name ? size : 0);
    const std::string_view value(text ? text : "", text ? length : 0);
    std::string error;
    if (op >= Sample && op < Sample + 8) {
        double seconds = 0;
        if (!jage::core::json::read_number(value, seconds) || key.empty() || key.size() > 256) return 0;
        if (!r->visible("controls.hold_mash." + std::string(key)) && !r->visible("controls.toggle_hold." + std::string(key))) return 0;
        session().timing[std::string(key)].sample(*r, key, (op & 1u) != 0, (op & 2u) != 0, seconds, (op & 4u) != 0);
        return 1;
    }
    switch (op) {
    case Announce: announce(value); return 1;
    case Handheld: return r->handheld();
    case Signal: {
        const auto color = signal_color(*r, key);
        int result = -1;
        if (!color.empty()) std::from_chars(color.data() + 1, color.data() + color.size(), result, 16);
        return result;
    }
    case ResetTiming: session().timing.erase(std::string(key)); return 1;
    case Held:
    case Presses: {
        const auto it = session().timing.find(key);
        if (it == session().timing.end()) return 0;
        if (op == Held) return it->second.held();
        double window = 0;
        if (!value.empty() && !jage::core::json::read_number(value, window)) return 0;
        return it->second.presses(window);
    }
    case Attach: session().listener = callback; return 1;
    case Register:
        if (!r->declare(value, "C#", error)) break;
        [[fallthrough]];
    case Inspect:
        if (!r->find(key)) { error = "unknown setting"; break; }
        report(Read, key);
        return 1;
    case Set:
        if (r->set(key, value, error)) return 1;
        break;
    case Reset: r->reset(key); return 1;
    case ApplyChanges: return r->apply();
    case Revert: r->revert(); return 1;
    case Pending: return r->pending();
    case Save: return r->save();
    case KeepDisplay: return r->keep_display();
    case DisplaySeconds: return r->display_seconds();
    case Detach: session().listener = nullptr; return 1;
    case Bindings:
        for (const auto* row : r->rows())
            if (row->desc.kind == SettingKind::Binding) report(Declared, row->desc.key);
        return 1;
    default: return 0;
    }
    notify(Refused, error);
    return 0;
}

constexpr std::string_view confirmation = "jage.display.confirm";

BackAnswer display_event(ScreenEvent event, std::string_view, ScreenView view, std::uint64_t) {
    auto& s = session();
    if (!s.registry) return BackAnswer::Default;
    if (event == ScreenEvent::Exit || event == ScreenEvent::Covered) {
        s.confirming = false;
        if (s.registry->display_seconds()) s.registry->revert();
    } else if (event == ScreenEvent::Created && view.document) {
        s.confirming = true;
        s.seconds = 0;
        auto manager = detail::project_localization();
        const bool de = manager->current_language().starts_with("de");
        auto label = [&](const char* id, const char* english, const char* german) {
            const auto term = std::string("jage.framework.display.") + id;
            auto* element = view.document->find(id);
            if (element) element->set_text(manager->has_term(term) ? manager->localize(term) : de ? german : english);
            return element;
        };
        label("prompt", "Keep these display settings?", "Diese Anzeigeeinstellungen beibehalten?");
        if (auto* keep = label("keep", "Keep", "Beibehalten"))
            keep->on_click = [](jage::ui::Element&) {
                if (auto& registry = session().registry; registry && !registry->keep_display())
                    jage::core::emit(jage::core::Severity::Error, "framework", "cannot save display choices");
            };
        if (auto* revert = label("revert", "Revert", "Zurücksetzen"))
            revert->on_click = [](jage::ui::Element&) { if (session().registry) session().registry->revert(); };
    }
    return BackAnswer::Default;
}

void frame(float dt) {
    auto& s = session();
    if (!s.registry) return;
    const bool focused = detail::host().focused == 1;
    if (focused && !s.focused) s.standard->refresh_rate();
    s.focused = focused;
    s.registry->frame(static_cast<double>(dt));
    const int seconds = s.registry->display_seconds();
    auto* stack = menus();
    if (!stack) return;
    if (auto* doc = stack->view().document)
        doc->root().toggle_class("jage-reduced-motion", s.standard->reduced_motion());
    if (!seconds) {
        if (stack->top() == confirmation) stack->pop();
        return;
    }
    if (!s.confirming) {
        if (!stack->find(confirmation)) {
            ScreenDesc desc;
            desc.id = confirmation;
            desc.default_focus = "revert";
            desc.modal = desc.overlay = true;
            desc.markup = "jage:display-confirm";
            desc.handler = &display_event;
            stack->register_screen(std::move(desc));
        }
        if (!stack->push(confirmation)) { s.registry->revert(); return; }
    }
    if (seconds == s.seconds || stack->top() != confirmation) return;
    s.seconds = seconds;
    if (auto* doc = stack->view().document)
        if (auto* label = doc->find("countdown")) label->set_text(std::to_string(seconds));
}

struct InstallSettings {
    InstallSettings() {
        detail::setting_hooks() = {&command, &load, &open_window, &frame, [] { return session().standard ? session().standard->controls().rumble_gain() : 1.0f; }, &reset};
        jage::scripting::on_code_left(&reset);
        set_settings_session([] { return detail::host().playing ? settings() : nullptr; });
    }
} install_settings;
}  // namespace

Settings* settings() {
    std::string error;
    if (!load(error)) jage::core::emit(jage::core::Severity::Error, "framework", error);
    return session().registry.get();
}
}  // namespace jage::framework
