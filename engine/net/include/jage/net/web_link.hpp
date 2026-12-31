#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/net/crypto.hpp"
#include "jage/net/link.hpp"

// Web sessions as datagram links (manual 25, "Browser clients"): one address for a page and a desktop client, and a server's listeners for both.
namespace jage::net {

// wss://host[:port][/path] or ws:// is WebSocket, https://host[:port][/path] WebTransport; a fragment #sha-256=<64 hex>[,<64 hex>] pins the
// certificate of a WebTransport server that no authority signed.
struct WebEndpoint {
    bool webtransport = false;
    bool secure = true;  // false for ws:// alone
    std::string host;    // an IPv6 address without its brackets
    std::uint16_t port = 443;
    std::string path = "/jage";
    std::vector<jage::net::Mac> certificate_hashes;
    [[nodiscard]] std::string url() const;  // what the browser gets: the port always named, no pin
    [[nodiscard]] jage::net::Address server_address() const noexcept;  // the server's address on the link, for Client::connect
};
[[nodiscard]] bool is_web_endpoint(std::string_view text) noexcept;  // its scheme alone
[[nodiscard]] bool parse_web_endpoint(std::string_view text, WebEndpoint& out, std::string& error);

// A client link that opens while the transport already repeats its connect request; closed() once the session failed or ended. In a page the
// browser's own WebSocket and WebTransport carry it, elsewhere the engine's, whose WebTransport trusts a pinned certificate only.
class WebLink : public jage::net::Link {
public:
    enum class State : std::uint8_t { Opening, Open, Closed };
    [[nodiscard]] virtual State state() const = 0;
    [[nodiscard]] virtual std::string failure() const = 0;  // why it closed, empty for a close either side asked for
};
[[nodiscard]] std::unique_ptr<WebLink> open_web_link(const WebEndpoint& endpoint, int timeout_ms, std::string& error);

// A peer that reached this process through a web session, or the server at the other end of one: never an in-process peer.
[[nodiscard]] bool is_web_address(const jage::net::Address& a) noexcept;

// What a server's web listeners check and present. Both lists are asked for: a page of any site can address this server, and the browser
// tells which site and which name it used; the one entry "*" switches a check off.
struct WebListenerOptions {
    std::vector<std::string> hosts;    // names a client may address the server by: the TLS server name, Host and :authority without the port
    std::vector<std::string> origins;  // sites whose pages may connect, "https://play.example"; a native client names none and passes over WebTransport alone
    std::string certificate;           // WebTransport: a PEM file with a P-256 certificate chain; empty: self-signed for 14 days, which a page pins
    std::string certificate_key;       // its PEM key file
    std::vector<std::string> proxies;  // WebSocket: numeric addresses of TLS proxies on other machines, whose X-Forwarded-For names the player's
    std::uint32_t max_clients = 64;    // the server's: a listener holds that many sessions and 256 more, 32 of one address without a joined client; when full the oldest such one closes for a new one
    int join_timeout_ms = 10000;       // a session whose client has not joined the game by then is closed
};
struct WebListener {
    std::unique_ptr<jage::net::Link> link;
    std::uint16_t port = 0;          // the port a bind to 0 got
    std::string certificate_sha256;  // WebTransport: the leaf's hash in hex, what #sha-256= takes
};
// Plain WebSocket for a TLS proxy in front of it, which gives pages their wss: on the same machine `bind` is a loopback address.
[[nodiscard]] bool listen_websocket(const jage::net::Address& bind, const WebListenerOptions& options, WebListener& out, std::string& error);
[[nodiscard]] bool listen_webtransport(const jage::net::Address& bind, const WebListenerOptions& options, WebListener& out, std::string& error);

}  // namespace jage::net
