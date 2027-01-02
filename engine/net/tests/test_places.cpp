#include <memory>
#include <string>

#include "net_fixture.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;

namespace {

using Ticket = std::array<std::uint8_t, kConnectTokenBytes>;

// A token as an account service seals it: its own client id, the player's account and character.
Ticket ticket(const Key& key, std::uint64_t client_id, std::uint64_t account, std::uint64_t character, std::uint64_t unix_time) {
    const Address server = Address::local(1);
    TokenRequest r;
    r.client_id = client_id;
    r.now_unix = unix_time;
    r.servers = std::span<const Address>(&server, 1);
    write_claims({account, character}, r.user_data);
    Ticket t{};
    check(issue_connect_token(key, r, t), "the token is sealed");
    return t;
}

struct Guest {
    LoopbackLink link;
    Client client;
    Guest(World& w, std::uint32_t address) : link(w.hub, address), client(link, w.config) {}
    void ask(World& w, std::uint64_t client_id, std::uint64_t account, std::uint64_t character) { check(client.connect(ticket(w.key, client_id, account, character, g_unix), w.now), "a handshake starts"); }
    [[nodiscard]] bool over() const { return client.state() == ClientState::Connected || client.state() == ClientState::Disconnected; }
    // whether the login got in
    bool join(World& w, std::uint64_t client_id, std::uint64_t account, std::uint64_t character) {
        ask(w, client_id, account, character);
        for (int i = 0; i < 400 && !over(); ++i) w.step(kMs, client);
        return client.state() == ClientState::Connected;
    }
    [[nodiscard]] bool denied() const { return client.state() == ClientState::Disconnected && client.last_reason() == DisconnectReason::Denied; }
};

}  // namespace

// A place kept for an arrival that will not come is free at once, for the next login; only its own account gives it back.
JAGE_TEST(places, a_released_place_goes_to_the_next_login) {
    World w(2);
    Guest resident(w, 100), early(w, 101), next(w, 102), late(w, 103);
    check(resident.join(w, 1, 10, 40), "one place is taken");
    check(w.server->reserve_handover(12, 45, false) && !w.server->handover_room(false), "the other is kept for an arrival");
    check(!early.join(w, 2, 13, 46) && early.denied(), "a login finds the server full");
    check(!w.server->release_handover(13, 45) && !w.server->release_handover(12, 46) && !w.server->handover_room(false), "another account or character gives nothing back");
    check(w.server->release_handover(12, 45) && w.server->handover_room(false), "given back, the place is free");
    check(!w.server->release_handover(12, 45), "once");
    check(next.join(w, 3, 13, 46) && w.server->client_count() == 2, "the next login has it");
    check(!late.join(w, 4, 12, 45) && late.denied(), "the arrival has none any more");
}
