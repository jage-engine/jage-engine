#include "internal.hpp"
#include "jage/framework/achievements.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/persist/kv.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"
#include "jage/ui/document.hpp"

#include <cmath>

namespace jage::framework {
namespace {
using namespace jage;
using namespace core::json;
using scripting::api;
namespace detail = scripting::bindings::detail;

struct Panel {
    std::uint64_t id = 0;
    void close() {
        if (id) api().ui_document_destroy(std::exchange(id, 0));
    }
    ui::Element* label() const {
        auto* document = id ? detail::ui_document_by_id(id) : nullptr;
        return document ? document->find("text") : nullptr;
    }
    void show(bool debug, const std::string& value, std::string_view title = {}) {
        if (value.empty()) { close(); return; }
        if (!label()) {
            id = api().ui_document_create(0, 0);
            if (!id) return;
            detail::ui_passive(id);
            api().ui_document_sorting_order(id, debug ? 32000 : 2000, 1);
            const std::string_view name = debug ? "jage-achievement-debug" : "jage-achievement-toast";
            api().ui_document_set_name(id, name.data(), static_cast<std::uint32_t>(name.size()));
            const std::string_view markup = debug ?
                R"(<UI><Label name="text" class="jage-achievement-debug" picking="false" style="position: absolute; top: 8px; left: 8px; color: white;"/></UI>)" :
                R"(<UI><Label name="text" class="jage-achievement-toast" picking="false" style="position: absolute; top: 16px; right: 16px; padding: 12px; color: white; background-color: #1b2537;"/></UI>)";
            if (!api().ui_document_load(id, markup.data(), static_cast<std::uint32_t>(markup.size()))) { close(); return; }
        }
        auto* doc = detail::ui_document_by_id(id);
        auto* text = label();
        if (!doc || !text) return;
        if (debug) { text->set_text(value); return; }
        auto* language = doc->localization();
        const auto term = [&](std::string_view key, std::string_view fallback) {
            return language && !key.empty() && language->has_term(key) ? language->localize(key) : std::string(fallback);
        };
        const bool de = language && language->current_language().starts_with("de");
        text->set_text(term("jage.framework.achievement.unlocked", de ? "Erfolg freigeschaltet" : "Achievement unlocked") +
                       "\n" + term(title, value));
    }
};

struct Runtime {
    persist::KvStore storage;
    std::unique_ptr<Achievements> service;
    Panel debug, toast;
    Array events;
    bool changed = false;
    double elapsed = 0;
};

Runtime& runtime() {
    static auto* value = new Runtime;
    return *value;
}
void reset() {
    auto& r = runtime();
    r.debug.close();
    r.toast.close();
    r.service.reset();
    r.storage.close();
    r.events.clear();
    r.changed = false;
    r.elapsed = 0;
}
void save() {
    if (auto* a = achievements()) a->save();
}
void frame(float dt) {
    auto& r = runtime();
    if (!r.service) return;
    auto& a = *r.service;
    a.update(static_cast<double>(dt));
    if (a.toast().empty() || a.user() != a.platform_user()) r.toast.close();
    else r.toast.show(false, std::string(a.toast()), a.catalog().find(a.toast())->second.title);
    if (!a.debug_visible() || (detail::host().built_project && !detail::host().development)) r.debug.close();
    else if (!r.debug.id || r.changed || (r.elapsed += static_cast<double>(dt)) >= 0.5) {
        r.debug.show(true, a.debug());
        r.elapsed = 0;
        r.changed = false;
    }
}

enum class Action : std::uint32_t {
    Start, Bind, Unlock, Report, Advance, SetInt, SetFloat, AddInt, AddFloat, Sync, Store,
    Debug, State, Events, Next, Finish, Overlay, DebugText, ToastText, Close, ShowUnlocked
};

bool decode(std::string_view text, Snapshot& snapshot) {
    if (text.empty()) return true;
    Value rows;
    ParseError error;
    if (!parse(text, rows, error) || rows.type() != Type::Array) return false;
    for (const auto& row : rows.as_array()) {
        if (row.type() != Type::Array || row.as_array().size() != 3) return false;
        const auto& a = row.as_array();
        if (a[0].type() != Type::String || !a[1].is_number() || a[2].type() != Type::Int ||
            !snapshot.emplace(a[0].as_string(), Remote{a[1].as_double(), a[2].as_int()}).second) return false;
    }
    return true;
}

std::uint32_t command(std::uint32_t op, const char* text, std::uint32_t length, double value,
                      std::uint64_t token, char** output) {
    if ((!text && length) || !std::isfinite(value)) return 0;
    const std::string id(text ? text : "", length);
    const auto action = static_cast<Action>(op);
    auto& r = runtime();
    if (action == Action::Start) {
        if (value < 0 || value > 3 || value != std::trunc(value) || !start_achievements(id, static_cast<Backend>(static_cast<int>(value)), {})) return 0;
        r.service->listen = [](Event event, const std::string& key) {
            auto& current = runtime();
            current.changed = true;
            if (event == Event::UserChanged) { current.toast.close(); current.debug.close(); }
            current.events.emplace_back(Array{static_cast<int>(event), key});
        };
        return 1;
    }
    if (!r.service) return 0;
    auto& a = *r.service;
    auto copy = [&](std::string_view s) { return scripting::TextOutput{nullptr, 0, output}.copy(s); };
    const bool integer = value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value;
    const bool single = std::abs(value) <= static_cast<double>(std::numeric_limits<float>::max());
    switch (action) {
    case Action::Bind: return a.bind(id);
    case Action::Unlock: return a.unlock(id);
    case Action::Report: return integer && a.report(id, static_cast<int>(value));
    case Action::Advance: return integer && a.advance(id, static_cast<int>(value));
    case Action::SetInt: return integer && a.set(id, static_cast<int>(value));
    case Action::SetFloat: return single && a.set(id, static_cast<float>(value));
    case Action::AddInt: return integer && a.add(id, static_cast<int>(value));
    case Action::AddFloat: return single && a.add(id, static_cast<float>(value));
    case Action::Sync: a.sync(); return 1;
    case Action::Store: a.store(); return 1;
    case Action::Debug: return copy(a.debug());
    case Action::State: return copy(a.snapshot());
    case Action::Events:
        if (!output || r.events.empty()) return 0;
        return copy(write_line(std::exchange(r.events, Array{})));
    case Action::Next: {
        if (!output) return 0;
        const auto q = a.next();
        if (!q.token) return 0;
        return copy(write_line(Array{static_cast<int>(q.kind), q.token, q.id, q.value, q.target}));
    }
    case Action::Finish: {
        Snapshot snapshot;
        if (!integer || value < 0 || value > 3 || !decode(id, snapshot)) return 0;
        return a.finish(token, static_cast<Outcome>(static_cast<int>(value)), snapshot);
    }
    case Action::Overlay:
        if (value != 0 && detail::host().built_project && !detail::host().development) return 0;
        a.show_debug(value != 0);
        r.changed = true;
        if (!a.debug_visible()) r.debug.close();
        return 1;
    case Action::DebugText:
    case Action::ToastText: {
        const auto* label = (action == Action::DebugText ? r.debug : r.toast).label();
        return label ? copy(label->text()) : 0;
    }
    case Action::Close: reset(); return 1;
    case Action::ShowUnlocked:
        if (value < 0) return a.shows_unlocked();
        a.show_unlocked(value != 0);
        if (!a.shows_unlocked()) r.toast.close();
        return 1;
    default: return 0;
    }
}
bool project_shows_unlocked() {
    std::string text;
    Value project;
    ParseError error;
    if (!platform::read_text(platform::join(detail::host().project, "project.json"), text) || !parse(text, project, error)) return true;
    const auto* settings = project.find("settings");
    const auto* section = settings ? settings->find("achievements") : nullptr;
    const auto* show = section ? section->find("showUnlocked") : nullptr;
    if (!show) return true;
    if (show->type() == Type::Bool) return show->as_bool();
    core::emit(core::Severity::Warning, "achievements", "settings.achievements.showUnlocked must be true or false");
    return true;
}

struct Install {
    Install() {
        detail::achievement_hooks() = {&command, &frame, &save, &reset};
        scripting::on_code_left(&reset);
    }
} install;
}  // namespace

bool start_achievements(std::string_view json, Backend backend, std::string user) {
    auto& r = runtime();
    if (r.service || detail::host().project.empty() || !scripting::framework_enabled(detail::host().project)) return false;
    std::vector<std::uint8_t> data;
    if (json.empty()) {
        if (!detail::asset_read_by_path("achievements.json", data) || data.empty()) return false;
        json = {reinterpret_cast<const char*>(data.data()), data.size()};
    }
    Catalog catalog;
    std::string error;
    const auto root = platform::persistent_data_path();
    if (root.empty() || !read_catalog(json, catalog, error) ||
        !r.storage.open(platform::join(platform::join(root, "achievements"), backend_name(backend)), error)) {
        core::emit(core::Severity::Warning, "achievements", error);
        return false;
    }
    r.service = std::make_unique<Achievements>(std::move(catalog), backend, &r.storage);
    r.service->show_unlocked(project_shows_unlocked());
    if (!r.service->bind(std::move(user))) { reset(); return false; }
    return true;
}

Achievements* achievements() { return runtime().service.get(); }
}  // namespace jage::framework
