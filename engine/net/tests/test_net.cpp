#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "net_fixture.hpp"
#include "jage/net/crypto.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;

namespace {

Bytes hex(std::string_view h) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> arr(std::string_view h) {
    std::array<std::uint8_t, N> a{};
    const Bytes b = hex(h);
    std::memcpy(a.data(), b.data(), N);
    return a;
}

}  // namespace

// RFC 8439 2.5.2, 2.8.2 and RFC 7748 5.2, 6.1 vectors against the libsodium-backed API, and a low-order point refused.
JAGE_TEST(crypto, vectors) {
    const auto pkey = arr<32>("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
    const std::string_view msg = "Cryptographic Forum Research Group";
    std::uint8_t tag[16];
    poly1305(pkey.data(), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size()), tag);
    check(Bytes(tag, tag + 16) == hex("a8061dc1305136c6c22b8baf0c0127a9"), "poly1305 vector");

    const Key key = arr<32>("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    const Nonce nonce = arr<12>("070000004041424344454647");
    const Bytes ad = hex("50515253c0c1c2c3c4c5c6c7");
    const std::string_view text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    Bytes sealed(text.size() + kTagBytes);
    aead_seal(key, nonce, ad, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), sealed);
    check(Bytes(sealed.begin(), sealed.begin() + 16) == hex("d31a8d34648e60db7b86afbc53ef7ec2"), "aead ciphertext prefix");
    check(Bytes(sealed.end() - 16, sealed.end()) == hex("1ae10b594f09e26a7e902ecbd0600691"), "aead tag");
    Bytes opened(text.size());
    check(aead_open(key, nonce, ad, sealed, opened), "aead opens");
    check(std::string_view(reinterpret_cast<const char*>(opened.data()), opened.size()) == text, "aead round trip");
    sealed[5] ^= 1;
    check(!aead_open(key, nonce, ad, sealed, opened), "a flipped bit fails the tag");

    const auto scalar = arr<32>("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
    const auto point = arr<32>("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
    std::uint8_t out[32];
    check(x25519(out, scalar.data(), point.data()), "x25519 accepts the vector point");
    check(Bytes(out, out + 32) == hex("c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"), "x25519 vector");
    const auto alice = arr<32>("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    check(x25519(out, alice.data()), "x25519 base point");
    check(Bytes(out, out + 32) == hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"), "x25519 base point");
    const std::uint8_t low_order[32] = {};
    check(!x25519(out, alice.data(), low_order), "a low-order point is refused");
}

// The handshake: a sealed token, challenge and response, welcome; and every way a token is refused.
JAGE_TEST(handshake, claims_extend_the_old_twenty_bytes_with_three_bounded_identities) {
    TokenClaims sealed{23, 45, kClaimOperatorExemption | kClaimUnprotectedPlatform};
    std::array<std::uint8_t, kUserDataBytes> data{};
    for (std::size_t i = 0; i < 3; ++i) {
        sealed.identities[i].provider = i + 1;
        std::memset(sealed.identities[i].subject.data(), 'x', 68);
    }
    sealed.claim = 0x8000'0001;
    write_claims(sealed, data);
    const auto read = read_claims(data);
    check(read.flags == 6 && data[20] == 3 && data[21] == 1 && data[29] == 68 && read.identities[2].provider == 3 &&
          read.identities[2].subject == sealed.identities[2].subject && read.claim == 0x8000'0001, "the last subject and the claim fit the token");
    const auto old = read_claims(std::span(data).first(20));
    check(old.account == 23 && old.character == 45 && !old.identities.front().provider && old.claim == 0, "old user data has no provider");
    data[29] = 250;
    check(!read_claims(data).identities.front().provider, "a bad length cannot cross the end");
}

JAGE_TEST(handshake, tokens) {
    World w(2);
    LoopbackLink link_a(w.hub, 100), link_b(w.hub, 101), link_c(w.hub, 102), link_d(w.hub, 103);
    Client a(link_a, w.config);
    check(connect(w, a, 42), "client connects with a valid token");
    Event e;
    bool connected = false;
    while (w.server->poll(e))
        if (e.kind == Event::Kind::Connected) {
            connected = true;
            check(e.client_id == 42 && e.data.size() == kUserDataBytes && e.data[0] == 42 && e.data[255] == 0xab, "the token's client id and user data reach the server");
        }
    check(connected && w.server->client_count() == 1, "the server reports the connection");

    // the same token from another address is a replay
    Client thief(link_b, w.config);
    const auto token = w.token(43);
    check(a.state() == ClientState::Connected, "first client stays");
    Client b(link_c, w.config);
    check(b.connect(token, w.now), "token parses");
    for (int i = 0; i < 20; ++i) w.step(kMs, b);
    check(b.state() == ClientState::Connected, "second client connects");
    check(thief.connect(token, w.now), "the stolen token parses");
    for (int i = 0; i < 300; ++i) w.step(kMs, thief);
    check(thief.state() != ClientState::Connected && w.server->stats().dropped_replay > 0, "a replayed token from another address is dropped");

    // the server is full: denied
    Client c(link_d, w.config);
    check(c.connect(w.token(44), w.now), "token parses");
    for (int i = 0; i < 100 && c.state() != ClientState::Disconnected; ++i) w.step(kMs, c);
    check(c.state() == ClientState::Disconnected && c.last_reason() == DisconnectReason::Denied, "a full server denies");

    // an expired token, a token sealed with another key, a token for another server
    World w2(2);
    LoopbackLink l1(w2.hub, 200), l2(w2.hub, 201), l3(w2.hub, 202);
    Client expired(l1, w2.config), forged(l2, w2.config), elsewhere(l3, w2.config);
    check(expired.connect(w2.token(1, 5), w2.now), "token parses");
    g_unix += 10;
    check(forged.connect(w2.token(2, 30, 10, test_key(99)), w2.now), "token parses");
    check(elsewhere.connect(w2.token(3, 30, 10, {}, Address::local(9)), w2.now, Address::local(1)), "token parses");
    for (int i = 0; i < 300; ++i) w2.step(kMs, expired, forged, elsewhere);
    check(expired.state() != ClientState::Connected && w2.server->stats().dropped_expired > 0, "an expired token is dropped");
    check(forged.state() != ClientState::Connected && elsewhere.state() != ClientState::Connected && w2.server->stats().dropped_token >= 2, "a foreign key or server is dropped");
    check(w2.server->client_count() == 0, "nothing connected");
}

JAGE_TEST(handshake, an_arrival_is_reserved_only_for_its_account_and_character) {
    World w(1);
    LoopbackLink first(w.hub, 100), wrong(w.hub, 101), right(w.hub, 102), extra(w.hub, 103);
    Client resident(first, w.config), stranger(wrong, w.config), guest(right, w.config), another(extra, w.config);
    check(connect(w, resident, 42), "the only login place is taken");
    check(!w.server->reserve_handover(12, 45, false) && w.server->reserve_handover(12, 45, true), "only game travel gets headroom");
    check(!w.server->handover_room(false) && w.server->handover_room(true) && !w.server->reserve_handover(13, 45, true), "a character reserved for another account is no want of room");
    const auto join = [&](Client& client, std::uint64_t id, TokenClaims claims) {
        const auto address = Address::local(1);
        TokenRequest r;
        r.client_id = id;
        r.now_unix = g_unix;
        r.servers = std::span<const Address>(&address, 1);
        write_claims(claims, r.user_data);
        std::array<std::uint8_t, kConnectTokenBytes> token{};
        check(issue_connect_token(w.key, r, token) && client.connect(token, w.now), "the sealed ticket starts a handshake");
        for (int i = 0; i < 200 && client.state() != ClientState::Connected && client.state() != ClientState::Disconnected; ++i) w.step(kMs, client);
    };
    join(stranger, 43, {11, 45, 0});
    check(stranger.last_reason() == DisconnectReason::Denied, "another account cannot take the reservation");
    join(guest, 44, {12, 45, 0});
    check(guest.state() == ClientState::Connected && w.server->client_count() == 2 && w.server->login_limit() == 1, "the named arrival enters once");
    guest.disconnect();
    for (int i = 0; i < 200 && w.server->client_count() != 1; ++i) w.step(kMs, resident, guest);
    join(another, 46, {12, 45, 0});
    check(w.server->client_count() == 1 && another.last_reason() == DisconnectReason::Denied, "a second ticket cannot reuse the reservation");
}

// A client whose host stalls (a scene loading) still connects: the handshake's deadline counts only the updates it got.
JAGE_TEST(handshake, host_stalls) {
    World w(2);
    LoopbackLink link(w.hub, 100);
    Client c(link, w.config);
    check(c.connect(w.token(7), w.now), "the token parses");
    w.now += 12 * 1000 * kMs;
    w.server->update(w.now);
    c.update(w.now);
    for (int i = 0; i < 3; ++i) w.step(kMs, c);
    w.now += 11 * 1000 * kMs;
    for (int i = 0; i < 200 && c.state() != ClientState::Connected; ++i) w.step(kMs, c);
    check(c.state() == ClientState::Connected, "it connects after a 12 s stall before its first update and an 11 s stall in the handshake");
}
