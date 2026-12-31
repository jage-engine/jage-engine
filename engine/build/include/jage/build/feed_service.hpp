#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/build/feed.hpp"

// The feed service of export and engine packages and its accounts (manual 28, "Feeds"); jage links it, a player never.
namespace jage::build {

// The feed service: GET /v1/index, /v1/package-index and /v1/packages/<class>/<file> with a bearer token per account, the classes an operator granted.
struct FeedServiceConfig {
    std::string state;                                       // accounts.json and audit.jsonl
    std::vector<std::pair<std::string, std::string>> feeds;  // class and its folder feed
    std::vector<std::uint8_t> tls_pkcs12;                    // https (macOS and Windows); without it only a loopback address is served
    std::string tls_password;
    std::uint32_t requests_per_minute = 120;                 // per account
    std::uint32_t failures_per_minute = 60;                  // refused tokens, all callers together
    unsigned workers = 0;                                    // requests answered at once, each archive whole in memory; 0: 4
    std::vector<std::string> listing_keys;                  // verification keys for the optional version 1 tool listing
    std::function<std::int64_t()> clock;                     // Unix seconds; empty: the wall clock
};
class FeedService {
public:
    FeedService();
    ~FeedService();
    FeedService(const FeedService&) = delete;
    FeedService& operator=(const FeedService&) = delete;
    [[nodiscard]] bool start(const FeedServiceConfig& config, std::string_view bind_address, std::uint16_t port, std::string& error);
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool secure() const noexcept;
    void serve(const std::atomic<bool>& stop);
    // One request answered without a connection.
    void answer(const assets::http::Request& request, assets::http::Response& response);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Accounts of a feed service, kept in <state>/accounts.json; every change is a line of <state>/audit.jsonl naming its operator.
struct FeedAccount {
    std::string name;
    std::vector<std::string> classes;  // sorted
    std::string token_sha256;          // empty: no token
    std::int64_t token_expires = 0;    // Unix seconds
};
[[nodiscard]] bool feed_accounts(std::string_view state, std::vector<FeedAccount>& out, std::string& error);
enum class FeedAccountChange : std::uint8_t { Add, Grant, Revoke, Remove };
[[nodiscard]] bool change_feed_account(std::string_view state, FeedAccountChange change, std::string_view name, std::string_view access, std::string_view by, std::int64_t now, std::string& error);
// A new token for the account in place of its old one, valid `days`; the token is returned once and only its SHA-256 is kept.
[[nodiscard]] bool issue_feed_token(std::string_view state, std::string_view name, std::uint32_t days, std::string_view by, std::int64_t now, std::string& token, std::int64_t& expires, std::string& error);

}  // namespace jage::build
