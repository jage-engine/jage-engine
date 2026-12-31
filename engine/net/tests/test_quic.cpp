#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "net_fixture.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/timing.hpp"
#include "jage/net/quic.hpp"
#include "third_party.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

namespace {

struct Got {
    ClientIndex client = 0;
    std::uint8_t channel = 0;
    std::string data;
};

template <class Endpoint>
void collect(Endpoint& endpoint, std::vector<Got>& out) {
    Event e;
    while (endpoint.poll(e))
        if (e.kind == Event::Kind::Message) out.push_back({e.client, e.channel, std::string(reinterpret_cast<const char*>(e.data.data()), e.data.size())});
}

bool has(const std::vector<Got>& got, std::uint8_t channel, const std::string& data) {
    return std::any_of(got.begin(), got.end(), [&](const Got& g) { return g.channel == channel && g.data == data; });
}

Bytes bytes_of(const std::string& s) { return Bytes(s.begin(), s.end()); }

}  // namespace

// WebTransport live: the whole transport over HTTP/3 on ngtcp2 and picotls, real UDP on loopback, server and client from one stack.
JAGE_TEST(webtransport, live_quic) {
    const auto unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, unix, identity), "a self-signed P-256 certificate");
    QuicServer quic_server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    qc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;  // sanitizer builds on a loaded CI host take seconds per handshake
    std::string error;
    check(quic_server.open(qc, error), "the QUIC server binds");
    WebTransportServerConfig sw;
    sw.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    WebTransportServerLink server_link(quic_server, sw);
    const Key key = test_key(11);
    ServerConfig sc;
    sc.token_keys = {{0, key}};
    sc.public_addresses = {Address::local(1)};
    Server server(sc);
    server.add_link(server_link);

    QuicClientConfig cc;
    cc.certificate_hashes = {identity.leaf_sha256()};
    cc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    std::unique_ptr<QuicConnection> quic = quic_connect(quic_server.local_address(), cc, platform::monotonic_ns(), error);
    check(quic != nullptr, "the QUIC client starts");
    if (!quic) return;
    WebTransportClientConfig wc;
    wc.origin = "https://play.example";
    wc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    WebTransportClientLink client_link(*quic, wc);
    Client client(client_link);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const Address identity_address = Address::local(1);
    TokenRequest r;
    r.client_id = 21;
    r.now_unix = unix;
    r.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    r.servers = std::span<const Address>(&identity_address, 1);
    check(issue_connect_token(key, r, token), "token");
    check(client.connect(token, platform::monotonic_ns(), client_link.server_address()), "the token parses");

    std::string big(5000, 'q');
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>('a' + i % 26);
    std::vector<Got> at_server, at_client;
    bool sent = false, answered = false;
    const std::int64_t start = platform::monotonic_ns(), deadline = start + jage::test::kNetworkBudgetNs;
    std::int64_t connected_at = 0, last_snapshot = 0;
    ClientIndex to = 0;
    auto done = [&] {
        return has(at_server, 0, "hello over quic") && has(at_server, 1, "snapshot over quic") && has(at_server, 2, big) && has(at_client, 0, "reply over quic") &&
               has(at_client, 1, "server snapshot") && has(at_client, 2, big);
    };
    while (platform::monotonic_ns() < deadline && !done()) {
        const std::int64_t now = platform::monotonic_ns();
        client.update(now);
        server.update(now);
        collect(server, at_server);
        collect(client, at_client);
        if (client.state() == ClientState::Connected && !sent) {
            connected_at = now;
            sent = client.send(0, bytes_of("hello over quic")) == SendResult::Queued && client.send(2, bytes_of(big)) == SendResult::Queued;
        }
        if (!answered && has(at_server, 0, "hello over quic")) {
            to = at_server.front().client;
            answered = server.send(to, 0, bytes_of("reply over quic")) == SendResult::Queued && server.send(to, 2, bytes_of(big)) == SendResult::Queued;
        }
        if (sent && now - last_snapshot > 20'000'000) {  // snapshots are unreliable: a game sends them every tick
            last_snapshot = now;
            if (!has(at_server, 1, "snapshot over quic")) (void)client.send(1, bytes_of("snapshot over quic"));
            if (answered && !has(at_client, 1, "server snapshot")) (void)server.send(to, 1, bytes_of("server snapshot"));
        }
        platform::sleep_ns(200'000);
    }
    std::printf("webtransport: live QUIC session connected in %.1f ms, %zu messages at the server, %zu at the client, datagram payload %zu bytes\n",
                connected_at != 0 ? static_cast<double>(connected_at - start) / 1e6 : -1.0, at_server.size(), at_client.size(), quic->max_datagram_size());
    check(quic->established() && client_link.state() == WebTransportState::Open && client_link.status() == 200, "QUIC, TLS 1.3 and the CONNECT request complete");
    check(client.state() == ClientState::Connected, "the transport's handshake runs inside WebTransport datagrams on real QUIC");
    check(has(at_server, 0, "hello over quic") && has(at_server, 1, "snapshot over quic") && has(at_server, 2, big), "the server gets every channel, the fragmented message whole");
    check(has(at_client, 0, "reply over quic") && has(at_client, 1, "server snapshot") && has(at_client, 2, big), "the client gets every channel");
    check(quic->max_datagram_size() >= kMinDatagram && client_link.max_datagram(client_link.server_address()) >= kMinDatagram, "a QUIC datagram holds a transport packet (ngtcp2 validates the path size)");

    QuicClientConfig wrong;
    Mac other = identity.leaf_sha256();
    other[0] ^= 1;
    wrong.certificate_hashes = {other};
    std::unique_ptr<QuicConnection> refused = quic_connect(quic_server.local_address(), wrong, platform::monotonic_ns(), error);
    check(refused != nullptr, "the second client starts");
    const std::int64_t until = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;  // ends at the refusal; slow builds need seconds
    while (refused && !refused->closed() && platform::monotonic_ns() < until) {
        refused->poll(platform::monotonic_ns());
        server.update(platform::monotonic_ns());
        platform::sleep_ns(500'000);
    }
    check(refused && refused->closed() && !refused->established(), "a certificate that does not match the pin ends the handshake");
    client.disconnect();
    for (const std::int64_t give_up = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; client.state() != ClientState::Disconnected && platform::monotonic_ns() < give_up;) {
        client.update(platform::monotonic_ns());
        server.update(platform::monotonic_ns());
        platform::sleep_ns(1'000'000);
    }
    check(client.state() == ClientState::Disconnected, "a clean disconnect");
}

// `jage net connect --webtransport` against a host serving WebTransport: the agent surface reaches browsers' transport too.
JAGE_TEST(cli, connect_webtransport) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer quic_server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    qc.handshake_timeout_ns = 180'000'000'000;  // sanitizer builds on a loaded CI host take seconds per handshake
    std::string error;
    check(quic_server.open(qc, error), "binds");
    WebTransportServerConfig wc;
    wc.handshake_timeout_ns = 180'000'000'000;
    WebTransportServerLink link(quic_server, wc);
    const Key key = test_key(12);
    ServerConfig sc;
    sc.token_keys = {{kDefaultTokenKeyId, key}};
    sc.public_addresses = {Address::ipv4(127, 0, 0, 1, 9)};
    Server server(sc);
    server.add_link(link);
    std::atomic<bool> stop{false};
    jage::test::Thread t([&] {
        while (!stop.load()) {
            server.update(platform::monotonic_ns());
            Event e;
            while (server.poll(e))
                if (e.kind == Event::Kind::Message) (void)server.send(e.client, e.channel, e.data);
            platform::sleep_ns(200'000);
        }
    });
    auto hex = [](std::span<const std::uint8_t> b) {
        std::string s;
        char x[3];
        for (std::uint8_t v : b) {
            std::snprintf(x, sizeof x, "%02x", v);
            s += x;
        }
        return s;
    };
    const std::string self = platform::executable_path(), k = "env:JAGE_TEST_NET_TOKEN_KEY", pin = hex(identity.leaf_sha256()), at = to_string(quic_server.local_address());
    check(platform::set_env("JAGE_TEST_NET_TOKEN_KEY", hex(key)), "the token key's variable is set");
    const std::string_view args[] = {"net", "connect", "127.0.0.1:9", "--key", k, "--webtransport", at, "--cert-sha256", pin, "--messages", "10", "--seconds", "180", "--timeout", "180", "--json"};
    platform::ProcessResult r;
    const bool ran = jage::test::run_process(self, args, r);
    check(platform::unset_env("JAGE_TEST_NET_TOKEN_KEY"), "the token key's variable is cleared");
    stop = true;
    t.join();
    check(ran && r.stdout_text.find("\"connected\":true") != std::string::npos && r.stdout_text.find("\"echoed\":10") != std::string::npos, "net connect echoes over WebTransport");
}

// A handshake budget longer than the idle timeout holds: a server that answers after the idle timeout still completes the handshake.
JAGE_TEST(webtransport, handshake_budget_outlasts_the_idle_timeout) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    qc.idle_timeout_ns = 1'000'000'000;
    qc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    std::string error;
    check(server.open(qc, error), "binds");
    QuicClientConfig cc;
    cc.certificate_hashes = {identity.leaf_sha256()};
    cc.idle_timeout_ns = 1'000'000'000;
    cc.handshake_timeout_ns = jage::test::kNetworkBudgetNs;
    std::unique_ptr<QuicConnection> client = quic_connect(server.local_address(), cc, platform::monotonic_ns(), error);
    check(client != nullptr, "the client starts");
    if (client == nullptr) return;
    // the server is not polled for three idle timeouts, as a loaded host starves it: the client keeps trying
    const std::int64_t silent_until = platform::monotonic_ns() + 3'000'000'000;
    while (platform::monotonic_ns() < silent_until) {
        client->poll(platform::monotonic_ns());
        platform::sleep_ns(1'000'000);
    }
    check(!client->closed(), "the client is still in its handshake after three idle timeouts");
    std::unique_ptr<QuicConnection> accepted;
    const std::int64_t give_up = platform::monotonic_ns() + jage::test::kNetworkBudgetNs;
    while (!client->established() && !client->closed() && platform::monotonic_ns() < give_up) {
        server.poll(platform::monotonic_ns());
        if (std::unique_ptr<QuicConnection> c = server.accept()) accepted = std::move(c);
        client->poll(platform::monotonic_ns());
        platform::sleep_ns(1'000'000);
    }
    check(client->established(), "the handshake completes when the server answers");
}

