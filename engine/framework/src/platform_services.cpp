#include "jage/framework/platform_services.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/process.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace jage::framework {
namespace {
using R = PlatformResult;
struct Text { const char *title, *message, *title_de, *message_de; };
constexpr std::array<Text, 9> errors{{
    {"Error", "The operation failed.", "Fehler", "Der Vorgang ist fehlgeschlagen."},
    {"Network error", "Check your connection.", "Netzwerkfehler", "Prüfe deine Verbindung."},
    {"Account error", "Sign in to continue.", "Kontofehler", "Melde dich an, um fortzufahren."},
    {"Storage error", "Check your saved data and free space.", "Speicherfehler", "Prüfe deine Daten und den freien Speicherplatz."},
    {"Content unavailable", "Check your purchases.", "Inhalt nicht verfügbar", "Prüfe deine Käufe."},
    {"Startup failed", "The platform could not start.", "Start fehlgeschlagen", "Die Plattform konnte nicht starten."},
    {"Requirements", "Check the system requirements.", "Anforderungen", "Prüfe die Systemanforderungen."},
    {"Game files", "Verify your game files.", "Spieldateien", "Prüfe deine Spieldateien."},
    {"Unexpected error", "Restart the game.", "Unerwarteter Fehler", "Starte das Spiel neu."}
}};

bool contains(const std::vector<PlatformUser>& users, std::string_view id) {
    return std::ranges::any_of(users, [&](const auto& user) { return user.id == id; });
}

void scrub(std::string& value) noexcept {
    for (char& ch : value) ch = '\0';
    value.clear();
}

void sanitize_reply(std::string& text, TextInputMode mode, std::uint32_t max_chars) {
    if (mode != TextInputMode::MultiLine) {
        std::erase_if(text, [](char c) { return c == '\r' || c == '\n'; });
    }
    if (max_chars == 0) return;
    std::uint32_t count = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        if (count >= max_chars) { text.resize(i); break; }
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const std::size_t step = (c & 0x80u) == 0 ? 1u : (c & 0xE0u) == 0xC0u ? 2u : (c & 0xF0u) == 0xE0u ? 3u : 4u;
        i = std::min(text.size(), i + step);
        ++count;
    }
}
}  // namespace

void PlatformMessages::show(PlatformError error, std::string_view language) {
    const auto index = static_cast<std::size_t>(error.kind);
    const auto& text = errors[index < errors.size() ? index : 0];
    const bool de = language.starts_with("de");
    if (error.title.empty()) error.title = de ? text.title_de : text.title;
    if (error.message.empty()) error.message = de ? text.message_de : text.message;
    if (!error.detail.empty()) error.message += "\n\n" + error.detail;
    if (error.code >= 0) error.message += (de ? "\n\nFehlercode: " : "\n\nError code: ") + std::to_string(error.code);
    queue_.push_back(std::move(error));
    if (queue_.size() == 1) present();
}

void PlatformMessages::present() {
    if (presenting_) return;
    presenting_ = true;
    while (active()) {
        if (display && display(*active())) break;
        jage::core::emit(jage::core::Severity::Error, "framework", active()->title + ": " + active()->message);
        dismiss();
    }
    presenting_ = false;
}

void PlatformMessages::dismiss() {
    if (!active()) return;
    queue_.pop_front();
    const bool waiting = !queue_.empty();
    if (dismissed) dismissed();
    if (waiting) present();
}

PlatformServices::PlatformServices() : browser(jage::platform::open_in_default_app) {}

void PlatformServices::accounts(AccountProvider provider) {
    accounts_ = std::move(provider);
    refresh();
}

void PlatformServices::entitlements(EntitlementProvider provider) {
    game_.app = 0;
    content_ = std::move(provider);
    poll_content();
}

void PlatformServices::steam(SteamGateway api) {
    game_.app = api.game;
    accounts_ = {};
    accounts_.users = [user = std::move(api.user)] {
        std::vector<PlatformUser> result;
        if (user) {
            auto current = user();
            if (!current.id.empty() && current.id != "0") result.push_back(std::move(current));
        }
        return result;
    };
    content_.owns = [installed = std::move(api.installed), subscribed = std::move(api.subscribed)](const Entitlement& item) {
        const auto& check = item.require_installed ? installed : subscribed;
        return item.app && check && check(item.app);
    };
    content_.open = [overlay = std::move(api.overlay)](const Entitlement& item) {
        return item.app && overlay && overlay(item.app);
    };
    text_input(std::move(api.text_input));
    refresh();
}

void PlatformServices::text_input(TextInputProvider provider) {
    cancel_text_input();
    text_input_ = std::move(provider);
}

bool PlatformServices::handheld_session() const {
    return (text_input_.handheld && text_input_.handheld()) || jage::platform::adapter().handheld_mode;
}

