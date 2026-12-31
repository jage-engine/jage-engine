#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>

#include "net_fixture.hpp"
#include "jage/net/webtransport.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;

namespace {

Bytes hex(std::string_view h) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}

Bytes bytes_of(std::string_view s) { return Bytes(s.begin(), s.end()); }

std::string text_of(std::span<const std::uint8_t> b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

// QUIC on a 1200-byte path: a DATAGRAM frame carries about 1150 bytes, less than a full transport packet.
inline MemoryQuicConfig quic_path() {
    MemoryQuicConfig c;
    c.max_datagram_size = 1150;
    return c;
}

// One transport server on a WebTransport link over an in-memory QUIC listener, on the virtual clock of the world.
struct Fixture {
    World world;
    MemoryQuicConfig quic;
    MemoryQuicListener listener;
    WebTransportServerLink link;

    explicit Fixture(WebTransportServerConfig config = {}, std::uint32_t max_clients = 4, MemoryQuicConfig path = quic_path())
        : world(max_clients), quic(path), listener(path), link(listener, with_clock(std::move(config), &world)) {
        world.server->add_link(link);
    }

    static WebTransportServerConfig with_clock(WebTransportServerConfig c, World* w) {
        c.clock = [w] { return w->now; };
        return c;
    }
};

struct WtClient {
    std::unique_ptr<QuicConnection> quic;
    WebTransportClientLink link;
    Client client;
    std::uint64_t client_id;

    WtClient(Fixture& f, std::uint64_t id, WebTransportClientConfig config = {})
        : quic(f.listener.connect(Address::local(id, 5), f.quic)), link(*quic, with_clock(std::move(config), &f.world)), client(link, f.world.config), client_id(id) {}

    static WebTransportClientConfig with_clock(WebTransportClientConfig c, World* w) {
        c.clock = [w] { return w->now; };
        return c;
    }

    bool start(Fixture& f) { return client.connect(f.world.token(client_id), f.world.now, link.server_address()); }
};

struct Got {
    std::uint64_t client = 0;
    std::uint8_t channel = 0;
    std::string data;
};

template <class Endpoint>
void collect(Endpoint& endpoint, std::vector<Got>& out, std::vector<ClientIndex>* connected = nullptr) {
    Event e;
    while (endpoint.poll(e)) {
        if (e.kind == Event::Kind::Message) out.push_back({e.client, e.channel, text_of(e.data)});
        else if (e.kind == Event::Kind::Connected && connected != nullptr) connected->push_back(e.client);
    }
}

bool has(const std::vector<Got>& got, std::uint8_t channel, std::string_view data) {
    return std::any_of(got.begin(), got.end(), [&](const Got& g) { return g.channel == channel && g.data == data; });
}

// ---- raw HTTP/3 peers, for input a well-behaved client never sends

Bytes frame(std::uint64_t type, std::span<const std::uint8_t> payload) {
    Bytes out;
    h3::append_frame(out, type, payload);
    return out;
}

Bytes settings_frame(std::initializer_list<std::pair<std::uint64_t, std::uint64_t>> settings) {
    Bytes payload;
    for (const auto& [id, value] : settings) {
        h3::append_varint(payload, id);
        h3::append_varint(payload, value);
    }
    return frame(h3::kFrameSettings, payload);
}

Bytes good_settings() { return settings_frame({{h3::kSettingH3Datagram, 1}, {h3::kSettingWtEnabled, 1}}); }

std::vector<h3::Field> connect_fields(std::string_view path, std::string_view protocol, std::string_view origin = {}) {
    std::vector<h3::Field> f = {{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "game.example"}, {":path", std::string(path)}, {":protocol", std::string(protocol)}};
    if (!origin.empty()) f.push_back({"origin", std::string(origin)});
    return f;
}

Bytes headers_frame(const std::vector<h3::Field>& fields) {
    Bytes block;
    h3::qpack_encode(fields, block, true);
    return frame(h3::kFrameHeaders, block);
}

struct Raw {
    std::unique_ptr<QuicConnection> q;
    QuicStreamId request = 0;

    Raw(Fixture& f, std::uint64_t id) : q(f.listener.connect(Address::local(id, 9))) {}

    // the control stream with `settings_frame_bytes` after its type, then the two QPACK streams
    void start(const Bytes& settings_frame_bytes) {
        QuicStreamId id = 0;
        Bytes control = {0x00};
        control.insert(control.end(), settings_frame_bytes.begin(), settings_frame_bytes.end());
        check(q->open_stream(false, id) && q->stream_write(id, control, false), "raw control stream");
        for (const std::uint8_t type : {std::uint8_t{0x02}, std::uint8_t{0x03}})
            check(q->open_stream(false, id) && q->stream_write(id, std::span<const std::uint8_t>(&type, 1), false), "raw qpack stream");
    }

    void send_request(const Bytes& headers) { check(q->open_stream(true, request) && q->stream_write(request, headers, false), "raw request stream"); }

    int status() {
        std::array<std::uint8_t, 2048> buf{};
        const QuicStreamRead r = q->stream_read(request, buf);
        std::uint64_t type = 0, len = 0;
        const std::span<const std::uint8_t> all(buf.data(), r.bytes);
        std::size_t n = h3::read_varint(all, type);
        if (n == 0 || type != h3::kFrameHeaders) return -1;
        const std::size_t m = h3::read_varint(all.subspan(n), len);
        if (m == 0 || n + m + len > all.size()) return -1;
        std::vector<h3::Field> fields;
        if (h3::qpack_decode(all.subspan(n + m, static_cast<std::size_t>(len)), fields) != h3::QpackStatus::Ok) return -1;
        for (const h3::Field& field : fields)
            if (field.name == ":status") return std::stoi(field.value);
        return -1;
    }

    [[nodiscard]] bool closed_with(std::uint64_t error) const { return q->closed() && q->close_error() == error; }
};

template <class... Clients>
void steps(Fixture& f, int count, Clients&... clients) {
    for (int i = 0; i < count; ++i) f.world.step(kMs, clients...);
}

}  // namespace