// A peer that is away says nothing for up to kAwaySeconds: the QUIC connection under its session waits longer than that, and not for ever.
JAGE_TEST(webtransport, a_quic_connection_outlives_a_peer_that_is_away) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    std::string error;
    check(server.open(qc, error), "binds");
    QuicClientConfig cc;
    cc.certificate_hashes = {identity.leaf_sha256()};
    std::int64_t now = platform::monotonic_ns();
    std::unique_ptr<QuicConnection> client = quic_connect(server.local_address(), cc, now, error), accepted;
    check(client != nullptr, "the client starts");
    if (client == nullptr) return;
    const auto both = [&](int rounds, const auto& done) {
        for (int i = 0; i < rounds && !done(); ++i) {
            now += kMs;
            server.poll(now);
            if (std::unique_ptr<QuicConnection> c = server.accept()) accepted = std::move(c);
            client->poll(now);
            platform::sleep_ns(200'000);
        }
        return done();
    };
    check(both(4000, [&] { return client->established() && accepted != nullptr && accepted->established(); }), "the handshake completes");
    (void)both(200, [] { return false; });
    // what a session above sends every 100 ms: without it the two phases of silence are one to the end that waited first
    const auto speak = [&] {
        const std::uint8_t word[1] = {1};
        check(client->datagram_send(word) && accepted->datagram_send(word), "each end speaks again");
    };
    const auto alone = [&](std::uint32_t seconds, const auto& poll) {
        for (std::uint32_t i = 0; i < seconds * 10; ++i) poll(now += 100 * kMs);
    };
    alone(kAwaySeconds, [&](std::int64_t at) { server.poll(at); });
    check(!accepted->closed(), "the server keeps a client that is away");
    speak();
    (void)both(200, [] { return false; });
    check(!accepted->closed() && !client->closed(), "both go on");
    alone(kAwaySeconds, [&](std::int64_t at) { client->poll(at); });
    check(!client->closed(), "the client keeps a server that is away");
    speak();
    (void)both(200, [] { return false; });
    check(!accepted->closed() && !client->closed(), "both go on again");
    alone(2 * kLinkIdleSeconds, [&](std::int64_t at) { server.poll(at); });
    check(accepted->closed(), "a peer that never comes back is given up");
}

