#include <utility>
#include <charconv>
#include <set>
#include "jage/framework/session.hpp"
#include "jage/framework/save_menus.hpp"
#include "jage/framework/credits.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "internal.hpp"
#include "framework_platform.hpp"
#include "jage/scripting/text_output.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/framework/runtime.hpp"
#include "jage/framework/hints.hpp"
#include "jage/framework/dialogs.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/framework/settings_screen.hpp"
#include "jage/platform/window.hpp"
#include "jage/replication/components.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::framework {
namespace {
using jage::scripting::api;
namespace detail = jage::scripting::bindings::detail;

// The framework's pages a file of the project took the place of, each told once a run.
std::set<std::string, std::less<>>& replaced_pages() {
    static auto* pages = new std::set<std::string, std::less<>>;
    return *pages;
}

// true for an empty file too
bool find_text(std::string_view path, std::string& bytes) {
    std::vector<std::uint8_t> data;
    if (!detail::asset_read_by_path(path, data)) {
        bytes = menu_asset(path);
        return !bytes.empty();
    }
    // the framework's own menu.uss stays beside a project's sheet of that name
    if (!menu_asset(path).empty() && !path.ends_with(".uss") && replaced_pages().emplace(path).second)
        jage::core::emit(jage::core::Severity::Info, "framework", "the project's " + std::string(path) + " replaces the framework's page of the same name");
    bytes.clear();
    if (!data.empty()) bytes.assign(reinterpret_cast<const char*>(data.data()), data.size());
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0, 3);
    return true;
}
bool read(std::string_view path, std::string& bytes) { return find_text(path, bytes) && !bytes.empty(); }

void close(ScreenView view) { api().ui_document_destroy(view.handle); }
std::uint32_t text_size(std::string_view text) { return static_cast<std::uint32_t>(text.size()); }

enum SaveEvent : std::uint32_t { Capture = 100, ApplySave, Dirty, SavesClosed, CanMerge, Merge };

constexpr std::string_view error_id = "jage.platform.error";
constexpr std::string_view error_markup = R"(<UI>
    <VisualElement style="flex-grow: 1; background-color: #101520dd; justify-content: center; align-items: center">
        <VisualElement style="width: 85%; max-width: 580px; padding: 24px; background-color: #202c41; color: white">
            <Label name="title" style="font-size: 24px"/>
            <Label name="message" style="white-space: normal; margin-top: 16px; margin-bottom: 20px"/>
            <Button name="ok" text="OK" navigation="back"/>
        </VisualElement>
    </VisualElement>
</UI>)";

struct Runtime {
    PlatformRuntime platform_data;
    PauseRequests requests;
    std::string theme;
    JageMenuFn listener = nullptr;
    bool started = false, booting = false, cursor = false;
    bool modal = false;  // a modal page was up at the last frame
    std::uint32_t mode = 0;
    std::int32_t visible = 0;
    MenuStack stack;
    std::vector<BootStep> boot;
    bool narrate = false, paused = false;
    PreviousSession previous;
    bool player_interrupted = false;
    ControllerWatch watch;
    std::optional<jage::persist::SavePayload>* capture = nullptr;
    std::string first;                // the start screen while it opens
    std::vector<std::string> reopen;  // the screens a reload of the code closed, the lowest first
    std::string refusal;              // why the last screen did not open
    std::string unread;               // why there is no menus.json, when it was to name the first screen
    std::set<std::string> no_sheets;  // the sheets already reported missing

    void begin_session() {
        using namespace jage::platform;
        const auto id = adapter().platform;
        if (detail::host().editor || (id != PlatformId::MacOS && id != PlatformId::Linux && id != PlatformId::Windows)) return;
        char status = 0;
        if (api().player_privacy && api().player_privacy("session", nullptr, 0, &status, 1) == 1) {
            player_interrupted = status == '1';
            return;
        }
        auto path = [](int prior) {
            char* bytes = nullptr;
            const auto length = api().app_log_path_snapshot(prior, &bytes);
            std::string result(bytes ? bytes : "", length);
            if (bytes) api().memory_free(bytes);
            return result;
        };
        const auto log = path(0);
        if (!log.empty()) previous.begin(parent_path(log), detail::host().project_version, path(1));
    }

