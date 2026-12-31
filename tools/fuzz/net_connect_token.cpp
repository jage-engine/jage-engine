// The connect token a client receives over HTTPS: parse_connect_token on any bytes, which are cut or padded to the token's size half the time.
#include <string>

#include "fuzz.hpp"
#include "jage/net/token.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::net::ConnectToken token;
    (void)jage::net::parse_connect_token(input, token);
    std::vector<std::uint8_t> exact(input.begin(), input.end());
    exact.resize(jage::net::kConnectTokenBytes);
    (void)jage::net::parse_connect_token(exact, token);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const jage::net::Address server = jage::net::Address::ipv4(127, 0, 0, 1, 40000);
    jage::net::TokenRequest request;
    request.client_id = 7;
    request.now_unix = 1700000000;
    request.servers = std::span<const jage::net::Address>(&server, 1);
    jage::net::Key key{};
    std::array<std::uint8_t, jage::net::kConnectTokenBytes> token{};
    if (!jage::net::issue_connect_token(key, request, token)) return {};
    return {jage::fuzz::Bytes(token.begin(), token.end())};
}

}  // namespace

JAGE_FUZZ_HARNESS(net_connect_token, run, seeds);
