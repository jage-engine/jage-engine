// The address text of the transport (1.2.3.4:5, [::1]:5, local:7): parse_address on literals only, since a host name would resolve over the network.
#include <string>

#include "fuzz.hpp"
#include "jage/net/link.hpp"

namespace {

// A host that is no number would go to the resolver: only dotted quads with groups up to 255 and bracketed IPv6 (which holds a colon) pass.
bool is_numeric_host(std::string_view host, bool bracketed) {
    if (bracketed) {
        if (host.find(':') == std::string_view::npos) return false;
        for (const char c : host)
            if (!((c >= '0' && c <= '9') || c == '.' || c == ':' || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
        return true;
    }
    int groups = 1, value = 0, digits = 0;
    for (const char c : host) {
        if (c == '.') {
            if (digits == 0 || ++groups > 4) return false;
            value = 0;
            digits = 0;
        } else if (c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            if (++digits > 3 || value > 255) return false;
        } else {
            return false;
        }
    }
    return groups == 4 && digits > 0;
}

bool is_literal(std::string_view text) {
    if (text.starts_with("local:")) return true;
    if (text.starts_with("[")) {
        const std::size_t close = text.find(']');
        return close != std::string_view::npos && is_numeric_host(text.substr(1, close - 1), true);
    }
    const std::size_t colon = text.rfind(':');
    return colon != std::string_view::npos && is_numeric_host(text.substr(0, colon), false);
}

int run(std::span<const std::uint8_t> input) {
    const std::string_view text = jage::fuzz::text_of(input);
    jage::net::Address a;
    if (is_literal(text) && jage::net::parse_address(text, a)) (void)jage::net::to_string(a);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of("127.0.0.1:40000"), jage::fuzz::bytes_of("[::1]:7447"), jage::fuzz::bytes_of("local:7:5")}; }

}  // namespace

JAGE_FUZZ_HARNESS(net_address, run, seeds);