    bool start() {
        if (stack.depth()) return false;
        started = booting = true;
        BootOptions options;
        options.previous = &previous;
        options.finished = [this] {
            booting = false;
            if (stack.depth()) return;
            if (stack.start_screen.empty()) {
                if (unread.empty()) return;
                refusal = std::exchange(unread, {});
                return refuse_start({});
            }
            first = stack.start_screen;
            if (!stack.push(first)) first.clear();
        };
        options.failed = [this](std::string_view screen, std::string_view problem) {
            booting = false;
            if (!problem.empty()) {
                refusal = "cannot open screen " + std::string(screen) + ": " + std::string(problem);
                jage::core::emit(jage::core::Severity::Error, "framework", refusal);
            }
            refuse_start(screen);
        };
        narrate_boot(options, narrate);
        options.choose_language = [this](std::string_view code) {
            auto* registry = stack.registry();
            std::string error;
            if (registry && registry->visible("language.code") && registry->set("language.code", code, error))
                (void)registry->save();
            (void)api().loc_set_language(code.data(), text_size(code), 1);
            if (!jage::platform::save_preferences())
                jage::core::emit(jage::core::Severity::Warning, "framework", "Cannot save the language choice");
        };
        options.language_chosen = [] {
            return !jage::platform::preference("jage.language").value_or("").empty() ||
                   jage::platform::preference("settings/language.code").has_value();
        };
        return run_boot(stack, boot, std::move(options));
    }

    // Without its first screen a game cannot be used: the run ends as one with damaged content.
    void refuse_start(std::string_view screen) {
        if (detail::host().editor) return;
        const std::string reason = "content:" + (refusal.empty() ? "cannot open screen " + std::string(screen) : refusal);
        (void)api().fatal_exit(reason.data(), text_size(reason));
    }

    int send(std::uint32_t event, std::uint64_t token, std::string_view data = {}) const {
        return listener ? jage::scripting::managed_call(listener, event, data.data(), text_size(data), token, 0u) : 0;
    }

    std::optional<jage::persist::SavePayload> snapshot(std::uint64_t token, std::string_view merge = {}) {
        std::optional<jage::persist::SavePayload> result;
        auto* before = std::exchange(capture, &result);
        send(merge.empty() ? Capture : Merge, token, merge);
        capture = before;
        return result;
    }

    bool saves(std::uint64_t store, std::string_view id, SavePage page) {
        using namespace jage::persist;
        std::uint64_t token = 0;
        const auto end = id.data() + id.size();
        if (id.empty() || std::from_chars(id.data(), end, token).ptr != end || !token) return false;
        SaveMenuGame game;
        game.capture = [this, token] { return snapshot(token); };
        game.apply = [this, token](const SavePayload& p) {
            return send(ApplySave, token, SaveSystem::encode(p, p.game_schema, {}, 0, 0)) == 1;
        };
        game.dirty = [this, token] { return send(Dirty, token) != 0; };
        game.closed = [this, token] { send(SavesClosed, token); };
        if (send(CanMerge, token) == 1) {
            game.merge = [this, token](const SavePayload& mine, const SavePayload& other) {
                return snapshot(token, "[" + SaveSystem::encode(mine, mine.game_schema, {}, 0, 0) + "," +
                                        SaveSystem::encode(other, other.game_schema, {}, 0, 0) + "]");
            };
        }
        return open_saves(stack, store, std::move(game), page);
    }