// The whole transport over WebTransport sessions on in-memory QUIC: one client per codepoint set a browser has spoken.
JAGE_TEST(webtransport, transport) {
    Fixture f;
    WebTransportClientConfig c16, c07, c02;
    c16.draft = WebTransportDraft::Draft16;
    c16.origin = "https://play.example";
    c07.draft = WebTransportDraft::Draft07;
    c02.draft = WebTransportDraft::Draft02;
    c02.huffman = false;
    WtClient a(f, 101, c16), b(f, 102, c07), c(f, 103, c02);
    check(a.start(f) && b.start(f) && c.start(f), "the tokens parse");
    for (int i = 0; i < 400 && (a.client.state() != ClientState::Connected || b.client.state() != ClientState::Connected || c.client.state() != ClientState::Connected); ++i)
        f.world.step(kMs, a.client, b.client, c.client);
    check(a.client.state() == ClientState::Connected && b.client.state() == ClientState::Connected && c.client.state() == ClientState::Connected, "the handshake runs unchanged inside WebTransport datagrams");
    check(a.link.state() == WebTransportState::Open && a.link.status() == 200 && c.link.status() == 200, "the CONNECT requests are accepted with 200");
    check(f.link.session_count() == 3 && f.link.connection_count() == 3 && f.link.stats().sessions_opened == 3, "three sessions on three connections");

    std::vector<Got> at_server, at_a, at_b, at_c;
    std::vector<ClientIndex> indices;
    collect(*f.world.server, at_server, &indices);
    check(indices.size() == 3, "the server reports three connections");
    for (WtClient* w : {&a, &b, &c}) {
        const std::string tag = std::to_string(w->client_id);
        check(w->client.send(0, bytes_of("reliable-" + tag)) == SendResult::Queued, "client reliable send");
        check(w->client.send(1, bytes_of("unreliable-" + tag)) == SendResult::Queued, "client unreliable send");
    }
    for (int i = 0; i < 40; ++i) {
        f.world.step(kMs, a.client, b.client, c.client);
        collect(*f.world.server, at_server);
    }
    for (const char* id : {"101", "102", "103"}) {
        check(has(at_server, 0, std::string("reliable-") + id), "the server gets the reliable message");
        check(has(at_server, 1, std::string("unreliable-") + id), "the server gets the unreliable message");
    }

    // the server answers every client on both channels, one of them with a message that fragments
    std::string big(4000, 'x');
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>('a' + i % 23);
    for (const Got& g : at_server) {
        if (g.channel != 0) continue;
        check(f.world.server->send(static_cast<ClientIndex>(g.client), 0, bytes_of("pong-" + g.data)) == SendResult::Queued, "server reliable send");
        check(f.world.server->send(static_cast<ClientIndex>(g.client), 1, bytes_of("snapshot-" + g.data)) == SendResult::Queued, "server unreliable send");
    }
    check(f.world.server->send(indices[0], 0, bytes_of(big)) == SendResult::Queued, "a message above one datagram queues");
    for (int i = 0; i < 80; ++i) {
        f.world.step(kMs, a.client, b.client, c.client);
        collect(a.client, at_a);
        collect(b.client, at_b);
        collect(c.client, at_c);
    }
    std::size_t pongs = 0, snapshots = 0, fragments = 0;
    for (const std::vector<Got>* got : {&at_a, &at_b, &at_c}) {
        for (const Got& g : *got) {
            pongs += g.channel == 0 && g.data.starts_with("pong-reliable-");
            snapshots += g.channel == 1 && g.data.starts_with("snapshot-reliable-");
            fragments += g.channel == 0 && g.data == big;
        }
    }
    check(pongs == 3 && snapshots == 3, "every client gets the reliable and the unreliable answer");
    check(fragments == 1, "the fragmented message arrives whole");

    WebTransportSessionInfo info;
    const Address session = f.world.server->client_address(indices[0]);
    check(session.kind == Address::Kind::Local && session.port == kWebTransportPort, "a session is a local address with the WebTransport port marker");
    check(f.link.session_info(session, info) && info.path == "/jage", "the session knows its path");
    check(f.link.max_datagram_payload(session) < kMaxDatagram && f.link.max_datagram(session) >= kMinDatagram && a.link.max_datagram(a.link.server_address()) >= kMinDatagram,
          "the transport sizes its packets to the smaller WebTransport datagram");
    check(f.link.stats().send_failed == 0 && f.link.stats().dropped_oversize == 0 && a.link.stats().send_failed == 0, "no packet was too large for a datagram");
    check(a.link.stats().datagrams_in > 0 && f.link.stats().datagrams_in > 0 && f.link.stats().datagrams_out > 0, "datagrams crossed both ways");
}

