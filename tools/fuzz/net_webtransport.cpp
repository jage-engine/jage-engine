// The WebTransport server's HTTP/3 side (frames, SETTINGS, QPACK, CONNECT, capsules, stream signals, HTTP datagrams) over in-memory QUIC.
// The input is a list of operations of a hostile client: [op][length, 2 bytes little-endian][bytes], the server polled after each.
#include <algorithm>
#include <array>
#include <string>

#include "fuzz.hpp"
#include "jage/net/webtransport.hpp"

namespace {

namespace h3 = jage::net::h3;
using jage::fuzz::Bytes;

enum Op : std::uint8_t { Control, Request, NewUni, NewBidi, Datagram, RequestFin, ResetLast, kOps };

void poll(jage::net::WebTransportServerLink& link) {
    for (int i = 0; i < 8; ++i) {
        jage::net::Address from;
        std::uint8_t buf[jage::net::kMaxDatagram];
        if (link.receive(from, buf) <= 0) break;
    }
}

int run(std::span<const std::uint8_t> input) {
    std::int64_t now = 1'000'000'000;
    jage::net::WebTransportServerConfig config;
    config.clock = [&now] { return now; };
    jage::net::MemoryQuicListener listener;
    jage::net::WebTransportServerLink link(listener, config);
    const std::unique_ptr<jage::net::QuicConnection> q = listener.connect(jage::net::Address::local(7, 9));
    constexpr jage::net::QuicStreamId kNone = ~jage::net::QuicStreamId{0};
    jage::net::QuicStreamId control = kNone, request = kNone, last = kNone;
    std::size_t pos = 0;
    for (int ops = 0; ops < 64 && pos + 3 <= input.size(); ++ops) {
        const auto op = static_cast<Op>(input[pos] % kOps);
        const std::size_t len = std::min<std::size_t>(std::size_t{input[pos + 1]} | (std::size_t{input[pos + 2]} << 8), input.size() - pos - 3);
        const std::span<const std::uint8_t> data = input.subspan(pos + 3, len);
        pos += 3 + len;
        switch (op) {
            case Control:
                if (control == kNone && !q->open_stream(false, control)) control = kNone;
                if (control != kNone) (void)q->stream_write(control, data, false);
                break;
            case Request:
            case RequestFin:
                if (request == kNone && !q->open_stream(true, request)) request = kNone;
                if (request != kNone) (void)q->stream_write(request, data, op == RequestFin);
                break;
            case NewUni:
            case NewBidi:
                if (q->open_stream(op == NewBidi, last)) (void)q->stream_write(last, data, false);
                else last = kNone;
                break;
            case Datagram: (void)q->datagram_send(data); break;
            case ResetLast:
                if (last != kNone) q->stream_reset(last, len, 0);
                break;
            case kOps: break;
        }
        now += 1'000'000;
        poll(link);
    }
    std::array<std::uint8_t, 4096> sink{};
    if (request != kNone) (void)q->stream_read(request, sink);
    return 0;
}

void op(Bytes& out, Op kind, const Bytes& data) {
    out.push_back(kind);
    out.push_back(static_cast<std::uint8_t>(data.size()));
    out.push_back(static_cast<std::uint8_t>(data.size() >> 8));
    out.insert(out.end(), data.begin(), data.end());
}

Bytes frame(std::uint64_t type, const Bytes& payload) {
    Bytes out;
    h3::append_frame(out, type, payload);
    return out;
}

Bytes varints(std::initializer_list<std::uint64_t> values) {
    Bytes out;
    for (const std::uint64_t v : values) h3::append_varint(out, v);
    return out;
}

Bytes cat(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

std::vector<Bytes> seeds() {
    const std::vector<h3::Field> connect = {{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "game.example"}, {":path", "/jage"},
                                            {":protocol", "webtransport"}, {"origin", "https://play.example"}};
    Bytes block;
    h3::qpack_encode(connect, block, true);
    const Bytes settings = frame(h3::kFrameSettings, varints({h3::kSettingH3Datagram, 1, h3::kSettingWtEnabled, 1, h3::kSettingEnableConnectProtocol, 1}));
    Bytes session;
    op(session, Control, cat(varints({h3::kStreamControl}), settings));
    op(session, NewUni, varints({h3::kStreamQpackEncoder}));
    op(session, NewUni, varints({h3::kStreamQpackDecoder}));
    op(session, Request, frame(h3::kFrameHeaders, block));
    Bytes open = session;
    op(open, Datagram, cat(varints({0}), jage::fuzz::bytes_of("a transport datagram")));
    op(open, NewUni, cat(varints({h3::kStreamWebTransport, 0}), jage::fuzz::bytes_of("uni stream data")));
    op(open, NewBidi, cat(varints({h3::kFrameWtStream, 0}), jage::fuzz::bytes_of("bidi stream data")));
    Bytes close = open;
    const Bytes capsule = cat(varints({h3::kCapsuleCloseSession, 7}), {0, 0, 0, 1, 'b', 'y', 'e'});
    op(close, Request, frame(h3::kFrameData, capsule));
    op(close, RequestFin, {});
    Bytes drain = session;
    op(drain, Request, frame(h3::kFrameData, varints({h3::kCapsuleDrainSession, 0})));
    op(drain, Control, frame(h3::kFrameGoaway, varints({0})));
    return {session, open, close, drain};
}

}  // namespace

JAGE_FUZZ_HARNESS(net_webtransport, run, seeds);