    Runtime() : stack(requests, {
        [this](const ScreenDesc& desc, int order) { return open(desc, order); }, &close,
        [this](ScreenEvent event, std::string_view id, ScreenView view, std::uint64_t args) {
            if (!first.empty() && id == first && (event == ScreenEvent::Created || event == ScreenEvent::OpenFailed)) {
                first.clear();
                if (event == ScreenEvent::OpenFailed) refuse_start(id);
            }
            if (event == ScreenEvent::Changed && cursor != !id.empty()) {
                cursor = !id.empty();
                if (cursor) {
                    mode = api().input_cursor(&visible);
                    api().input_set_cursor(0, 1);
                } else api().input_set_cursor(mode, visible);
            }
            if (!listener) return BackAnswer::Default;
            const auto response = jage::scripting::managed_call(listener, static_cast<std::uint32_t>(event), id.data(), text_size(id), view.handle, args);
            return response == 1 ? BackAnswer::Handled : response == 2 ? BackAnswer::Pop : BackAnswer::Default;
        }, &read}) {
        begin_session();
        watch.enabled = true;
        ScreenDesc error_screen;
        error_screen.id = error_screen.markup = error_id;
        error_screen.default_focus = "ok";
        error_screen.modal = error_screen.overlay = error_screen.pauses = true;
        error_screen.handler = [this](ScreenEvent event, std::string_view, ScreenView, std::uint64_t) {
            if (event == ScreenEvent::Exit) platform_data.services.messages.dismiss();
            return BackAnswer::Default;
        };
        stack.register_screen(std::move(error_screen));
        platform_data.services.messages.display = [this](const PlatformError&) { return stack.push(error_id); };
        stack.bind(&platform_data.services);
        stack.on_text_input_fallback = [this](jage::ui::Document&, jage::ui::Element& el) {
            if (!listener) return;
            const std::string_view n = el.name();
            (void)jage::scripting::managed_call(listener, static_cast<std::uint32_t>(ScreenEvent::TextInputFallback), n.data(), text_size(n), stack.view().handle, el.id());
        };
        MenuManifest manifest;
        std::string json, error;
        if (!find_text(menu_manifest_path, json)) return;
        if (!read_manifest(json, manifest, error) || !stack.install(manifest)) {
            if (json.empty()) error = "the file is empty";
            else if (error.empty()) error = "a screen has the id of one of the framework's";
            const auto problem = std::string(menu_manifest_path) + ": " + error;
            jage::core::emit(jage::core::Severity::Error, "framework", problem);
            // the game's code may still open a screen or name the first one
            if (json.empty() || json.contains("\"start\"") || json.contains("\"boot\"")) unread = problem;
            return;
        }
        theme = manifest.theme;
        boot = std::move(manifest.boot);
        narrate = manifest.narrate;
    }

    // What the document does not understand of a sheet costs itself alone; false when the sheet is not there or the document is gone.
    bool style(std::uint64_t id, const std::string& path) {
        std::string bytes;
        if (find_text(path, bytes)) return api().ui_document_add_style(id, bytes.data(), text_size(bytes), path.data(), text_size(path)) != 0;
        if (no_sheets.insert(path).second) jage::core::emit(jage::core::Severity::Warning, "framework", "the stylesheet " + path + " is missing: the menus go without it");
        return false;
    }

    bool apply_theme(std::uint64_t id) { return theme.empty() || style(id, theme); }

    ScreenView refuse(const ScreenDesc& desc, std::uint64_t id, const std::string& why) {
        refusal = "cannot load screen " + desc.id + " from " + desc.markup + ": " + why;
        if (id != 0) api().ui_document_destroy(id);
        jage::core::emit(jage::core::Severity::Error, "framework", refusal);
        return {};
    }

