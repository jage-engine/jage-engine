#include "jage/framework/platform_services.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage::framework;
using R = PlatformResult;

JAGE_TEST(platform_services, desktop_accounts_catalog_and_store) {
    PlatformServices services;
    JAGE_CHECK(services.primary()->id == "local" && services.request_user() == R::Ok);
    JAGE_CHECK(services.request_user(false, true) == R::NotSupported && services.sign_out("local") == R::NotSupported);
    int changes = 0;
    services.entitlements_changed = [&] { ++changes; };
    services.set_catalog({{"maps", "https://example.org/maps"}, {"music", "file:///bad"}});
    services.set_owned({"maps", "music"});
    services.set_owned({"music", "maps"});
    JAGE_CHECK(changes == 1 && services.owned("maps") && !services.owned("unknown"));
    std::string opened;
    services.browser = [&](auto url) { opened = url; return true; };
    JAGE_CHECK(!services.open_store("music") && !services.open_store("unknown"));
    JAGE_CHECK(services.open_store("maps") && opened == "https://example.org/maps");
}

JAGE_TEST(platform_services, steam_polls_ownership_account_switch_and_overlay_fallback) {
    PlatformServices services;
    SteamGateway api;
    std::uint64_t id = 42;
    bool installed = false, overlay = true;
    api.user = [&] { return PlatformUser{std::to_string(id), "Alex", id}; };
    api.installed = [&](auto app) { return installed && app == 5; };
    api.subscribed = [](auto app) { return app == 6; };
    api.overlay = [&](auto app) { return overlay && app == 5; };
    api.game = 99;
    services.set_catalog({{"dlc", "", 5}, {"demo", "", 6, false}});
    services.steam(api);
    JAGE_CHECK(services.primary()->id == "42" && services.owned("demo") && !services.owned("dlc"));
    installed = true;
    services.refresh();
    JAGE_CHECK(services.owned("dlc") && services.open_store("dlc"));
    std::string url;
    services.browser = [&](auto link) { url = link; return true; };
    overlay = false;
    JAGE_CHECK(services.open_store() && url == "https://store.steampowered.com/app/99/");
    std::string trace;
    services.user_event = [&](UserEvent event, const PlatformUser& user) {
        if (event == UserEvent::SignedOut) JAGE_CHECK(!services.signed_in(user.id));
        trace += user.id + " ";
    };
    id = 43;
    installed = false;
    services.tick(1);
    JAGE_CHECK(trace == "42 43 43 " && !services.owned("dlc"));
    id = 0;
    services.tick(1);
    JAGE_CHECK(!services.primary() && !services.owned("demo") && services.request_user() == R::SignedOut);
}

JAGE_TEST(platform_services, picker_sign_out_and_cancel) {
    PlatformServices services;
    std::vector<PlatformUser> users{{"1", "One"}};
    AccountProvider provider;
    provider.users = [&] { return users; };
    provider.request = [&](bool add, bool online) {
        if (!add || !online) return R::Cancelled;
        users.push_back({"2", "Two"});
        return R::Ok;
    };
    provider.sign_out = [&](auto) { users.erase(users.begin()); return R::Ok; };
    services.accounts(provider);
    JAGE_CHECK(services.request_user() == R::Cancelled && services.primary()->id == "1");
    JAGE_CHECK(services.request_user(true, true) == R::Ok && services.signed_in("2"));
    JAGE_CHECK(services.sign_out("1") == R::Ok && services.primary()->id == "2");
}

JAGE_TEST(platform_services, errors_are_localized_and_serialized_until_dismissed) {
    PlatformMessages messages;
    std::vector<PlatformError> shown;
    messages.display = [&](const auto& error) { shown.push_back(error); return true; };
    messages.show({ErrorKind::Network, "", "", "Retry", 12}, "de");
    messages.show({ErrorKind::Storage, "Save", "Full"});
    JAGE_CHECK(shown.size() == 1 && shown[0].title == "Netzwerkfehler" && shown[0].message.find("Retry\n\nFehlercode: 12") != std::string::npos);
    messages.dismiss();
    JAGE_CHECK(shown.size() == 2 && shown[1].message == "Full");
    messages.dismiss();
    JAGE_CHECK(!messages.active());
}

JAGE_TEST(platform_services, steam_text_input_submit_cancel_protected_and_unavailable_fallback) {
    PlatformServices services;
    JAGE_CHECK(!services.text_input_available() && !services.text_input_active());
    JAGE_CHECK(services.request_text_input({"Captain", "Init"}, {}) == R::NotSupported);

    bool handheld = true, allow_open = true, open = false, answered = false, dismissed = false;
    TextInputRequest seen{};
    TextInputReply pending{};
    SteamGateway api;
    api.user = [] { return PlatformUser{"7", "Sam", 7}; };
    api.text_input.handheld = [&] { return handheld; };
    api.text_input.show = [&](const TextInputRequest& req) {
        if (!allow_open) return false;
        seen = req;
        open = true;
        answered = false;
        return true;
    };
    api.text_input.poll = [&](TextInputReply& out) {
        if (!open || !answered) return false;
        open = false;
        out = pending;
        return true;
    };
    api.text_input.dismiss = [&] { open = false; dismissed = true; };
    services.steam(std::move(api));

    JAGE_CHECK(services.handheld_session() && services.text_input_available());
    TextInputReply got{};
    int calls = 0;
    TextInputRequest req{"Captain", "Alex", TextInputMode::SingleLine, 12, 10, 20, 200, 32};
    JAGE_CHECK(services.request_text_input(req, [&](const TextInputReply& r) { got = r; ++calls; }) == R::Ok);
    JAGE_CHECK(services.text_input_active() && !services.text_input_protected());
    JAGE_CHECK(seen.description == "Captain" && seen.initial == "Alex" && seen.max_chars == 12 && seen.x == 10 && seen.width == 200);
    // Reject overlapping requests while active
    JAGE_CHECK(services.request_text_input(req, {}) == R::Busy);
    // Submit strips newlines on single-line and respects max_chars
    pending = {true, "LongCaptainName\nExtra"};
    answered = true;
    services.tick(0.016f);
    JAGE_CHECK(calls == 1 && !services.text_input_active() && got.submitted && got.text == "LongCaptainN");

    // Protected password request clears initial before reaching provider and marks protected while active
    TextInputRequest pw{"Passphrase", "SecretInitial", TextInputMode::Password, 32};
    JAGE_CHECK(services.request_text_input(pw, [&](const TextInputReply& r) { got = r; ++calls; }) == R::Ok);
    JAGE_CHECK(services.text_input_active() && services.text_input_protected());
    JAGE_CHECK(seen.mode == TextInputMode::Password && seen.initial.empty());
    // Cancel via cancel_text_input dismisses provider and delivers submitted == false
    services.cancel_text_input();
    JAGE_CHECK(dismissed && calls == 2 && !services.text_input_active() && !services.text_input_protected() && !got.submitted && got.text.empty());

    // Provider refusing to open falls back with NotSupported
    allow_open = false;
    JAGE_CHECK(services.request_text_input(req, {}) == R::NotSupported && !services.text_input_active());
    handheld = false;
    JAGE_CHECK(!services.handheld_session());
}
}
