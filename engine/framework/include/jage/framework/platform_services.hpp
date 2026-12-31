#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

enum class PlatformResult {
    Ok, NotFound, NotEnoughSpace, Corrupt, SignedOut, Busy, InvalidName, NotSupported,
    Conflict, IoFailure, NotPersisted, Cancelled, Closed, InvalidArgument
};

struct PlatformUser {
    std::string id, name;
    std::uint64_t handle = 0;
    bool operator==(const PlatformUser& other) const { return id == other.id; }
};
enum class UserEvent { SignedOut, SignedIn, PrimaryChanged };

struct AccountProvider {
    std::function<std::vector<PlatformUser>()> users;
    std::function<PlatformResult(bool add, bool online)> request;
    std::function<PlatformResult(std::string_view)> sign_out;
};

struct Entitlement {
    std::string id, url;
    std::uint32_t app = 0;
    bool require_installed = true;
};

struct EntitlementProvider {
    std::function<bool(const Entitlement&)> owns;
    std::function<bool(const Entitlement&)> open;
};

enum class TextInputMode : std::uint8_t { SingleLine = 0, MultiLine = 1, Password = 2 };

struct TextInputRequest {
    std::string description;
    std::string initial;
    TextInputMode mode = TextInputMode::SingleLine;
    std::uint32_t max_chars = 256;
    int x = 0, y = 0, width = 0, height = 0;  // panel layout units (multiplied by pixel_grid when set); hosts apply external panel scale
};

struct TextInputReply {
    bool submitted = false;
    std::string text;
};

// Optional native text-input provider (Steam gamepad or floating text input for handheld sessions).
struct TextInputProvider {
    std::function<bool()> handheld;
    std::function<bool(const TextInputRequest&)> show;
    std::function<bool(TextInputReply&)> poll;
    std::function<void()> dismiss;
};

struct SteamGateway {
    std::function<PlatformUser()> user;
    std::function<bool(std::uint32_t)> installed, subscribed, overlay;
    std::uint32_t game = 0;
    TextInputProvider text_input;
};

enum class ErrorKind { General, Network, Account, Storage, Entitlement, PlatformInit, Requirements, Content, Unexpected };
struct PlatformError {
    ErrorKind kind = ErrorKind::General;
    std::string title, message, detail = {};
    int code = -1;
    std::int64_t native_error = 0;
};

class PlatformMessages {
public:
    std::function<bool(const PlatformError&)> display;
    std::function<void()> dismissed;
    void show(PlatformError error, std::string_view language = "en");
    void dismiss();
    [[nodiscard]] const PlatformError* active() const { return queue_.empty() ? nullptr : &queue_.front(); }
private:
    void present();
    std::deque<PlatformError> queue_;
    bool presenting_ = false;
};

class PlatformServices {
public:
    PlatformServices();
    void accounts(AccountProvider provider);
    void entitlements(EntitlementProvider provider);
    void steam(SteamGateway gateway);
    void text_input(TextInputProvider provider);
    void tick(float seconds);
    void refresh();
    [[nodiscard]] const std::vector<PlatformUser>& users() const { return users_; }
    [[nodiscard]] const PlatformUser* primary() const { return users_.empty() ? nullptr : &users_.front(); }
    [[nodiscard]] bool signed_in(std::string_view id) const;
    [[nodiscard]] bool has_picker() const { return !!accounts_.request; }
    [[nodiscard]] bool can_sign_out() const { return !!accounts_.sign_out; }
    PlatformResult request_user(bool add = false, bool online = false);
    PlatformResult sign_out(std::string_view id);
    void set_catalog(std::vector<Entitlement> catalog, std::string game_url = {});
    void set_owned(std::set<std::string> ids);
    [[nodiscard]] const std::vector<Entitlement>& known() const { return catalog_; }
    [[nodiscard]] bool owned(const std::string& id) const { return owned_.contains(id); }
    [[nodiscard]] bool open_store(std::string_view id = {}) const;
    [[nodiscard]] bool handheld_session() const;
    [[nodiscard]] bool text_input_available() const noexcept { return static_cast<bool>(text_input_.show); }
    [[nodiscard]] bool text_input_active() const noexcept { return text_input_active_; }
    [[nodiscard]] bool text_input_protected() const noexcept { return text_input_protected_; }
    PlatformResult request_text_input(const TextInputRequest& request, std::function<void(const TextInputReply&)> on_complete);
    bool poll_text_input();
    void cancel_text_input();
    std::function<bool(std::string_view)> browser;
    std::function<void(UserEvent, const PlatformUser&)> user_event;
    std::function<void()> entitlements_changed;
    PlatformMessages messages;
private:
    bool poll_users();
    void poll_content();
    AccountProvider accounts_;
    EntitlementProvider content_;
    std::vector<PlatformUser> users_{{"local", "Local"}};
    std::vector<Entitlement> catalog_;
    Entitlement game_;
    std::set<std::string> owned_, listed_;
    double account_age_ = 0, content_age_ = 0;
    TextInputProvider text_input_;
    std::function<void(const TextInputReply&)> text_input_callback_;
    std::uint32_t text_input_max_chars_ = 256;
    TextInputMode text_input_mode_ = TextInputMode::SingleLine;
    bool text_input_active_ = false;
    bool text_input_protected_ = false;
};
}  // namespace jage::framework
JAGE_FP_STRICT_END