    ScreenView open(const ScreenDesc& desc, int order) {
        if (!menu_terms(*detail::project_localization())) return refuse(desc, 0, "the framework's own texts did not load");
        const auto id = api().ui_document_create(0, 0);
        auto* doc = detail::ui_document_by_id(id);
        if (!doc) return refuse(desc, 0, "no document was made");
        (void)doc->add_stylesheet(menu_asset("ui/menus/menu.uss"), "jage.framework");
        api().ui_document_set_name(id, desc.markup.data(), text_size(desc.markup));
        api().ui_document_sorting_order(id, order, 1);
        std::string bytes;
        const bool error_screen = desc.id == error_id;
        bool ok = true;
        if (error_screen) bytes = error_markup;
        else if (desc.markup == "jage:display-confirm") {
            bytes = R"(<UI><VisualElement class="jage-display-confirm" style="flex-grow: 1; align-items: center; justify-content: center; background-color: #121721">
                <Label name="prompt" style="font-size: 22px; color: #ffffff;"/>
                <Label name="countdown" style="font-size: 26px; color: #ffffff;"/>
                <Button name="revert" style="width: 240px; height: 44px;"/>
                <Button name="keep" style="width: 240px; height: 44px;"/>
                </VisualElement></UI>)";
        } else ok = read_menu_markup(desc.markup, read, bytes);
        if (!ok) return refuse(desc, id, "the file is missing or empty");
        ok = api().ui_document_load(id, bytes.data(), text_size(bytes)) != 0;
        if (!ok) {
            const auto& issues = doc->issues();
            return refuse(desc, id, issues.empty() ? "it does not parse" : "line " + std::to_string(issues.back().line) + ": " + issues.back().message);
        }
        if (error_screen) {
            const auto* error = platform_data.services.messages.active();
            auto* title = doc->find("title");
            auto* message = doc->find("message");
            auto* button = doc->find("ok");
            ok = error && title && message && button;
            if (ok) {
                title->set_text(error->title);
                message->set_text(error->message);
            } else return refuse(desc, id, "there is no message to show");
        }
        (void)apply_theme(id);
        for (const auto& path : desc.styles) (void)style(id, path);
        return {doc, id};
    }
};

struct State {
    bool checked = false;
    std::unique_ptr<Runtime> runtime;
};
State& state() {
    static auto* s = new State;
    return *s;
}

Runtime* current() {
    auto& s = state();
    if (!s.checked && !detail::host().project.empty()) {
        s.checked = true;
        if (jage::scripting::framework_enabled(detail::host().project)) s.runtime = std::make_unique<Runtime>();
    }
    if (s.runtime && !s.runtime->stack.registry()) s.runtime->stack.bind(settings());
    return s.runtime.get();
}

void code_left() {
    auto& s = state();
    if (s.runtime) {
        s.runtime->listener = nullptr;
        s.runtime->platform_data.detach();
        if (s.runtime->booting || !s.runtime->first.empty()) s.runtime->started = s.runtime->booting = false;  // the game starts again
        else if (s.runtime->stack.depth()) s.runtime->reopen = s.runtime->stack.registered();
        s.runtime->first.clear();
        std::erase_if(s.runtime->reopen, [](const std::string& id) { return id.starts_with("jage."); });  // the engine's questions, whose asker is gone
        s.runtime->stack.shutdown();
        s.runtime->stack.listening_rows = false;
        if (s.runtime->cursor) api().input_set_cursor(s.runtime->mode, s.runtime->visible);
        s.runtime->cursor = false;
    }
}

void reset() {
    code_left();
    state() = {};
    replaced_pages().clear();
}

bool connected(jage::ecs::World& world) {
    using namespace jage::replication;
    jage::ecs::Query peers(world, jage::ecs::QueryDesc{{jage::ecs::type_id<NetConnection>()}, {}, {}, {}, false});
    bool found = false;
    peers.each_chunk([&](jage::ecs::ChunkView& chunk) {
        for (const auto& link : chunk.get_read<NetConnection>()) if (link.state == NetLinkState::Connected) found = true;
    });
    return found;
}

void boundary(jage::sim::Simulation& simulation) {
    auto* r = current();
    if (!r) return;
    r->paused = simulation.paused();
    if (!r->started) {
        if (!r->stack.depth()) (void)r->start();
        else r->started = true;
    }
    if (const auto closed = std::exchange(r->reopen, {}); !r->stack.depth())
        for (const std::string& id : closed) (void)r->stack.push(id);
    const bool paused = simulation.paused();
    if (r->requests.depth() || r->requests.honoured())
        r->requests.apply(simulation, r->requests.depth() && connected(simulation.world()));
    if (!paused && simulation.paused()) {
        if (auto fn = detail::achievement_hooks().save) fn();
    }
}

std::string dump() {
    const auto& runtime = state().runtime;
    return runtime ? runtime->stack.dump() : "[]";
}