// The link's queue holds 128 datagrams of one session, so one that floods costs no other its connect request.
JAGE_TEST(webtransport, a_session_has_its_share_of_the_queue) {
    Fixture f;
    WtClient loud(f, 101), quiet(f, 102);
    Address from;
    std::array<std::uint8_t, kMaxDatagram> in{};
    const std::array<std::uint8_t, 1> word{1}, other{2};
    for (int i = 0; i < 400 && (loud.link.state() != WebTransportState::Open || quiet.link.state() != WebTransportState::Open); ++i) {
        f.world.now += kMs;
        for (Link* l : {static_cast<Link*>(&f.link), static_cast<Link*>(&loud.link), static_cast<Link*>(&quiet.link)}) (void)l->receive(from, in);
    }
    check(loud.link.state() == WebTransportState::Open && quiet.link.state() == WebTransportState::Open, "two sessions open");
    for (int i = 0; i < 200; ++i) (void)loud.link.send(loud.link.server_address(), word);
    (void)quiet.link.send(quiet.link.server_address(), other);
    int heard[3] = {};
    for (int i = 0; i < 8; ++i) {
        f.world.now += kMs;
        while (f.link.receive(from, in) > 0) ++heard[in[0]];
    }
    check(heard[1] == 128 && f.link.stats().dropped_queue_full == 72, "of 200 datagrams at once 128 wait, 72 are dropped: " + std::to_string(heard[1]));
    check(heard[2] == 1, "the other session's comes through");
}