// A client whose WebTransport session failed under its handshake ends with ConnectFailed at once, not after the connect budget.
JAGE_TEST(webtransport, failed_link_ends_the_connect) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer quic_server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    std::string error;
    check(quic_server.open(qc, error), "binds");
    QuicClientConfig wrong;
    Mac other = identity.leaf_sha256();
    other[0] ^= 1;
    wrong.certificate_hashes = {other};
    // a miss runs the whole connect again
    jage::test::timing_bound("net.webtransport failed link ends the connect", jage::test::Bound::Below, 25, "s", [&] {
        std::unique_ptr<QuicConnection> quic = quic_connect(quic_server.local_address(), wrong, platform::monotonic_ns(), error);
        check(quic != nullptr, "the client starts");
        if (!quic) return 0.0;
        WebTransportClientLink link(*quic);
        Client client(link);
        const Key key = test_key(14);
        const Address identity_address = Address::local(1);
        TokenRequest r;
        r.client_id = 31;
        r.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        r.timeout_seconds = 120;
        r.expire_seconds = 120;
        r.servers = std::span<const Address>(&identity_address, 1);
        std::array<std::uint8_t, kConnectTokenBytes> token{};
        check(issue_connect_token(key, r, token) && client.connect(token, platform::monotonic_ns(), link.server_address()), "the token parses");
        const std::int64_t start = platform::monotonic_ns(), until = start + jage::test::kNetworkBudgetNs;
        while (client.state() != ClientState::Disconnected && platform::monotonic_ns() < until) {
            client.update(platform::monotonic_ns());
            quic_server.poll(platform::monotonic_ns());
            platform::sleep_ns(500'000);
        }
        check(link.closed() && !quic->established(), "the pin refused the certificate");
        check(client.state() == ClientState::Disconnected && client.last_reason() == DisconnectReason::ConnectFailed, "the client reports a failed connect while its 120 s budget is untouched");
        return static_cast<double>(platform::monotonic_ns() - start) / 1e9;
    });
}