void frame(float dt) {
    auto* r = current();
    if (!r) return;
    r->platform_data.tick(dt);
    auto& stack = r->stack;
    // Escape and Start belong to a modal page, in the frame that closes it too
    const bool taken = std::exchange(r->modal, detail::ui_modal_visible()) || r->modal;
    if (!taken && !stack.depth() && !stack.pause_screen.empty()) {
        bool open = jage::platform::key_pressed(jage::platform::Key::Escape);
        for (std::uint32_t i = 0; i < jage::platform::kMaxGamepads; ++i)
            open |= jage::platform::gamepad_pressed(i, jage::platform::GamepadButton::Start);
        if (open) stack.open_pause();
    }
    r->watch.update(stack, controller_input(), r->paused || r->requests.depth() != 0, dt);
    stack.update(dt);
}

enum Operation : std::uint32_t { Attach, Register, Push, Replace, Pop, PopTo, Clear, Back, Depth, Honoured, Start, Pause, Detach,
                                       ShowDialog, SettingsPage, SetSound, ApplyTheme, RunBoot = 100, WatchController,
                                       PreviousCrash, OpenSave, OpenLoad, SubmitPayload, OpenCredits, FindAsset, RequestTextInput, ListenRows };

bool show_dialog(Runtime& runtime, std::string_view text, std::uint64_t token) {
    using namespace jage::core::json;
    Value data;
    ParseError issue;
    if (!parse(text, data, issue)) return false;
    const auto* title = data.find("title");
    const auto* body = data.find("body");
    const auto* options = data.find("answers");
    const auto* cancel = data.find("cancel");
    const auto* seconds = data.find("seconds");
    const auto* destructive = data.find("destructive");
    if (!title || !body || !options || !cancel || !seconds || !destructive ||
        title->type() != Type::String || body->type() != Type::String || options->type() != Type::Array ||
        options->as_array().size() > 4 || cancel->type() != Type::Int || cancel->as_int() < -1 || cancel->as_int() > 3 ||
        seconds->type() != Type::Int || seconds->as_int() < 0 || seconds->as_int() > INT32_MAX ||
        destructive->type() != Type::Bool) return false;
    Dialog dialog;
    dialog.title = title->as_string();
    dialog.body = body->as_string();
    dialog.destructive = destructive->as_bool();
    if (const auto* titled = data.find("titled"); titled && titled->type() == Type::Bool) dialog.titled = titled->as_bool();
    dialog.cancel = static_cast<int>(cancel->as_int());
    dialog.seconds = static_cast<int>(seconds->as_int());
    for (const auto& option : options->as_array()) {
        if (option.type() != Type::String) return false;
        dialog.answers.push_back(option.as_string());
    }
    return choose(runtime.stack, std::move(dialog), [&runtime, token](int index) {
        if (runtime.listener) jage::scripting::managed_call(runtime.listener, static_cast<std::uint32_t>(ScreenEvent::DialogAnswer), nullptr, 0u,
                                               token, static_cast<std::uint64_t>(index + 1));
    });
}

