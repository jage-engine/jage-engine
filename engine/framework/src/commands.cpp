#include "jage/framework/menu_stack.hpp"
#include "jage/framework/privacy.hpp"
#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"
#include "jage/framework/credits.hpp"
#include "jage/framework/hints.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"

#include <algorithm>
#include <cstring>
#include <charconv>
#include <cstdio>
#include <set>

namespace jage::framework {
namespace {
bool run_steam_keyboard_scenario(std::string_view scenario);
bool steam_keyboard_probe();

int steam(std::span<const std::string_view> args) {
    constexpr std::string_view lobby_cases[]{"create", "invite", "join", "transfer", "kick", "data", "chat", "presence"};
    constexpr std::string_view keyboard_cases[]{"submit", "cancel", "password", "fallback"};
    const bool is_lobby = args.size() == 2 && args[0] == "lobby" && std::ranges::find(lobby_cases, args[1]) != std::end(lobby_cases);
    const bool is_keyboard = args.size() == 2 && args[0] == "keyboard" && std::ranges::find(keyboard_cases, args[1]) != std::end(keyboard_cases);
    if (!is_lobby && !is_keyboard) return 2;
    std::string path, error;
    if (!jage::platform::get_env("JAGE_STEAM_PLUGIN", path) || !jage::platform::is_absolute(path)) {
        if (is_keyboard) {
            const bool ok = run_steam_keyboard_scenario(args[1]);
            std::printf(R"({"scenario":"%.*s","seam":"provider","passed":%s})" "\n",
                        static_cast<int>(args[1].size()), args[1].data(), ok ? "true" : "false");
            return ok ? 0 : 1;
        }
        jage::core::emit(jage::core::Severity::Error, "steam", "Set JAGE_STEAM_PLUGIN to the absolute path of the Steam module");
        return 1;
    }
    jage::platform::Library module;
    if (!module.open(path, error)) {
        jage::core::emit(jage::core::Severity::Error, "steam", error);
        return 1;
    }
    const char* symbol = is_lobby ? "jage_lobby_test" : "jage_keyboard_test";
    auto* entry = module.symbol(symbol);
    if (!entry) {
        jage::core::emit(jage::core::Severity::Error, "steam", std::string("Missing ") + symbol + " in the Steam module");
        return 1;
    }
    bool (*run)(const char*) = nullptr;
    static_assert(sizeof(run) == sizeof(entry));
    std::memcpy(&run, &entry, sizeof(run));
    const std::string scenario(args[1]);
    const bool ok = run(scenario.c_str());
    std::printf(R"({"scenario":"%s","passed":%s})" "\n", scenario.c_str(), ok ? "true" : "false");
    return ok ? 0 : 1;
}

bool extent(std::string_view text, int& value) {
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 && value <= 32768;
}

bool check(jage::ui::Document& doc, const ScreenDesc& desc) {
    std::set<const jage::ui::Element*> reachable;
    doc.focus(desc.default_focus.empty() ? nullptr : doc.find(desc.default_focus));
    if (!doc.focused()) doc.focus_next();
    std::vector<jage::ui::Element*> pending;
    if (doc.focused()) pending.push_back(doc.focused());
    using Direction = jage::ui::NavigationDirection;
    while (!pending.empty()) {
        auto* current = pending.back();
        pending.pop_back();
        if (!reachable.insert(current).second) continue;
        for (auto direction : {Direction::Left, Direction::Up, Direction::Right, Direction::Down})
            if (auto* next = doc.navigation_neighbour(*current, direction)) pending.push_back(next);
    }
    bool ok = true;
    if (!desc.default_focus.empty() && !reachable.contains(doc.find(desc.default_focus))) {
        std::printf("%s: missing or unreachable default focus %s\n", desc.id.c_str(), desc.default_focus.c_str());
        ok = false;
    }
    doc.root().visit([&](jage::ui::Element& element) {
        if (element.enabled() && element.focusable() && !reachable.contains(&element)) {
            std::printf("%s: unreachable focusable %s\n", desc.id.c_str(), element.name().c_str());
            ok = false;
        }
        jage::text::LookupOptions lookup;
        lookup.not_found_as_empty = true;
        auto check_term = [&](std::string_view term) {
            if (term.empty() || !doc.localization()->localize(term, lookup).empty()) return;
            std::printf("%s: missing text %s\n", desc.id.c_str(), std::string(term).c_str());
            ok = false;
        };
        check_term(element.attribute("loc"));
        const auto choices = element.attribute("loc-choices");
        std::string_view remaining(choices);
        while (!remaining.empty()) {
            const auto next = remaining.find(',');
            check_term(remaining.substr(0, next));
            if (next == remaining.npos) break;
            remaining.remove_prefix(next + 1);
        }
    });
    return ok;
}

int command(std::span<const std::string_view> args) {
    if (args.empty()) return 2;
    const auto op = args.front();
    const bool dump = op == "dump";
    if ((!dump && op != "list" && op != "validate") || (dump && args.size() < 2)) return 2;
    std::string project = ".", locale, profile;
    int width = 1280, height = 720;
    for (std::size_t i = dump ? 2 : 1; i < args.size(); i += 2) {
        if (i + 1 == args.size()) return 2;
        const auto flag = args[i], value = args[i + 1];
        if (flag == "--project") project = value;
        else if (flag == "--locale") locale = value;
        else if (flag == "--profile") profile = value;
        else if (flag == "--size") {
            const auto x = value.find('x');
            if (x == value.npos || !extent(value.substr(0, x), width) || !extent(value.substr(x + 1), height)) return 2;
        } else return 2;
    }
    const jage::platform::ResolvedRoot root(jage::platform::join(project, "assets"));
    std::string error, json;
    auto read = [&](std::string_view path, std::string& out) {
        std::string file;
        return root.inside(path, file, error) && jage::platform::read_text(file, out);
    };
    MenuManifest manifest;
    if (!read(menu_manifest_path, json) || !read_manifest(json, manifest, error)) {
        std::printf("ui/menus/menus.json: %s\n", error.empty() ? "cannot read manifest" : error.c_str());
        return 1;
    }
    if (op == "list") {
        for (const auto& screen : manifest.screens) std::printf("%s\t%s\n", screen.id.c_str(), screen.markup.c_str());
        return 0;
    }
    auto language = std::make_shared<jage::text::LocalizationManager>();
    const auto folder = jage::platform::join(project, "localization");
    std::vector<jage::platform::FileInfo> files;
    auto add_source = [&](const std::string& path) {
        if (!jage::platform::exists(jage::platform::join(path, "source.json"))) return true;
        auto source = std::make_shared<jage::text::LocalizationSource>();
        if (!source->load(path, error)) { std::printf("%s: %s\n", path.c_str(), error.c_str()); return false; }
        language->add_source(source);
        return true;
    };
    if (!add_source(folder)) return 1;
    if (jage::platform::list_directory(folder, files))
        for (const auto& file : files)
            if (file.directory && !file.link && !add_source(jage::platform::join(folder, file.name))) return 1;
    if (!menu_terms(*language)) return 1;
    if (locale.empty()) language->select_initial_language();
    else (void)language->set_language(locale);
    bool ok = true;
    if (!dump) {
        for (const auto& step : manifest.boot) {
            if (step.image.empty()) continue;
            std::string file;
            if (!root.inside(step.image, file, error) || !jage::platform::exists(file)) {
                std::printf("boot %s: missing image %s\n", step.id.c_str(), step.image.c_str());
                ok = false;
            }
        }
    }
    const auto own = manifest.screens.size();
    manifest.screens.push_back(credits_screen());
    std::set<std::string> told;
    for (const auto& screen : manifest.screens) {
        if (dump && screen.id != args[1]) continue;
        jage::ui::Document doc;
        doc.set_size(static_cast<float>(width), static_cast<float>(height));
        doc.set_localization(language);
        doc.set_ui_profile(profile);
        if (!locale.empty()) doc.set_media_locale(locale);
        if (!load_screen(screen, manifest.theme, read, doc, error)) {
            std::printf("%s: %s\n", screen.id.c_str(), error.c_str());
            if (dump) return 1;
            ok = false;
            continue;
        }
        (void)doc.update(0);
        if (dump) { std::printf("%s\n", doc.dump().c_str()); return 0; }
        for (const auto& issue : doc.issues()) {
            const auto line = issue.source + ":" + std::to_string(issue.line) + ": " + issue.message;
            if (told.insert(line).second) std::printf("%s\n", line.c_str());
            ok = false;
        }
        if (!check(doc, screen)) ok = false;
    }
    if (dump) { std::printf("unknown screen: %s\n", std::string(args[1]).c_str()); return 1; }
    if (ok) std::printf("%zu screens valid\n", own);
    return ok ? 0 : 1;
}

bool controls_probe() {
    jage::ui::Document doc;
    ScreenDesc desc;
    desc.markup = controls_path;
    std::string error;
    if (!load_screen(desc, {}, [](std::string_view, std::string&) { return false; }, doc, error)) return false;
    (void)doc.update();
    return doc.issues().empty() && doc.find("jage-actions") && doc.find("jage-confirm") && doc.find("jage-back");
}

bool run_steam_keyboard_scenario(std::string_view scenario) {
    PauseRequests pause;
    PlatformServices services;
    bool open = false, answered = false, allow_open = true;
    TextInputRequest seen{};
    TextInputReply pending{};
    SteamGateway gw;
    gw.text_input.handheld = [] { return true; };
    gw.text_input.show = [&](const TextInputRequest& req) {
        if (!allow_open) return false;
        seen = req;
        open = true;
        answered = false;
        return true;
    };
    gw.text_input.poll = [&](TextInputReply& out) {
        if (!open || !answered) return false;
        open = false;
        out = pending;
        return true;
    };
    gw.text_input.dismiss = [&] { open = false; };
    services.steam(std::move(gw));

    jage::ui::Document doc;
    if (!doc.load_markup(R"(<UI><TextField name="name" text="Init" placeholder="Captain" bind="captain"/><NumberField name="gold" value="5" low="0" high="100" decimal-places="1" bind="gold"/><TextField name="secret" password="true" text="keep"/></UI>)"))
        return false;
    auto source = std::make_shared<jage::ui::JsonSource>(jage::core::json::Object{{"captain", "Init"}, {"gold", 5.0}});
    doc.set_data_source(source);
    doc.set_size(400, 200);
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    stack.bind(&services);
    int fallbacks = 0;
    stack.on_text_input_fallback = [&](jage::ui::Document&, jage::ui::Element&) { ++fallbacks; };
    ScreenDesc desc;
    desc.id = "entry";
    desc.markup = "entry.xml";
    desc.default_focus = "name";
    if (!stack.register_screen(desc) || !stack.push("entry") || !open || seen.initial != "Init") return false;

    if (scenario == "submit") {
        pending = {true, "Drake"};
        answered = true;
        stack.update(0.016f);
        if (open || doc.find("name")->text() != "Drake" || doc.focused() != doc.find("name")) return false;
        jage::core::json::Value bound;
        if (!source->get("captain", bound) || bound.as_string() != "Drake") return false;
        doc.focus(doc.find("gold"));
        if (!open) return false;
        pending = {true, "42.5"};
        answered = true;
        stack.update(0.016f);
        doc.focus(doc.find("name"));
        return open && doc.find("gold")->value() == 42.5 && source->get("gold", bound) && bound.as_double() == 42.5;
    }
    if (scenario == "cancel") {
        pending = {false, "ignored"};
        answered = true;
        stack.update(0.016f);
        if (open || doc.find("name")->text() != "Init" || doc.focused() != doc.find("name")) return false;
        jage::ui::KeyEvent enter;
        enter.key = jage::ui::Key::Enter;
        enter.offered = enter.from_gamepad = true;  // a keyboard's own Enter confirms the field and asks for none
        return doc.key_down(enter) && open;
    }
    if (scenario == "password") {
        doc.focus(doc.find("secret"));
        if (!open || seen.mode != TextInputMode::Password || !seen.initial.empty()) return false;
        pending = {false, "ignored"};
        answered = true;
        stack.update(0.016f);
        return !open && doc.find("secret")->text() == "keep" && doc.focused() == doc.find("secret");
    }
    if (scenario == "fallback") {
        pending = {false, ""};
        answered = true;
        stack.update(0.016f);
        allow_open = false;
        return stack.request_text_input() == PlatformResult::NotSupported && fallbacks == 1 && doc.focused() == doc.find("name");
    }
    return false;
}

bool steam_keyboard_probe() {
    for (std::string_view scenario : {"submit", "cancel", "password", "fallback"})
        if (!run_steam_keyboard_scenario(scenario)) return false;
    return true;
}
bool probe() {
    PauseRequests pause;
    jage::ui::Document doc;
    if (!doc.load_markup(R"(<UI><Button name="resume" text="Resume"/></UI>)")) return false;
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    ScreenDesc desc;
    desc.id = "pause";
    desc.markup = "pause.xml";
    desc.pauses = true;
    desc.default_focus = "resume";
    stack.pause_screen = desc.id;
    return stack.register_screen(desc) && stack.back() && pause.depth() == 1 && doc.focused() == doc.find("resume") &&
           doc.focused() && stack.back() && pause.depth() == 0 && stack.depth() == 0;
}
}  // namespace
}  // namespace jage::framework

JAGE_COMMAND("steam", "framework", "run a Steam lobby or handheld keyboard scenario",
             "lobby create|invite|join|transfer|kick|data|chat|presence | keyboard submit|cancel|password|fallback", &jage::framework::steam, Runs);
JAGE_COMMAND("menu", "framework", "inspect and validate game menu screens",
             "list | validate | dump <screen> [--project <folder>] [--size WxH] [--profile p] [--locale l]", &jage::framework::command, None,
             {.values = "size profile locale", .paths = "project"});
JAGE_TEST_SCENE_PROBE("controls", "framework", &jage::framework::controls_probe);
JAGE_TEST_SCENE_PROBE("menu-stack", "framework", &jage::framework::probe);
JAGE_TEST_SCENE_PROBE("steam-keyboard", "framework", &jage::framework::steam_keyboard_probe);