// Identities: a PEM chain and SEC1 key load; a key of another certificate is refused.
JAGE_TEST(webtransport, identity) {
    QuicIdentity a, b;
    check(make_self_signed_identity("jage.test", 7, 1'800'000'000, a) && make_self_signed_identity("other.test", 7, 1'800'000'000, b), "two identities");
    // Bug: without an extensions block Chrome ended the handshake with "certificate unknown", whatever the page pinned.
    constexpr std::uint8_t kNoAuthority[] = {0xa3, 0x10, 0x30, 0x0e, 0x30, 0x0c, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x02, 0x30, 0x00};
    check(std::ranges::search(a.chain.front(), kNoAuthority).size() == sizeof kNoAuthority, "a certificate a browser parses");
    auto pem = [](const std::string& label, const Bytes& der) {
        std::string b64(der.size() * 4 / 3 + 8, '\0');
        sodium_bin2base64(b64.data(), b64.size(), der.data(), der.size(), sodium_base64_VARIANT_ORIGINAL);
        b64.resize(std::strlen(b64.c_str()));
        return "-----BEGIN " + label + "-----\n" + b64 + "\n-----END " + label + "-----\n";
    };
    auto sec1 = [](const QuicIdentity& id) {
        Bytes der = {0x30, 0x25, 0x02, 0x01, 0x01, 0x04, 0x20};
        der.insert(der.end(), id.private_key.begin(), id.private_key.end());
        return der;
    };
    QuicIdentity loaded;
    check(load_pem_identity(pem("CERTIFICATE", a.chain.front()), pem("EC PRIVATE KEY", sec1(a)), loaded) && loaded.leaf_sha256() == a.leaf_sha256() && loaded.private_key == a.private_key,
          "a PEM certificate and its SEC1 key load");
    check(!load_pem_identity(pem("CERTIFICATE", a.chain.front()), pem("EC PRIVATE KEY", sec1(b)), loaded), "a key of another certificate is refused");
}