std::uint64_t command(std::uint32_t op, const char* text, std::uint32_t length, std::uint64_t value, JageMenuFn callback) {
    auto* r = current();
    if (!r) return 0;
    auto& stack = r->stack;
    const std::string_view id(text ? text : "", text ? length : 0);
    switch (op) {
    case RunBoot: {
        MenuManifest list;
        std::string error;
        std::vector<std::string> left_out;
        if (stack.depth() || !read_manifest(id, list, error, &left_out)) return 0;
        for (const auto& step : left_out) jage::core::emit(jage::core::Severity::Warning, "framework", "Menus.RunBoot leaves out the " + step);
        r->boot = std::move(list.boot);
        r->narrate = list.narrate;
        return r->start();
    }
    case WatchController:
        r->watch.enabled = (value & 1u) != 0;
        r->watch.while_paused = (value & 2u) != 0;
        r->watch.delay = static_cast<float>(value >> 2) / 1000;
        return 1;
    case PreviousCrash: return r->player_interrupted || r->previous.unexpected();
    case OpenSave: return r->saves(value, id, SavePage::Save);
    case OpenLoad: return r->saves(value, id, SavePage::Load);
    case SubmitPayload: {
        jage::persist::SavePayload data;
        if (!r->capture || !jage::persist::read_save_payload(id, data)) return 0;
        *r->capture = std::move(data);
        return 1;
    }
    case OpenCredits: return open_credits(stack);
    case FindAsset: return detail::asset_find_quiet(id, JAGE_ASSET_BY_PATH);
    case RequestTextInput: return static_cast<std::uint64_t>(stack.request_text_input());
    case ListenRows: stack.listening_rows = value != 0; return 1;
    case Attach:
        r->listener = callback;
        if (callback && stack.depth()) jage::scripting::managed_call(callback, static_cast<std::uint32_t>(ScreenEvent::Changed), stack.top().data(), text_size(stack.top()), stack.view().handle, 0u);
        return 1;
    case Register: {
        MenuManifest one;
        std::string error;
        if (!read_manifest(id, one, error) || one.screens.size() != 1) return 0;
        auto& desc = one.screens.front();
        if (const auto* existing = stack.find(desc.id)) return existing->markup == desc.markup;
        return stack.register_screen(std::move(desc));
    }
    case Push: return stack.push(id, value);
    case Replace: return stack.replace(id, value);
    case Pop: return stack.pop();
    case PopTo: return stack.pop_to(id);
    case Clear: stack.clear(); return 1;
    case Back: return stack.back();
    case Depth: return stack.depth();
    case Honoured: return stack.pause_honoured();
    case Start: if (!stack.find(id)) return 0; stack.start_screen = id; return 1;
    case Pause: if (!stack.find(id)) return 0; stack.pause_screen = id; return 1;
    case Detach: code_left(); return 1;
    case ShowDialog: return show_dialog(*r, id, value);
    case SettingsPage: return open_settings(stack, id);
    case ApplyTheme: return r->apply_theme(value);
    case SetSound: {
        constexpr std::string_view events[]{"move", "tick", "open", "back", "confirm", "error"};
        if (value >= std::size(events)) return 0;
        stack.feedback.sounds[std::string(events[value])] = id;
        return 1;
    }
    default: return 0;
    }
}

std::int32_t platform_call(const char* json, std::uint32_t length, const std::uint8_t* bytes, std::uint32_t size,
                           JagePlatformFn gateway, std::uint32_t* count, void** data) {
    auto* r = current();
    if (!r) return -1;
    jage::core::json::Value input;
    jage::core::json::ParseError error;
    if (!jage::core::json::parse({json, length}, input, error)) return static_cast<int>(PlatformResult::InvalidArgument);
    Bytes output;
    const auto result = r->platform_data.call(input, {bytes, size}, gateway, output);
    r->platform_data.deliver_commits();
    *count = static_cast<std::uint32_t>(jage::scripting::owned_array<std::uint8_t>(output, data));
    return static_cast<int>(result);
}

struct Install {
    Install() {
        detail::platform_hook() = &platform_call;
        detail::menu_hooks() = {&command, &boundary, &frame, &reset, &dump, [] {
            if (auto& r = state().runtime) r->platform_data.drain();
        }, [](const jage::sim::Simulation& s) { const auto& r = state().runtime; return r ? r->requests.paused_beside(s) : s.paused(); },
           [](jage::sim::Simulation& s, bool paused) { if (auto& r = state().runtime) r->requests.pause_beside(s, paused); else s.pause(paused); }};
        jage::scripting::on_code_left(&code_left);
    }
} install;
}  // namespace

PlatformServices* platform_services() { auto* r = current(); return r ? &r->platform_data.services : nullptr; }
Storage* platform_storage() { auto* r = current(); return r ? &r->platform_data.storage : nullptr; }
MenuStack* menus() { auto* r = current(); return r ? &r->stack : nullptr; }
PauseRequests* pause_requests() { auto* r = current(); return r ? &r->requests : nullptr; }
}  // namespace jage::framework
