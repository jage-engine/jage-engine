#include <algorithm>
#include <charconv>
#include <cstdio>

#include "host_name.hpp"
#include "jage/net/web_link.hpp"
#include "jage/net/webtransport.hpp"
#include "jage/net/websocket.hpp"
#include "jage/platform/net.hpp"

namespace jage::net {
namespace {

constexpr std::string_view kPin = "sha-256=";
constexpr char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool scheme(std::string_view& text, std::string_view name) noexcept {
    if (text.size() < name.size() || !equal_names(text.substr(0, name.size()), name)) return false;
    text.remove_prefix(name.size());
    return true;
}

// Printable ASCII without what would end or split a URL.
bool url_text(std::string_view text) noexcept {
    return std::all_of(text.begin(), text.end(), [](char c) { return c > ' ' && c < 0x7f && c != '"' && c != '\\' && c != '<' && c != '>'; });
}

bool parse_pins(std::string_view text, std::vector<jage::net::Mac>& out) {
    if (!text.starts_with(kPin)) return false;
    text.remove_prefix(kPin.size());
    for (;;) {
        if (text.size() < 64) return false;
        jage::net::Mac& pin = out.emplace_back();
        for (std::size_t i = 0; i < pin.size(); ++i) {
            const char* at = text.data() + 2 * i;
            const auto [end, ec] = std::from_chars(at, at + 2, pin[i], 16);
            if (ec != std::errc() || end != at + 2) return false;
        }
        text.remove_prefix(64);
        if (text.empty()) return true;
        if (text.front() != ',' || out.size() == 8) return false;
        text.remove_prefix(1);
    }
}

}  // namespace

bool equal_names(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}

std::string_view authority_host(std::string_view authority) noexcept {
    if (authority.starts_with('[')) {
        const std::size_t close = authority.find(']');
        return close == std::string_view::npos ? std::string_view() : authority.substr(1, close - 1);
    }
    std::string_view host = authority.substr(0, authority.find(':'));
    if (host.ends_with('.')) host.remove_suffix(1);
    return host;
}

jage::net::Address unmapped(const jage::net::Address& a) noexcept {
    const bool mapped = a.kind == jage::net::Address::Kind::IPv6 && std::all_of(a.bytes.begin(), a.bytes.begin() + 10, [](std::uint8_t b) { return b == 0; }) && a.bytes[10] == 0xff && a.bytes[11] == 0xff;
    return mapped ? jage::net::Address::ipv4(a.bytes[12], a.bytes[13], a.bytes[14], a.bytes[15], a.port) : a;
}

jage::net::Address source_of(jage::net::Address a) noexcept {
    a = unmapped(a);
    a.port = 0;
    if (a.kind == jage::net::Address::Kind::IPv6) std::fill(a.bytes.begin() + 8, a.bytes.end(), std::uint8_t{0});
    return a;
}

bool forwarded_address(std::string_view header, jage::net::Address& out) noexcept {
    if (const std::size_t comma = header.rfind(','); comma != std::string_view::npos) header.remove_prefix(comma + 1);
    while (!header.empty() && (header.front() == ' ' || header.front() == '\t')) header.remove_prefix(1);
    while (!header.empty() && (header.back() == ' ' || header.back() == '\t')) header.remove_suffix(1);
    std::string_view port;
    if (header.starts_with('[')) {
        const std::size_t close = header.find(']');
        if (close == std::string_view::npos) return false;
        if (header.substr(close + 1).starts_with(':')) port = header.substr(close + 2);
        header = header.substr(1, close - 1);
    } else if (const std::size_t colon = header.find(':'); colon != std::string_view::npos && colon == header.rfind(':')) {
        port = header.substr(colon + 1);
        header = header.substr(0, colon);
    }
    jage::platform::SocketAddress a;
    if (!jage::platform::numeric_address(header, a)) return false;
    out = unmapped(jage::net::Address::from(a));
    if (std::from_chars(port.data(), port.data() + port.size(), out.port).ec != std::errc{}) out.port = 0;
    return true;
}

bool host_listed(const std::vector<std::string>& hosts, std::string_view authority) noexcept {
    if (hosts.empty()) return true;
    const std::string_view host = authority_host(authority);
    return !host.empty() && std::any_of(hosts.begin(), hosts.end(), [&](const std::string& h) { return equal_names(h, host); });
}

bool is_web_endpoint(std::string_view text) noexcept {
    std::string_view rest = text;
    return scheme(rest, "wss://") || scheme(rest, "ws://") || scheme(rest, "https://");
}

bool is_web_address(const jage::net::Address& a) noexcept {
    return a.kind == jage::net::Address::Kind::Local && (a.port == jage::net::kWebSocketPortMarker || a.port == jage::net::kWebTransportPort);
}

bool parse_web_endpoint(std::string_view text, WebEndpoint& out, std::string& error) {
    const auto refuse = [&](std::string_view why) {
        error = "the web endpoint is refused: " + std::string(why);
        return false;
    };
    WebEndpoint e;
    std::string_view rest = text;
    if (scheme(rest, "https://")) e.webtransport = true;
    else if (scheme(rest, "ws://")) e.secure = false, e.port = 80;
    else if (!scheme(rest, "wss://")) return refuse("it starts with neither wss://, ws:// nor https://");
    if (!url_text(rest)) return refuse("it holds a space, a quote or a character outside ASCII");
    if (const std::size_t hash = rest.find('#'); hash != std::string_view::npos) {
        if (!e.webtransport) return refuse("a certificate pin belongs to an https:// endpoint; wss:// takes a certificate the browser trusts");
        if (!parse_pins(rest.substr(hash + 1), e.certificate_hashes)) return refuse("its fragment is no sha-256=<64 hex digits>");
        rest = rest.substr(0, hash);
    }
    const std::size_t slash = rest.find_first_of("/?");
    const std::string_view authority = rest.substr(0, slash);
    if (slash != std::string_view::npos && rest.substr(slash) != "/") e.path = (rest[slash] == '?' ? "/jage" : "") + std::string(rest.substr(slash));
    if (authority.find('@') != std::string_view::npos) return refuse("it holds a user name, and no credential belongs in an address");
    const bool v6 = authority.starts_with('[');
    const std::string_view host = authority_host(authority);
    if (host.empty()) return refuse("it names no host");
    const std::size_t colon = authority.find(':', v6 ? authority.find(']') : 0);
    const std::string_view after = v6 ? authority.substr(authority.find(']') + 1) : std::string_view();
    if (v6 && !after.empty() && after.front() != ':') return refuse("something stands between the address and the port");
    if (colon != std::string_view::npos) {
        const std::string_view digits = authority.substr(colon + 1);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), e.port);
        if (ec != std::errc() || end != digits.data() + digits.size() || e.port == 0) return refuse("its port is not from 1 to 65535");
    }
    e.host = std::string(host);
    out = std::move(e);
    return true;
}

std::string WebEndpoint::url() const {
    const bool v6 = host.find(':') != std::string::npos;
    return std::string(webtransport ? "https://" : secure ? "wss://" : "ws://") + (v6 ? "[" + host + "]" : host) + ":" + std::to_string(port) + path;
}

jage::net::Address WebEndpoint::server_address() const noexcept {
    return webtransport ? jage::net::Address::local(0, jage::net::kWebTransportPort) : jage::net::Address::local(1, jage::net::kWebSocketPortMarker);
}

}  // namespace jage::net