PlatformResult PlatformServices::request_text_input(const TextInputRequest& request, std::function<void(const TextInputReply&)> on_complete) {
    if (!text_input_.show) return R::NotSupported;
    if (text_input_active_) return R::Busy;
    TextInputRequest req = request;
    if (req.max_chars == 0) req.max_chars = 256;
    if (req.mode == TextInputMode::Password) scrub(req.initial);
    if (!text_input_.show(req)) {
        if (req.mode == TextInputMode::Password) scrub(req.initial);
        return R::NotSupported;
    }
    text_input_active_ = true;
    text_input_mode_ = req.mode;
    text_input_protected_ = req.mode == TextInputMode::Password;
    text_input_max_chars_ = req.max_chars;
    text_input_callback_ = std::move(on_complete);
    return R::Ok;
}

bool PlatformServices::poll_text_input() {
    if (!text_input_active_ || !text_input_.poll) return false;
    TextInputReply reply;
    if (!text_input_.poll(reply)) return false;
    const bool protect = text_input_protected_;
    const TextInputMode mode = text_input_mode_;
    const std::uint32_t max_chars = text_input_max_chars_;
    text_input_active_ = false;
    text_input_protected_ = false;
    auto cb = std::move(text_input_callback_);
    text_input_callback_ = {};
    if (reply.submitted) sanitize_reply(reply.text, mode, max_chars);
    else scrub(reply.text);
    if (cb) cb(reply);
    if (protect) scrub(reply.text);
    return true;
}

void PlatformServices::cancel_text_input() {
    if (!text_input_active_) return;
    text_input_active_ = false;
    text_input_protected_ = false;
    auto cb = std::move(text_input_callback_);
    text_input_callback_ = {};
    if (text_input_.dismiss) text_input_.dismiss();
    if (cb) cb(TextInputReply{false, {}});
}

bool PlatformServices::signed_in(std::string_view id) const { return contains(users_, id); }

bool PlatformServices::poll_users() {
    account_age_ = 0;
    auto next = accounts_.users ? accounts_.users() : std::vector<PlatformUser>{{"local", "Local"}};
    std::set<std::string> seen;
    std::erase_if(next, [&](const auto& u) { return u.id.empty() || !seen.insert(u.id).second; });
    const auto old = std::exchange(users_, std::move(next));
    if (old == users_) return false;
    if (user_event) {
        const auto current = users_;
        for (const auto& u : old) if (!contains(current, u.id)) user_event(UserEvent::SignedOut, u);
        for (const auto& u : current) if (!contains(old, u.id)) user_event(UserEvent::SignedIn, u);
        if (old.empty() || current.empty() || old.front() != current.front())
            user_event(UserEvent::PrimaryChanged, current.empty() ? PlatformUser{} : current.front());
    }
    return true;
}

void PlatformServices::poll_content() {
    content_age_ = 0;
    std::set<std::string> next;
    for (const auto& item : catalog_)
        if (primary() && (content_.owns ? content_.owns(item) : listed_.contains(item.id))) next.insert(item.id);
    if (owned_ == next) return;
    owned_ = std::move(next);
    if (entitlements_changed) entitlements_changed();
}

void PlatformServices::tick(float seconds) {
    account_age_ += static_cast<double>(seconds);
    content_age_ += static_cast<double>(seconds);
    if ((accounts_.users && account_age_ >= 1 && poll_users()) || (content_.owns && content_age_ >= 5)) poll_content();
    (void)poll_text_input();
}

void PlatformServices::refresh() { poll_users(); poll_content(); }

PlatformResult PlatformServices::request_user(bool add, bool online) {
    if (!accounts_.request) {
        refresh();
        if (add || (online && primary() && primary()->id == "local")) return R::NotSupported;
        return primary() ? R::Ok : R::SignedOut;
    }
    const auto result = accounts_.request(add, online);
    if (result == R::Ok) refresh();
    return result;
}

PlatformResult PlatformServices::sign_out(std::string_view id) {
    if (!accounts_.sign_out) return R::NotSupported;
    if (!signed_in(id)) return R::SignedOut;
    const auto result = accounts_.sign_out(id);
    if (result == R::Ok) refresh();
    return result;
}

void PlatformServices::set_catalog(std::vector<Entitlement> catalog, std::string game_url) {
    catalog_ = std::move(catalog);
    game_.url = std::move(game_url);
    poll_content();
}

void PlatformServices::set_owned(std::set<std::string> ids) {
    listed_ = std::move(ids);
    poll_content();
}

bool PlatformServices::open_store(std::string_view id) const {
    const auto* item = &game_;
    if (!id.empty()) {
        const auto it = std::ranges::find(catalog_, id, &Entitlement::id);
        if (it == catalog_.end()) return false;
        item = &*it;
    }
    if (content_.open && content_.open(*item)) return true;
    const std::string url = game_.app && item->app && content_.open ? "https://store.steampowered.com/app/" + std::to_string(item->app) + "/" : item->url;
    return browser && url.starts_with("https://") && url.size() > 8 &&
           url.find_first_of("\r\n\t \\") == url.npos && url.find('\0') == url.npos && browser(url);
}
}  // namespace jage::framework
