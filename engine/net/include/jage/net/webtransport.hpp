#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/net/link.hpp"

// WebTransport over HTTP/3 as a datagram Link: draft-ietf-webtrans-http3-16 with the -02 and -07 codepoints browsers still send, above an abstract QUIC connection.
namespace jage::net {

using QuicStreamId = std::uint64_t;

[[nodiscard]] constexpr bool quic_stream_bidirectional(QuicStreamId id) noexcept { return (id & 2) == 0; }
[[nodiscard]] constexpr bool quic_stream_client_initiated(QuicStreamId id) noexcept { return (id & 1) == 0; }

constexpr std::uint16_t kWebTransportPort = 0x5754;  // the port marker of every WebTransport session address

struct QuicStreamRead {
    std::size_t bytes = 0;    // copied into the caller's buffer
    bool fin = false;         // the stream's final byte has been read
    bool reset = false;       // the peer reset the stream (or the stream is unknown)
    std::uint64_t error = 0;  // the reset's application error code
};

// What a QUIC stack (MsQuic, ngtcp2 with a TLS backend) implements: one connection with streams, DATAGRAM frames (RFC 9221) and an application close.
class QuicConnection {
public:
    virtual ~QuicConnection() = default;
    virtual void poll(std::int64_t now_ns) = 0;                    // runs the connection's I/O and timers when the stack has no thread of its own
    [[nodiscard]] virtual bool established() const noexcept = 0;   // the handshake finished: streams can be opened
    [[nodiscard]] virtual bool closed() const noexcept = 0;        // closed by either side or lost to a timeout
    [[nodiscard]] virtual std::uint64_t close_error() const noexcept = 0;  // the application error of the close
    virtual void close(std::uint64_t application_error, std::string_view reason) = 0;
    [[nodiscard]] virtual bool is_server() const noexcept = 0;
    [[nodiscard]] virtual Address peer_address() const = 0;
    virtual bool open_stream(bool bidirectional, QuicStreamId& id) = 0;  // false at the peer's stream limit
    [[nodiscard]] virtual bool accept_stream(QuicStreamId& id) = 0;      // the next stream the peer opened, in order
    // queues all of `data` for sending, with FIN on the last byte; false when the stream is closed or unknown
    virtual bool stream_write(QuicStreamId id, std::span<const std::uint8_t> data, bool fin) = 0;
    [[nodiscard]] virtual QuicStreamRead stream_read(QuicStreamId id, std::span<std::uint8_t> out) = 0;
    // aborts the send side; the first `reliable_size` bytes still arrive when the stack has RESET_STREAM_AT
    virtual void stream_reset(QuicStreamId id, std::uint64_t error, std::uint64_t reliable_size) = 0;
    virtual void stream_stop_sending(QuicStreamId id, std::uint64_t error) = 0;
    [[nodiscard]] virtual std::size_t max_datagram_size() const noexcept = 0;  // the largest DATAGRAM payload now; 0: not negotiated
    virtual bool datagram_send(std::span<const std::uint8_t> payload) = 0;     // false when too large, not negotiated or closed
    // the next received DATAGRAM payload; `size` is its full length, at most out.size() bytes are copied
    [[nodiscard]] virtual bool datagram_receive(std::span<std::uint8_t> out, std::size_t& size) = 0;
};

class QuicListener {
public:
    virtual ~QuicListener() = default;
    virtual void poll(std::int64_t now_ns) = 0;               // receives packets and runs the timers of every connection
    [[nodiscard]] virtual std::unique_ptr<QuicConnection> accept() = 0;  // the next new connection, nullptr when none waits
};

// In-memory QUIC for tests and tools: deterministic, no threads, no sockets, streams and datagrams cross at once.
struct MemoryQuicConfig {
    std::uint64_t max_incoming_bidi_streams = 100;  // streams this end lets the peer open
    std::uint64_t max_incoming_uni_streams = 100;
    std::size_t max_datagram_size = 1252;           // the DATAGRAM payload this end accepts; 0: no DATAGRAM support
    std::size_t max_datagram_queue = 1024;          // received datagrams waiting unread; more are dropped
    std::size_t max_stream_buffer = 1u << 20;       // unread bytes per stream; a write beyond it is refused
};

struct MemoryQuicPair {
    std::unique_ptr<QuicConnection> client, server;
};
[[nodiscard]] MemoryQuicPair make_memory_quic_pair(const MemoryQuicConfig& client_side = {}, const MemoryQuicConfig& server_side = {},
                                                   const Address& client_address = Address::local(1001, 1), const Address& server_address = Address::local(1000, 1));

class MemoryQuicListener final : public QuicListener {
public:
    explicit MemoryQuicListener(MemoryQuicConfig server_side = {}, Address address = Address::local(1000, 1));
    // the client end of a new connection; the server end waits in accept()
    [[nodiscard]] std::unique_ptr<QuicConnection> connect(const Address& client_address, const MemoryQuicConfig& client_side = {});
    void poll(std::int64_t) override {}
    [[nodiscard]] std::unique_ptr<QuicConnection> accept() override;
    [[nodiscard]] std::size_t waiting() const noexcept { return waiting_.size(); }
private:
    MemoryQuicConfig server_side_;
    Address address_;
    std::deque<std::unique_ptr<QuicConnection>> waiting_;
};

// HTTP/3 (RFC 9114), QPACK (RFC 9204), HTTP datagrams (RFC 9297) and the WebTransport codepoints.
namespace h3 {

inline constexpr std::uint64_t kFrameData = 0x00, kFrameHeaders = 0x01, kFrameCancelPush = 0x03, kFrameSettings = 0x04, kFramePushPromise = 0x05,
                               kFrameGoaway = 0x07, kFrameMaxPushId = 0x0d, kFrameWtStream = 0x41;
inline constexpr std::uint64_t kStreamControl = 0x00, kStreamPush = 0x01, kStreamQpackEncoder = 0x02, kStreamQpackDecoder = 0x03, kStreamWebTransport = 0x54;

inline constexpr std::uint64_t kSettingQpackMaxTableCapacity = 0x01, kSettingMaxFieldSectionSize = 0x06, kSettingQpackBlockedStreams = 0x07,
                               kSettingEnableConnectProtocol = 0x08, kSettingH3Datagram = 0x33, kSettingH3DatagramDraft04 = 0xffd277;
inline constexpr std::uint64_t kSettingWtDraft02 = 0x2b603742, kSettingWtDraft07MaxSessions = 0xc671706a, kSettingWtEnabled = 0x2c7cf000;
inline constexpr std::uint64_t kSettingWtInitialMaxStreamsUni = 0x2b64, kSettingWtInitialMaxStreamsBidi = 0x2b65, kSettingWtInitialMaxData = 0x2b61;

inline constexpr std::uint64_t kCapsuleCloseSession = 0x2843, kCapsuleDrainSession = 0x78ae;

inline constexpr std::uint64_t kNoError = 0x100, kGeneralProtocolError = 0x101, kInternalError = 0x102, kStreamCreationError = 0x103,
                               kClosedCriticalStream = 0x104, kFrameUnexpected = 0x105, kFrameError = 0x106, kExcessiveLoad = 0x107, kIdError = 0x108,
                               kSettingsError = 0x109, kMissingSettings = 0x10a, kRequestRejected = 0x10b, kRequestCancelled = 0x10c,
                               kRequestIncomplete = 0x10d, kMessageError = 0x10e, kConnectError = 0x10f, kDatagramError = 0x33;
inline constexpr std::uint64_t kQpackDecompressionFailed = 0x200, kQpackEncoderStreamError = 0x201, kQpackDecoderStreamError = 0x202;
inline constexpr std::uint64_t kWtBufferedStreamRejected = 0x3994bd84, kWtSessionGone = 0x170d7b68, kWtFlowControlError = 0x045d4487,
                               kWtAlpnError = 0x0817b3dd, kWtRequirementsNotMet = 0x212c0d48;

// QUIC variable-length integers (RFC 9000 section 16): 1, 2, 4 or 8 bytes, values below 2^62.
[[nodiscard]] std::size_t varint_size(std::uint64_t v) noexcept;  // 0 when v needs more than 62 bits
[[nodiscard]] std::size_t write_varint(std::span<std::uint8_t> out, std::uint64_t v) noexcept;  // bytes written, 0 when it does not fit
[[nodiscard]] std::size_t read_varint(std::span<const std::uint8_t> in, std::uint64_t& v) noexcept;  // bytes consumed, 0 when truncated
void append_varint(std::vector<std::uint8_t>& out, std::uint64_t v);
void append_frame(std::vector<std::uint8_t>& out, std::uint64_t type, std::span<const std::uint8_t> payload);

// A WebTransport stream error (32 bits) as the HTTP/3 error code it travels as, and back (draft section 4.4).
[[nodiscard]] std::uint64_t wt_error_to_http3(std::uint32_t error) noexcept;
[[nodiscard]] bool http3_to_wt_error(std::uint64_t code, std::uint32_t& error) noexcept;

// The HPACK Huffman code of RFC 7541 appendix B that QPACK uses for string literals.
enum class HuffmanStatus : std::uint8_t { Ok, Invalid, TooLarge };
[[nodiscard]] HuffmanStatus huffman_decode(std::span<const std::uint8_t> in, std::string& out, std::size_t max_out);
[[nodiscard]] std::size_t huffman_encoded_size(std::string_view text) noexcept;
void huffman_encode(std::string_view text, std::vector<std::uint8_t>& out);

struct Field {
    std::string name, value;
    [[nodiscard]] bool operator==(const Field&) const = default;
};

// A field section against a static table only: the dynamic table has zero capacity, so any reference to it is DynamicTable.
enum class QpackStatus : std::uint8_t { Ok, Truncated, Malformed, DynamicTable, TooLarge };
[[nodiscard]] QpackStatus qpack_decode(std::span<const std::uint8_t> block, std::vector<Field>& out, std::size_t max_section_bytes = 16 * 1024);
void qpack_encode(std::span<const Field> fields, std::vector<std::uint8_t>& out, bool huffman = true);

}  // namespace h3

enum class WebTransportDraft : std::uint8_t { Draft02, Draft07, Draft16 };  // the SETTINGS codepoints and :protocol token a peer speaks

struct WebTransportStats {
    std::uint64_t connections_accepted = 0, connections_refused = 0, connections_failed = 0;
    std::uint64_t sessions_opened = 0, sessions_rejected = 0, sessions_closed = 0;
    std::uint64_t datagrams_in = 0, datagrams_out = 0, send_failed = 0;
    std::uint64_t dropped_oversize = 0, dropped_empty = 0, dropped_unknown_session = 0, dropped_queue_full = 0, dropped_unready = 0;
    std::uint64_t streams_rejected = 0;
    std::uint64_t sources_refused = 0;  // connections closed because their source held max_waiting_per_source already
    std::uint64_t never_joined = 0;     // sessions closed by join_timeout_ns
    std::uint64_t gave_way = 0;         // connections without a joined client closed for a new one because max_connections was reached
};

struct WebTransportSessionInfo {
    std::string path, origin;
    Address peer;
    bool draining = false;
};

struct WebTransportServerConfig {
    std::string path = "/jage";                    // the one resource that takes sessions; a query string is ignored
    std::vector<std::string> allowed_origins;      // empty: any origin; a request without an Origin header (a native client) always passes
    std::vector<std::string> allowed_hosts;        // names :authority may carry, without a port; empty: any, another one is a 421
    std::size_t max_connections = 1024;            // one more is closed, with join_timeout_ns the oldest without a joined client is instead
    std::size_t max_sessions = 1024;
    std::size_t max_sessions_per_connection = 1;
    std::size_t max_streams_per_session = 16;      // WebTransport streams a session may have open
    std::size_t max_waiting_per_source = 0;        // connections one source address may hold while their client has not joined the game; 0: any number
    std::size_t max_queued_per_session = 128;      // received transport datagrams of one session waiting for receive()
    std::int64_t handshake_timeout_ns = 10'000'000'000;  // a connection without a session is closed after this
    std::int64_t join_timeout_ns = 0;              // a session whose client has not joined the game this long after it opened is closed; 0: never
    std::function<std::int64_t()> clock;           // monotonic nanoseconds; empty: platform::monotonic_ns
};

class WebTransportServerLink final : public Link {
public:
    explicit WebTransportServerLink(QuicListener& listener, WebTransportServerConfig config = {});
    ~WebTransportServerLink() override;
    WebTransportServerLink(const WebTransportServerLink&) = delete;
    WebTransportServerLink& operator=(const WebTransportServerLink&) = delete;
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override { return Address::local(0, kWebTransportPort); }
    [[nodiscard]] std::size_t max_datagram(const Address& peer) const override { const std::size_t n = max_datagram_payload(peer); return n != 0 ? n : kMaxDatagram; }
    void joined(const Address& session) override;
    void disconnected(const Address& session) override { close_session(session); }
    [[nodiscard]] Address source(const Address& session) const override;
    [[nodiscard]] Address remote(const Address& session) const override;