// QPACK: RFC 9204 appendix B.1, RFC 7541 appendix C.4 strings in QPACK field lines, the static table, and Huffman coding both ways.
JAGE_TEST(webtransport, qpack) {
    std::vector<h3::Field> f;
    check(h3::qpack_decode(hex("0000510b2f696e6465782e68746d6c"), f) == h3::QpackStatus::Ok && f.size() == 1 && f[0] == h3::Field{":path", "/index.html"},
          "RFC 9204 B.1: a literal with a static name reference");

    // RFC 7541 C.4.1 and C.4.3 string literals inside QPACK lines: indexed static entries, a Huffman value on a static name, Huffman name and value
    const Bytes huffman_block = hex("0000d1d6c1508cf1e3c2e5f23a6ba0ab90f4ff2f0125a849e95ba97d7f8925a849e95bb8e8b4bf");
    check(h3::qpack_decode(huffman_block, f) == h3::QpackStatus::Ok && f.size() == 5, "Huffman strings decode");
    if (f.size() == 5) {
        check(f[0] == h3::Field{":method", "GET"} && f[1] == h3::Field{":scheme", "http"} && f[2] == h3::Field{":path", "/"}, "static references");
        check(f[3] == h3::Field{":authority", "www.example.com"}, "a Huffman value on a static name");
        check(f[4] == h3::Field{"custom-key", "custom-value"}, "a Huffman name and value");
    }

    // static table entries that span two lines in the RFC
    const std::pair<unsigned, h3::Field> pins[] = {{25, {":status", "200"}}, {52, {"content-type", "text/html; charset=utf-8"}}, {54, {"content-type", "text/plain;charset=utf-8"}},
                                                    {58, {"strict-transport-security", "max-age=31536000; includesubdomains; preload"}},
                                                    {85, {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"}}, {98, {"x-frame-options", "sameorigin"}}};
    for (const auto& [index, expected] : pins) {
        Bytes block = {0, 0};
        if (index < 63) block.push_back(static_cast<std::uint8_t>(0xc0 | index));
        else block.insert(block.end(), {static_cast<std::uint8_t>(0xff), static_cast<std::uint8_t>(index - 63)});
        check(h3::qpack_decode(block, f) == h3::QpackStatus::Ok && f.size() == 1 && f[0] == expected, "static table entry");
    }
    check(h3::qpack_decode(hex("0000ff24"), f) == h3::QpackStatus::Malformed, "an index past the static table");

    // the dynamic table has no capacity: RFC 9204 B.2's section (Required Insert Count 2, post-base lines) and every other reference are refused
    check(h3::qpack_decode(hex("03811011"), f) == h3::QpackStatus::DynamicTable, "a Required Insert Count above zero");
    check(h3::qpack_decode(hex("0000" "80"), f) == h3::QpackStatus::DynamicTable, "a dynamic indexed line");
    check(h3::qpack_decode(hex("0000" "10"), f) == h3::QpackStatus::DynamicTable, "a post-base indexed line");
    check(h3::qpack_decode(hex("0000" "4001" "61"), f) == h3::QpackStatus::DynamicTable, "a dynamic name reference");
    check(h3::qpack_decode(hex("0000" "0801" "61"), f) == h3::QpackStatus::DynamicTable, "a post-base name reference");
    check(h3::qpack_decode(hex("0080" "d1"), f) == h3::QpackStatus::Malformed, "a negative base");
    check(h3::qpack_decode(hex("0000" "50"), f) == h3::QpackStatus::Truncated && h3::qpack_decode(hex("0000" "510b2f"), f) == h3::QpackStatus::Truncated, "truncated lines");

    // Huffman coding: the EOS code, wrong padding and the output limit are refused
    std::string out;
    check(h3::huffman_decode(hex("f1e3c2e5f23a6ba0ab90f4ff"), out, 64) == h3::HuffmanStatus::Ok && out == "www.example.com", "RFC 7541 C.4.1 string");
    out.clear();
    check(h3::huffman_decode(hex("ffffffff"), out, 64) == h3::HuffmanStatus::Invalid, "EOS inside a string");
    out.clear();
    check(h3::huffman_decode(hex("00"), out, 64) == h3::HuffmanStatus::Invalid && h3::huffman_decode(hex("ff"), out, 64) == h3::HuffmanStatus::Invalid, "padding must be a short run of ones");
    out.clear();
    check(h3::huffman_decode(hex("f1e3c2e5f23a6ba0ab90f4ff"), out, 4) == h3::HuffmanStatus::TooLarge, "the output limit");

    // encoding round trips with and without Huffman, including a name the static table lacks
    const std::vector<h3::Field> request = {{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "game.example:443"}, {":path", "/jage?token=abc"},
                                            {":protocol", "webtransport-h3"}, {"origin", "https://play.example"}, {"x-custom", std::string(300, 'z')}};
    for (const bool huffman : {false, true}) {
        Bytes block;
        h3::qpack_encode(request, block, huffman);
        check(h3::qpack_decode(block, f) == h3::QpackStatus::Ok && f == request, "an encoded section decodes to its fields");
        check(!huffman || block.size() < 400, "Huffman shrinks the section");
    }
    Bytes small;
    h3::qpack_encode(std::vector<h3::Field>{{":method", "CONNECT"}}, small, true);
    check(small == hex("0000cf"), "an exact static entry is one indexed byte");
    Bytes large;
    h3::qpack_encode(std::vector<h3::Field>{{"x-big", std::string(300, 'a')}}, large, false);
    check(h3::qpack_decode(large, f, 64) == h3::QpackStatus::TooLarge && h3::qpack_decode(large, f) == h3::QpackStatus::Ok, "a section above the limit is refused");

    // QUIC varints (RFC 9000 appendix A.1) and WebTransport error codes (draft section 4.4)
    std::uint64_t v = 0;
    check(h3::read_varint(hex("c2197c5eff14e88c"), v) == 8 && v == 151288809941952652ull, "8-byte varint");
    check(h3::read_varint(hex("9d7f3e7d"), v) == 4 && v == 494878333, "4-byte varint");
    check(h3::read_varint(hex("7bbd"), v) == 2 && v == 15293, "2-byte varint");
    check(h3::read_varint(hex("25"), v) == 1 && v == 37 && h3::read_varint(hex("4025"), v) == 2 && v == 37, "a value in one byte or in two");
    check(h3::read_varint(hex("9d7f3e"), v) == 0 && h3::read_varint(Bytes{}, v) == 0, "a truncated varint");
    std::uint8_t tmp[8];
    check(h3::write_varint(tmp, 37) == 1 && h3::write_varint(tmp, 15293) == 2 && h3::write_varint(tmp, (1ull << 62) - 1) == 8 && h3::write_varint(tmp, 1ull << 62) == 0, "varint sizes");
    check(h3::wt_error_to_http3(0) == 0x52e4a40fa8db && h3::wt_error_to_http3(0xffffffffu) == 0x52e5ac983162, "the error range ends");
    std::uint32_t error = 0;
    bool round_trip = true;
    for (const std::uint32_t n : {0u, 0x1du, 0x1eu, 0x1fu, 1000u, 0xffffffffu}) {
        const std::uint64_t code = h3::wt_error_to_http3(n);
        round_trip = round_trip && (code - 0x21) % 0x1f != 0 && h3::http3_to_wt_error(code, error) && error == n;
    }
    check(round_trip, "error codes round trip and skip the reserved codepoints");
    const std::uint64_t grease = 0x52e4a40fa8dbull + (2 + 31 - 0x52e4a40fa8dbull % 31) % 31;
    check((grease - 0x21) % 0x1f == 0 && !h3::http3_to_wt_error(grease, error) && !h3::http3_to_wt_error(1, error), "a reserved codepoint is no WebTransport error");
}

// Malformed SETTINGS, a dynamic table reference, a wrong :protocol, path and origin, oversize and broken datagrams: refused, nothing else disturbed.
JAGE_TEST(webtransport, adversarial) {
    WebTransportServerConfig config;
    config.allowed_origins = {"https://play.example"};
    config.handshake_timeout_ns = 2000 * kMs;
    Fixture f(std::move(config), 8, MemoryQuicConfig{});  // a path with room for a datagram above the transport's size

    WebTransportClientConfig native, browser, foreign;
    browser.origin = "https://play.example";
    foreign.origin = "https://evil.example";
    WtClient good(f, 201, native), web(f, 202, browser), evil(f, 203, foreign);
    check(good.start(f) && web.start(f) && evil.start(f), "the tokens parse");
    steps(f, 200, good.client, web.client, evil.client);
    check(good.client.state() == ClientState::Connected && web.client.state() == ClientState::Connected, "a native client and an allowed origin connect");
    check(evil.link.state() == WebTransportState::Failed && evil.link.status() == 403, "a foreign Origin is answered with 403");
    check(f.link.session_count() == 2, "only the two good sessions exist so far");

    // malformed SETTINGS: a value cut short inside the frame (a bad varint), then a setting HTTP/3 reserves
    Raw cut(f, 301), reserved(f, 302);
    cut.start(frame(h3::kFrameSettings, hex("3340")));
    reserved.start(frame(h3::kFrameSettings, hex("0200")));
    // a dynamic table reference in the CONNECT request (RFC 9204 B.2's field section)
    Raw dynamic(f, 303);
    dynamic.start(good_settings());
    dynamic.send_request(frame(h3::kFrameHeaders, hex("03811011")));
    // a wrong :protocol and a wrong path: answered, the connection stays
    Raw protocol(f, 304), path(f, 305);
    protocol.start(good_settings());
    protocol.send_request(headers_frame(connect_fields("/jage", "websocket")));
    path.start(good_settings());
    path.send_request(headers_frame(connect_fields("/elsewhere", "webtransport-h3")));
    // a second session on a connection that allows one: the first is accepted, the second request stream is reset
    Raw dual(f, 308);
    dual.start(good_settings());
    dual.send_request(headers_frame(connect_fields("/jage", "webtransport-h3")));
    QuicStreamId second = 0;
    check(dual.q->open_stream(true, second) && dual.q->stream_write(second, headers_frame(connect_fields("/jage", "webtransport")), false), "a second request goes out");
    // HTTP datagrams without a quarter stream id, and with one above 2^60 - 1
    Raw empty(f, 306), huge(f, 307);
    empty.start(good_settings());
    huge.start(good_settings());
    check(empty.q->datagram_send(std::span<const std::uint8_t>{}), "an empty QUIC datagram goes out");
    check(huge.q->datagram_send(hex("ffffffffffffffff")), "a datagram with the largest varint goes out");
    // a datagram above the transport's size inside a good session is dropped, the session lives on
    Bytes oversize(1 + kMaxDatagram + 1, 0xaa);
    oversize[0] = 0;
    check(good.quic->datagram_send(oversize), "an oversize HTTP datagram goes out");
    steps(f, 20, good.client, web.client, evil.client);

    check(cut.closed_with(h3::kFrameError), "a SETTINGS value cut short closes the connection with H3_FRAME_ERROR");
    check(reserved.closed_with(h3::kSettingsError), "a reserved HTTP/2 setting closes the connection with H3_SETTINGS_ERROR");
    check(dynamic.closed_with(h3::kQpackDecompressionFailed), "a dynamic table reference closes the connection with QPACK_DECOMPRESSION_FAILED");
    check(protocol.status() == 501 && !protocol.q->closed(), "a wrong :protocol is answered with 501");
    check(path.status() == 404 && !path.q->closed(), "a wrong path is answered with 404");
    check(empty.closed_with(h3::kDatagramError) && huge.closed_with(h3::kDatagramError), "a broken HTTP datagram closes the connection with H3_DATAGRAM_ERROR");
    std::array<std::uint8_t, 16> scratch{};
    const QuicStreamRead refused = dual.q->stream_read(second, scratch);
    check(dual.status() == 200 && refused.reset && refused.error == h3::kRequestRejected && !dual.q->closed(), "a second session on one connection is refused, the first stays");
    check(f.link.stats().dropped_oversize == 1, "the oversize datagram was dropped");
    check(f.link.session_count() == 3 && good.client.state() == ClientState::Connected && !good.quic->closed(), "the good sessions are untouched");

    // connections that never open a session are closed when the handshake timeout runs out
    for (int i = 0; i < 30; ++i) {
        f.world.now += 100 * kMs;
        good.client.update(f.world.now);
        web.client.update(f.world.now);
        evil.client.update(f.world.now);
        f.world.server->update(f.world.now);
    }
    check(protocol.q->closed() && path.q->closed() && evil.quic->closed(), "connections without a session time out");
    check(f.link.connection_count() == 3 && f.link.session_count() == 3, "the three connections with a session remain");

    // and the good session still carries the transport in both directions
    check(good.client.send(0, bytes_of("still here")) == SendResult::Queued, "send after the attacks");
    std::vector<Got> at_server, at_good;
    for (int i = 0; i < 30; ++i) {
        f.world.step(kMs, good.client, web.client);
        collect(*f.world.server, at_server);
    }
    check(has(at_server, 0, "still here"), "the server still hears the good client");
    check(f.world.server->send(static_cast<ClientIndex>(at_server.empty() ? 0 : at_server.front().client), 0, bytes_of("and you")) == SendResult::Queued, "server send");
    for (int i = 0; i < 30; ++i) {
        f.world.step(kMs, good.client, web.client);
        collect(good.client, at_good);
    }
    check(has(at_good, 0, "and you"), "and the good client still hears the server");
}

// Streams of a session, a stream reset, the session close capsule and the drain capsule.
JAGE_TEST(webtransport, streams) {
    Fixture f;
    WtClient a(f, 401);
    check(a.start(f), "token parses");
    for (int i = 0; i < 300 && a.client.state() != ClientState::Connected; ++i) f.world.step(kMs, a.client);
    check(a.client.state() == ClientState::Connected, "connected");
    std::vector<Got> ignored;
    std::vector<ClientIndex> indices;
    collect(*f.world.server, ignored, &indices);
    check(indices.size() == 1, "one session");
    if (indices.size() != 1) return;
    const Address session = f.world.server->client_address(indices[0]);

    QuicStreamId bidi = 0, uni = 0, accepted = 0;
    std::array<std::uint8_t, 64> buf{};
    check(a.link.open_stream(true, bidi) && a.link.write_stream(bidi, bytes_of("ping"), true), "the client opens a bidirectional stream and writes with FIN");
    steps(f, 5, a.client);
    check(f.link.accept_stream(session, accepted) && accepted == bidi, "the server accepts it");
    QuicStreamRead r = f.link.read_stream(session, accepted, buf);
    check(text_of(std::span<const std::uint8_t>(buf.data(), r.bytes)) == "ping" && r.fin, "the stream's bytes arrive after the WebTransport header, with FIN");
    check(f.link.write_stream(session, accepted, bytes_of("pong"), true), "the server answers on the same stream");
    steps(f, 5, a.client);
    r = a.link.read_stream(bidi, buf);
    check(text_of(std::span<const std::uint8_t>(buf.data(), r.bytes)) == "pong" && r.fin, "the client reads the answer");

    check(f.link.open_stream(session, false, uni) && f.link.write_stream(session, uni, bytes_of("note"), true), "the server opens a unidirectional stream");
    steps(f, 5, a.client);
    check(a.link.accept_stream(accepted) && accepted == uni && !quic_stream_bidirectional(uni), "the client accepts it");
    r = a.link.read_stream(uni, buf);
    check(text_of(std::span<const std::uint8_t>(buf.data(), r.bytes)) == "note" && r.fin, "and reads it");

    // a reset keeps the WebTransport header, so the peer still knows the stream's session and reads the mapped error code
    QuicStreamId aborted = 0;
    check(a.link.open_stream(false, aborted), "the client opens another stream");
    a.link.abort_stream(aborted, 5);
    steps(f, 5, a.client);
    check(f.link.accept_stream(session, accepted) && accepted == aborted, "the server accepts the reset stream");
    r = f.link.read_stream(session, accepted, buf);
    check(r.reset && r.error == h3::wt_error_to_http3(5), "it reads the reset with the mapped error code");

    // drain, then close with an application code and message
    f.link.drain_session(session);
    steps(f, 5, a.client);
    check(a.link.draining(), "a drain capsule marks the session");
    check(f.link.send(session, bytes_of("goodbye")), "a datagram right before the close");
    f.link.close_session(session, 7, "bye");
    bool heard = false;
    Address from;
    std::ptrdiff_t n = 0;
    while ((n = a.link.receive(from, buf)) > 0) heard = heard || text_of(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n))) == "goodbye";
    check(heard && n == -1, "both arrive in one poll: the datagram is read, then the session is over");
    steps(f, 5, a.client);
    check(a.link.state() == WebTransportState::Closed && a.link.close_code() == 7 && a.link.close_message() == "bye", "the close capsule carries code and message");
    check(f.link.session_count() == 0 && !a.link.open_stream(true, bidi), "the session is gone on both ends");
}