    [[nodiscard]] std::size_t session_count() const noexcept;
    [[nodiscard]] std::size_t connection_count() const noexcept;
    [[nodiscard]] bool session_info(const Address& session, WebTransportSessionInfo& out) const;
    [[nodiscard]] std::size_t max_datagram_payload(const Address& session) const noexcept;  // the largest transport datagram that fits the session now
    void drain_session(const Address& session);
    void close_session(const Address& session, std::uint32_t code = 0, std::string_view message = {});
    void close(std::uint32_t code = 0, std::string_view message = {});  // closes every session and connection, accepts no more
    [[nodiscard]] const WebTransportStats& stats() const noexcept JAGE_LIFETIMEBOUND;

    // WebTransport streams of a session: reliable side channels next to the datagrams
    [[nodiscard]] bool open_stream(const Address& session, bool bidirectional, QuicStreamId& id);
    [[nodiscard]] bool accept_stream(const Address& session, QuicStreamId& id);
    bool write_stream(const Address& session, QuicStreamId id, std::span<const std::uint8_t> data, bool fin);
    [[nodiscard]] QuicStreamRead read_stream(const Address& session, QuicStreamId id, std::span<std::uint8_t> out);
    void abort_stream(const Address& session, QuicStreamId id, std::uint32_t error);

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

struct WebTransportClientConfig {
    std::string authority = "localhost";
    std::string path = "/jage";
    std::string origin;                            // sent when not empty; a browser always sends one
    WebTransportDraft draft = WebTransportDraft::Draft16;
    bool huffman = true;                           // Huffman-encode the CONNECT request's strings
    std::size_t max_pending_datagrams = 16;        // datagrams sent before the session opened wait for it
    std::size_t max_queued_datagrams = 4096;
    std::size_t max_streams = 16;
    std::int64_t handshake_timeout_ns = 10'000'000'000;
    std::function<std::int64_t()> clock;
};

enum class WebTransportState : std::uint8_t { Connecting, Open, Closed, Failed };

class WebTransportClientLink final : public Link {
public:
    // `connection` outlives the link
    explicit WebTransportClientLink(QuicConnection& connection, WebTransportClientConfig config = {});
    ~WebTransportClientLink() override;
    WebTransportClientLink(const WebTransportClientLink&) = delete;
    WebTransportClientLink& operator=(const WebTransportClientLink&) = delete;
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override { return Address::local(1, kWebTransportPort); }
    [[nodiscard]] bool closed() const noexcept override { const WebTransportState s = state(); return s == WebTransportState::Closed || s == WebTransportState::Failed; }
    [[nodiscard]] std::size_t max_datagram(const Address&) const override { const std::size_t n = max_datagram_payload(); return n != 0 ? n : kMaxDatagram; }
    // the address to pass as Client::connect's server override
    [[nodiscard]] Address server_address() const noexcept { return Address::local(0, kWebTransportPort); }

    [[nodiscard]] WebTransportState state() const noexcept;
    [[nodiscard]] int status() const noexcept;                   // the CONNECT response's status, 0 before it arrived
    [[nodiscard]] bool draining() const noexcept;                // the server sent GOAWAY or a drain capsule
    [[nodiscard]] std::uint32_t close_code() const noexcept;     // the application error of the session's end
    [[nodiscard]] const std::string& close_message() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::size_t max_datagram_payload() const noexcept;
    void drain();
    void close(std::uint32_t code = 0, std::string_view message = {});
    [[nodiscard]] const WebTransportStats& stats() const noexcept JAGE_LIFETIMEBOUND;

    [[nodiscard]] bool open_stream(bool bidirectional, QuicStreamId& id);
    [[nodiscard]] bool accept_stream(QuicStreamId& id);
    bool write_stream(QuicStreamId id, std::span<const std::uint8_t> data, bool fin);
    [[nodiscard]] QuicStreamRead read_stream(QuicStreamId id, std::span<std::uint8_t> out);
    void abort_stream(QuicStreamId id, std::uint32_t error);

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::net
