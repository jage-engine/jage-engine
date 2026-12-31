// QuicConnection and QuicListener on ngtcp2 with picotls's minicrypto: UDP through the platform layer, randomness from libsodium.
#define JAGE_NET_WITH_QUIC 1
#include "../third_party.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/net/quic.hpp"
#include "../web/host_name.hpp"
#include "jage/platform/net.hpp"
#include "x509.hpp"

namespace jage::net {
namespace {

constexpr std::size_t kCidBytes = 18;
constexpr std::uint32_t kQuicVersion1 = 1;  // RFC 9000
constexpr std::size_t kPacketBuffer = 1500;
constexpr std::size_t kMaxReceivesPerPoll = 256;    // the socket keeps the rest for the next poll
constexpr std::size_t kMaxPacketsPerFlush = 256;
constexpr std::size_t kMaxDatagramQueue = 1024;
constexpr std::size_t kMaxHelloPackets = 4;     // of a ClientHello whose turn has not come
constexpr std::uint32_t kMaxHandshakePackets = 32;  // with a long header, a connection opens until its handshake has finished
constexpr std::size_t kServedNetworks = 256;    // whose latest turn is remembered
constexpr std::uint32_t kSourceBurst = 16;      // seconds of a source's handshake rate it may spend at once

// a port in network byte order and back, without the C library's htons
constexpr std::uint16_t network_order(std::uint16_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) return static_cast<std::uint16_t>((v >> 8) | (v << 8));
    else return v;
}

// a sockaddr for ngtcp2's paths, built from the platform layer's address
struct SockAddr {
    ngtcp2_sockaddr_union storage{};
    ngtcp2_socklen length = 0;

    void set(const platform::SocketAddress& a) {
        std::memset(&storage, 0, sizeof storage);
        if (a.v6) {
            storage.in6.sin6_family = NGTCP2_AF_INET6;
            storage.in6.sin6_port = network_order(a.port);
            std::memcpy(&storage.in6.sin6_addr, a.ip.data(), 16);
            length = sizeof(storage.in6);
        } else {
            storage.in.sin_family = NGTCP2_AF_INET;
            storage.in.sin_port = network_order(a.port);
            std::memcpy(&storage.in.sin_addr, a.ip.data(), 4);
            length = sizeof(storage.in);
        }
    }
    [[nodiscard]] ngtcp2_addr addr() noexcept { return {&storage.sa, length}; }
};

bool to_socket_address(const ngtcp2_addr& a, platform::SocketAddress& out) {
    out = platform::SocketAddress{};
    if (a.addr == nullptr) return false;
    if (a.addr->sa_family == NGTCP2_AF_INET6) {
        const auto* s = reinterpret_cast<const ngtcp2_sockaddr_in6*>(a.addr);
        out.v6 = true;
        out.port = network_order(s->sin6_port);
        std::memcpy(out.ip.data(), &s->sin6_addr, 16);
        return true;
    }
    if (a.addr->sa_family == NGTCP2_AF_INET) {
        const auto* s = reinterpret_cast<const ngtcp2_sockaddr_in*>(a.addr);
        out.port = network_order(s->sin_port);
        std::memcpy(out.ip.data(), &s->sin_addr, 4);
        return true;
    }
    return false;
}

std::string cid_key(const std::uint8_t* data, std::size_t length) { return std::string(reinterpret_cast<const char*>(data), length); }

void sodium_random(void* buffer, std::size_t length) { randombytes_buf(buffer, length); }

// The server's half of X25519 on libsodium, which takes a small part of minicrypto's time. picotls frees both results.
int sodium_x25519(ptls_key_exchange_algorithm_t*, ptls_iovec_t* pubkey, ptls_iovec_t* secret, ptls_iovec_t peer) {
    static_assert(crypto_scalarmult_curve25519_BYTES == 32 && crypto_scalarmult_curve25519_SCALARBYTES == 32);
    if (peer.len != 32) return PTLS_ALERT_DECRYPT_ERROR;
    std::array<std::uint8_t, 32> priv{};
    auto* const pub = static_cast<std::uint8_t*>(std::malloc(32));
    auto* const shared = static_cast<std::uint8_t*>(std::malloc(32));
    int rv = pub == nullptr || shared == nullptr ? PTLS_ERROR_NO_MEMORY : 0;
    if (rv == 0) {
        randombytes_buf(priv.data(), priv.size());
        // a peer key of low order gives all zeros, which it refuses
        if (crypto_scalarmult_curve25519_base(pub, priv.data()) != 0 || crypto_scalarmult_curve25519(shared, priv.data(), peer.base) != 0) rv = PTLS_ERROR_INCOMPATIBLE_KEY;
        sodium_memzero(priv.data(), priv.size());
    }
    if (rv != 0) {
        std::free(pub);
        std::free(shared);
        return rv;
    }
    *pubkey = ptls_iovec_init(pub, 32);
    *secret = ptls_iovec_init(shared, 32);
    return 0;
}

ptls_key_exchange_algorithm_t g_x25519 = [] {
    std::remove_const_t<ptls_key_exchange_algorithm_t> a = ptls_minicrypto_x25519;
    a.exchange = &sodium_x25519;
    return a;
}();
ptls_key_exchange_algorithm_t* g_key_exchanges[] = {&g_x25519, &ptls_minicrypto_secp256r1, nullptr};
ptls_cipher_suite_t* g_client_suites[] = {&jage_ptls_chacha20poly1305sha256, &jage_ptls_aes128gcmsha256, nullptr};
std::uint8_t g_h3[] = {'h', '3'};
ptls_iovec_t g_h3_list[] = {{g_h3, 2}};

void init_context(ptls_context_t& c, ptls_cipher_suite_t** suites) {
    std::memset(&c, 0, sizeof c);
    c.random_bytes = &sodium_random;
    c.get_time = &ptls_get_time;
    c.key_exchanges = g_key_exchanges;
    c.cipher_suites = suites;
    c.server_cipher_preference = 1;
    c.require_dhe_on_psk = 1;
}

// The server's names and its one protocol, checked at the ClientHello.
struct ClientHelloCheck {
    ptls_on_client_hello_t super{};
    const std::vector<std::string>* names = nullptr;
};

int check_client_hello(ptls_on_client_hello_t* self, ptls_t* tls, ptls_on_client_hello_parameters_t* params) {
    const auto* check = reinterpret_cast<const ClientHelloCheck*>(self);
    const std::string_view name(reinterpret_cast<const char*>(params->server_name.base), params->server_name.len);
    if (!name.empty() && !jage::net::host_listed(*check->names, name)) return PTLS_ALERT_UNRECOGNIZED_NAME;
    for (std::size_t i = 0; i < params->negotiated_protocols.count; ++i) {
        const ptls_iovec_t& p = params->negotiated_protocols.list[i];
        if (p.len == 2 && std::memcmp(p.base, g_h3, 2) == 0) return ptls_set_negotiated_protocol(tls, reinterpret_cast<const char*>(g_h3), 2);
    }
    return PTLS_ALERT_NO_APPLICATION_PROTOCOL;
}

const std::uint16_t g_verify_algorithms[] = {PTLS_SIGNATURE_ECDSA_SECP256R1_SHA256, UINT16_MAX};

// The client's trust: a pinned leaf certificate hash (WebTransport's serverCertificateHashes) and its P-256 signature.
struct PinVerifier {
    ptls_verify_certificate_t super{};
    std::vector<Mac> pins;
    std::array<std::uint8_t, 64> key{};
};

int verify_signature(void* context, std::uint16_t algorithm, ptls_iovec_t data, ptls_iovec_t signature) {
    if (data.base == nullptr) return 0;  // picotls's release call
    if (algorithm != PTLS_SIGNATURE_ECDSA_SECP256R1_SHA256) return PTLS_ALERT_ILLEGAL_PARAMETER;
    const auto* v = static_cast<const PinVerifier*>(context);
    std::array<std::uint8_t, 32> hash{};
    crypto_hash_sha256(hash.data(), data.base, data.len);
    std::array<std::uint8_t, 64> raw{};
    if (!x509::signature_from_der(std::span<const std::uint8_t>(signature.base, signature.len), raw)) return PTLS_ALERT_DECRYPT_ERROR;
    return uECC_verify(v->key.data(), hash.data(), 32, raw.data(), uECC_secp256r1()) == 1 ? 0 : PTLS_ALERT_DECRYPT_ERROR;
}

int verify_certificate(ptls_verify_certificate_t* self, ptls_t*, const char*, int (**verify_sign)(void*, std::uint16_t, ptls_iovec_t, ptls_iovec_t), void** verify_data,
                       ptls_iovec_t* certs, std::size_t num_certs) {
    auto* v = reinterpret_cast<PinVerifier*>(self);
    if (num_certs == 0) return PTLS_ALERT_BAD_CERTIFICATE;
    Mac hash{};
    crypto_hash_sha256(hash.data(), certs[0].base, certs[0].len);
    if (std::none_of(v->pins.begin(), v->pins.end(), [&](const Mac& m) { return sodium_memcmp(m.data(), hash.data(), hash.size()) == 0; })) return PTLS_ALERT_BAD_CERTIFICATE;
    if (!x509::p256_public_key(std::span<const std::uint8_t>(certs[0].base, certs[0].len), v->key)) return PTLS_ALERT_BAD_CERTIFICATE;
    *verify_sign = &verify_signature;
    *verify_data = v;
    return 0;
}

struct Chunk {
    std::vector<std::uint8_t> bytes;
    std::uint64_t offset = 0;
};

struct Stream {
    std::deque<std::uint8_t> in;
    bool fin_received = false, reset = false;
    std::uint64_t reset_error = 0;
    std::deque<Chunk> out;  // kept until acknowledged: ngtcp2 retransmits from these bytes
    std::uint64_t written = 0, total = 0;
    bool fin_queued = false, fin_written = false, send_closed = false, blocked = false;
    bool closed = false, end_read = false;  // ngtcp2 closed it; the application read its end
};

struct Settings {
    std::int64_t idle_timeout_ns = 30'000'000'000;
    std::uint64_t max_streams = 100, stream_window = 256 * 1024, max_datagram_frame_size = 1500;
};

struct Conn;
using ConnMap = std::unordered_map<std::string, std::shared_ptr<Conn>>;

struct Conn {
    ngtcp2_conn* conn = nullptr;
    ngtcp2_crypto_conn_ref ref{};
    ngtcp2_crypto_picotls_ctx tls{};
    ptls_raw_extension_t extensions[2]{};
    bool server = false;
    platform::UdpSocket* socket = nullptr;
    platform::UdpSocket own_socket;
    SockAddr local, remote;
    Address peer;
    std::map<std::int64_t, Stream> streams;
    std::deque<std::int64_t> accept_queue;
    std::deque<std::vector<std::uint8_t>> datagrams_in, datagrams_out;
    bool established = false, closed = false, released = false, validated = false, handed_out = false;
    Address source;  // the peer's IP without the port, for the per-source cap
    std::uint32_t handshake_packets = 0;  // with a long header, read before the handshake finished
    std::uint64_t close_error = 0;
    std::int64_t now = 0;
    ConnMap* map = nullptr;  // the server's connection ids
    std::weak_ptr<Conn> self;
    std::vector<std::string> cids;
    ptls_context_t client_context{};
    PinVerifier verifier;

    ~Conn() {
        if (tls.ptls != nullptr) {
            ngtcp2_crypto_picotls_deconfigure_session(&tls);
            ptls_free(tls.ptls);
        }
        if (conn != nullptr) ngtcp2_conn_del(conn);
    }

    Stream* find(std::int64_t id) {
        const auto it = streams.find(id);
        return it == streams.end() ? nullptr : &it->second;
    }

    void send_packet(const ngtcp2_path& path, std::span<const std::uint8_t> bytes) {
        platform::SocketAddress to;
        if (socket == nullptr || !to_socket_address(path.remote, to)) return;
        (void)socket->send_to(to, bytes);
    }

    void fail(int liberr) {
        if (closed) return;
        ngtcp2_ccerr error;
        ngtcp2_ccerr_default(&error);
        if (liberr == NGTCP2_ERR_CRYPTO) ngtcp2_ccerr_set_tls_alert(&error, ngtcp2_conn_get_tls_alert2(conn), nullptr, 0);
        else ngtcp2_ccerr_set_liberr(&error, liberr, nullptr, 0);
        write_close(error);
    }

    void write_close(const ngtcp2_ccerr& error) {
        closed = true;
        if (ngtcp2_conn_in_closing_period(conn) != 0 || ngtcp2_conn_in_draining_period(conn) != 0) return;
        std::array<std::uint8_t, kPacketBuffer> buf{};
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        ngtcp2_pkt_info pi{};
        const ngtcp2_ssize n = ngtcp2_conn_write_connection_close(conn, &ps.path, &pi, buf.data(), buf.size(), &error, static_cast<ngtcp2_tstamp>(now));
        if (n > 0) send_packet(ps.path, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
    }

    void read(const platform::SocketAddress& from, std::span<const std::uint8_t> packet) {
        if (closed) return;
        SockAddr remote_now;
        remote_now.set(from);
        ngtcp2_path path{local.addr(), remote_now.addr(), nullptr};
        ngtcp2_pkt_info pi{};
        const int rv = ngtcp2_conn_read_pkt(conn, &path, &pi, packet.data(), packet.size(), static_cast<ngtcp2_tstamp>(now));
        if (rv == 0) return;
        if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING) {
            closed = true;
            close_error = ngtcp2_conn_get_ccerr(conn)->error_code;
            return;
        }
        if (rv == NGTCP2_ERR_DROP_CONN || rv == NGTCP2_ERR_RETRY) {
            closed = true;
            return;
        }
        fail(rv);
    }

    void timers() {
        if (closed) return;
        const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(conn);
        if (static_cast<ngtcp2_tstamp>(now) < expiry) return;
        const int rv = ngtcp2_conn_handle_expiry(conn, static_cast<ngtcp2_tstamp>(now));
        if (rv == NGTCP2_ERR_IDLE_CLOSE || rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT) closed = true;
        else if (rv != 0) fail(rv);
    }

    // one packet per call: a datagram, else stream data, else whatever ngtcp2 has to send (acks, control, retransmissions)
    void flush() {
        if (closed) return;
        std::array<std::uint8_t, kPacketBuffer> buf{};
        for (auto& [id, s] : streams) s.blocked = false;
        bool datagrams_blocked = !established;
        for (std::size_t k = 0; k < kMaxPacketsPerFlush; ++k) {
            ngtcp2_path_storage ps;
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_pkt_info pi{};
            const auto ts = static_cast<ngtcp2_tstamp>(now);
            ngtcp2_ssize n = 0;
            if (!datagrams_out.empty() && !datagrams_blocked) {
                int accepted = 0;
                ngtcp2_vec v{datagrams_out.front().data(), datagrams_out.front().size()};
                n = ngtcp2_conn_writev_datagram(conn, &ps.path, &pi, buf.data(), buf.size(), &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &v, 1, ts);
                if (accepted != 0 || n == NGTCP2_ERR_INVALID_ARGUMENT) datagrams_out.pop_front();
                if (n == NGTCP2_ERR_INVALID_ARGUMENT) continue;
                if (accepted == 0) datagrams_blocked = true;
            } else {
                Stream* s = nullptr;
                std::int64_t id = -1;
                for (auto& [sid, st] : streams) {
                    if (st.blocked || st.send_closed) continue;
                    if (st.written < st.total || (st.fin_queued && !st.fin_written)) {
                        s = &st;
                        id = sid;
                        break;
                    }
                }
                ngtcp2_vec v{nullptr, 0};
                std::size_t count = 0;
                std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_NONE;
                if (s != nullptr) {
                    for (const Chunk& c : s->out) {
                        if (s->written < c.offset + c.bytes.size()) {
                            const std::size_t skip = static_cast<std::size_t>(s->written - c.offset);
                            v = {const_cast<std::uint8_t*>(c.bytes.data()) + skip, c.bytes.size() - skip};
                            count = 1;
                            break;
                        }
                    }
                    const bool last = count == 0 || s->written + v.len == s->total;
                    if (s->fin_queued && last) flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
                }
                ngtcp2_ssize consumed = -1;
                n = ngtcp2_conn_writev_stream(conn, &ps.path, &pi, buf.data(), buf.size(), &consumed, flags, id, count != 0 ? &v : nullptr, count, ts);
                if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED || n == NGTCP2_ERR_STREAM_SHUT_WR || n == NGTCP2_ERR_STREAM_NOT_FOUND) {
                    if (s != nullptr) {
                        s->blocked = true;
                        if (n != NGTCP2_ERR_STREAM_DATA_BLOCKED) s->send_closed = true;
                    }
                    continue;
                }
                if (s != nullptr && consumed >= 0) {
                    s->written += static_cast<std::uint64_t>(consumed);
                    if ((flags & NGTCP2_WRITE_STREAM_FLAG_FIN) != 0 && s->written == s->total) s->fin_written = true;
                }
                if (s != nullptr && consumed < 0 && n == 0) s->blocked = true;
            }
            if (n < 0) {
                fail(static_cast<int>(n));
                return;
            }
            if (n == 0) {
                bool more = false;
                for (auto& [sid, st] : streams) more = more || (!st.blocked && !st.send_closed && (st.written < st.total || (st.fin_queued && !st.fin_written)));
                if (!more && (datagrams_out.empty() || datagrams_blocked)) break;
                continue;
            }
            send_packet(ps.path, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
        }
        ngtcp2_conn_update_pkt_tx_time(conn, static_cast<ngtcp2_tstamp>(now));
    }

    [[nodiscard]] std::size_t max_datagram() const {
        if (!established) return 0;
        const ngtcp2_transport_params* p = ngtcp2_conn_get_remote_transport_params(conn);
        if (p == nullptr || p->max_datagram_frame_size == 0) return 0;
        const std::size_t udp = ngtcp2_conn_get_path_max_tx_udp_payload_size(conn);
        const std::size_t dcid = ngtcp2_conn_get_dcid(conn)->datalen;
        const std::size_t header = 1 + dcid + 4 + 16 + 1 + 2;  // short header, packet number, tag, frame type and length
        const std::size_t by_path = udp > header ? udp - header : 0;
        const std::size_t by_peer = p->max_datagram_frame_size > 3 ? static_cast<std::size_t>(p->max_datagram_frame_size) - 3 : 0;
        return std::min(by_path, by_peer);
    }
};

Conn* from(void* user_data) { return static_cast<Conn*>(user_data); }

int on_recv_stream_data(ngtcp2_conn*, std::uint32_t flags, std::int64_t id, std::uint64_t, const std::uint8_t* data, std::size_t length, void* user, void*) {
    Stream& s = from(user)->streams[id];
    s.in.insert(s.in.end(), data, data + length);
    if ((flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0) s.fin_received = true;
    return 0;
}

int on_stream_open(ngtcp2_conn*, std::int64_t id, void* user) {
    Conn* c = from(user);
    c->streams[id];
    c->accept_queue.push_back(id);
    return 0;
}

int on_stream_close(ngtcp2_conn*, std::uint32_t, std::int64_t id, std::uint64_t, std::uint64_t, void* user, void*) {
    if (Stream* s = from(user)->find(id)) s->closed = true;
    return 0;
}

int on_stream_reset(ngtcp2_conn*, std::int64_t id, std::uint64_t, std::uint64_t error, void* user, void*) {
    Stream& s = from(user)->streams[id];
    s.reset = true;
    s.reset_error = error;
    return 0;
}

int on_stop_sending(ngtcp2_conn*, std::int64_t id, std::uint64_t, void* user, void*) {
    Stream& s = from(user)->streams[id];
    s.send_closed = true;
    return 0;
}

int on_acked(ngtcp2_conn*, std::int64_t id, std::uint64_t offset, std::uint64_t length, void* user, void*) {
    Stream* s = from(user)->find(id);
    if (s == nullptr) return 0;
    while (!s->out.empty() && s->out.front().offset + s->out.front().bytes.size() <= offset + length) s->out.pop_front();
    return 0;
}

int on_recv_datagram(ngtcp2_conn*, std::uint32_t, const std::uint8_t* data, std::size_t length, void* user) {
    Conn* c = from(user);
    if (c->datagrams_in.size() < kMaxDatagramQueue) c->datagrams_in.emplace_back(data, data + length);
    return 0;
}

int on_handshake_completed(ngtcp2_conn*, void* user) {
    from(user)->established = true;
    return 0;
}

void on_rand(std::uint8_t* dest, std::size_t length, const ngtcp2_rand_ctx*) { randombytes_buf(dest, length); }

int on_new_connection_id(ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t length, void* user) {
    randombytes_buf(cid->data, length);
    cid->datalen = length;
    randombytes_buf(token->data, sizeof token->data);
    Conn* c = from(user);
    if (c->map != nullptr) {
        const std::string key = cid_key(cid->data, cid->datalen);
        (*c->map)[key] = c->self.lock();
        c->cids.push_back(key);
    }
    return 0;
}

int on_remove_connection_id(ngtcp2_conn*, const ngtcp2_cid* cid, void* user) {
    Conn* c = from(user);
    if (c->map != nullptr) c->map->erase(cid_key(cid->data, cid->datalen));
    return 0;
}

ngtcp2_conn* get_conn(ngtcp2_crypto_conn_ref* ref) { return static_cast<Conn*>(ref->user_data)->conn; }

ngtcp2_callbacks callbacks(bool server) {
    ngtcp2_callbacks cb{};
    if (server) cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    else {
        cb.client_initial = ngtcp2_crypto_client_initial_cb;
        cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    }
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = on_rand;
    cb.get_new_connection_id2 = on_new_connection_id;
    cb.remove_connection_id = on_remove_connection_id;
    cb.recv_stream_data = on_recv_stream_data;
    cb.stream_open = on_stream_open;
    cb.stream_reset = on_stream_reset;
    cb.stream_close2 = on_stream_close;
    cb.recv_stop_sending = on_stop_sending;
    cb.acked_stream_data_offset = on_acked;
    cb.recv_datagram = on_recv_datagram;
    cb.handshake_completed = on_handshake_completed;
    return cb;
}

void transport_params(ngtcp2_transport_params& p, const Settings& s) {
    ngtcp2_transport_params_default(&p);
    p.initial_max_streams_bidi = s.max_streams;
    p.initial_max_streams_uni = s.max_streams;
    p.initial_max_stream_data_bidi_local = s.stream_window;
    p.initial_max_stream_data_bidi_remote = s.stream_window;
    p.initial_max_stream_data_uni = s.stream_window;
    p.initial_max_data = s.stream_window * 16;
    p.max_idle_timeout = static_cast<ngtcp2_duration>(s.idle_timeout_ns);
    p.max_datagram_frame_size = s.max_datagram_frame_size;
}

// What WebTransport holds: a handle on a connection the listener or its own poll drives.
class Handle final : public QuicConnection {
public:
    explicit Handle(std::shared_ptr<Conn> c) : c_(std::move(c)) {}
    ~Handle() override {
        if (!c_->closed) close(0, {});
        c_->released = true;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    void poll(std::int64_t now_ns) override {
        Conn& c = *c_;
        c.now = now_ns;
        if (!c.server) {
            std::array<std::uint8_t, kPacketBuffer> buf{};
            const std::uint64_t before = c.own_socket.passed_over();
            for (std::size_t k = 0; k + (c.own_socket.passed_over() - before) < kMaxReceivesPerPoll && !c.closed; ++k) {
                platform::SocketAddress from;
                const std::ptrdiff_t n = c.own_socket.recv_from(from, buf);
                if (n == platform::kPassedOver) continue;
                if (n <= 0) break;
                c.read(from, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
            }
        }
        c.timers();
        c.flush();
        // a stream ngtcp2 closed goes once the application read its end (or never reads: a stream this end opened one way)
        std::erase_if(c.streams, [&c](const auto& e) {
            const auto sid = static_cast<QuicStreamId>(e.first);
            const bool local_uni = quic_stream_client_initiated(sid) != c.server && !quic_stream_bidirectional(sid);
            return e.second.closed && e.second.in.empty() && e.second.out.empty() && (e.second.end_read || local_uni);
        });
    }
    [[nodiscard]] bool established() const noexcept override { return c_->established && !c_->closed; }
    [[nodiscard]] bool closed() const noexcept override { return c_->closed; }
    [[nodiscard]] std::uint64_t close_error() const noexcept override { return c_->close_error; }
    void close(std::uint64_t application_error, std::string_view reason) override {
        if (c_->closed) return;
        ngtcp2_ccerr error;
        ngtcp2_ccerr_default(&error);
        ngtcp2_ccerr_set_application_error(&error, application_error, reinterpret_cast<const std::uint8_t*>(reason.data()), reason.size());
        c_->close_error = application_error;
        c_->write_close(error);
    }
    [[nodiscard]] bool is_server() const noexcept override { return c_->server; }
    [[nodiscard]] Address peer_address() const override { return c_->peer; }
    bool open_stream(bool bidirectional, QuicStreamId& id) override {
        if (!established()) return false;
        std::int64_t sid = -1;
        const int rv = bidirectional ? ngtcp2_conn_open_bidi_stream(c_->conn, &sid, nullptr) : ngtcp2_conn_open_uni_stream(c_->conn, &sid, nullptr);
        if (rv != 0) return false;
        c_->streams[sid];
        id = static_cast<QuicStreamId>(sid);
        return true;
    }
    bool accept_stream(QuicStreamId& id) override {
        if (c_->accept_queue.empty()) return false;
        id = static_cast<QuicStreamId>(c_->accept_queue.front());
        c_->accept_queue.pop_front();
        return true;
    }
    bool stream_write(QuicStreamId id, std::span<const std::uint8_t> data, bool fin) override {
        Stream* s = c_->find(static_cast<std::int64_t>(id));
        if (c_->closed || s == nullptr || s->send_closed || s->fin_queued) return false;
        if (!data.empty()) {
            s->out.push_back({std::vector<std::uint8_t>(data.begin(), data.end()), s->total});
            s->total += data.size();
        }
        s->fin_queued = fin;
        return true;
    }
    QuicStreamRead stream_read(QuicStreamId id, std::span<std::uint8_t> out) override {
        QuicStreamRead r;
        Stream* s = c_->find(static_cast<std::int64_t>(id));
        if (s == nullptr) {
            r.reset = true;
            return r;
        }
        const std::size_t n = std::min(out.size(), s->in.size());
        std::copy_n(s->in.begin(), n, out.begin());
        s->in.erase(s->in.begin(), s->in.begin() + static_cast<std::ptrdiff_t>(n));
        if (n != 0 && !c_->closed) {
            (void)ngtcp2_conn_extend_max_stream_offset(c_->conn, static_cast<std::int64_t>(id), n);
            ngtcp2_conn_extend_max_offset(c_->conn, n);
        }
        r.bytes = n;
        r.fin = s->fin_received && s->in.empty();
        r.reset = s->reset && s->in.empty();
        r.error = s->reset_error;
        if (r.fin || r.reset) s->end_read = true;
        return r;
    }
    void stream_reset(QuicStreamId id, std::uint64_t error, std::uint64_t) override {
        Stream* s = c_->find(static_cast<std::int64_t>(id));
        if (s == nullptr || c_->closed) return;
        (void)ngtcp2_conn_shutdown_stream_write(c_->conn, 0, static_cast<std::int64_t>(id), error);  // ngtcp2 has no RESET_STREAM_AT: the whole send side goes
        s->send_closed = true;
        s->out.clear();
    }
    void stream_stop_sending(QuicStreamId id, std::uint64_t error) override {
        if (c_->find(static_cast<std::int64_t>(id)) != nullptr && !c_->closed) (void)ngtcp2_conn_shutdown_stream_read(c_->conn, 0, static_cast<std::int64_t>(id), error);
    }
    [[nodiscard]] std::size_t max_datagram_size() const noexcept override { return c_->closed ? 0 : c_->max_datagram(); }
    bool datagram_send(std::span<const std::uint8_t> payload) override {
        if (c_->closed || payload.empty() || payload.size() > c_->max_datagram() || c_->datagrams_out.size() >= kMaxDatagramQueue) return false;
        c_->datagrams_out.emplace_back(payload.begin(), payload.end());
        return true;
    }
    bool datagram_receive(std::span<std::uint8_t> out, std::size_t& size) override {
        if (c_->datagrams_in.empty()) return false;
        const std::vector<std::uint8_t>& d = c_->datagrams_in.front();
        size = d.size();
        std::copy_n(d.begin(), std::min(out.size(), d.size()), out.begin());
        c_->datagrams_in.pop_front();
        return true;
    }

private:
    std::shared_ptr<Conn> c_;
};

}  // namespace

// Tokens that come back at `rate` a second up to `most`.
struct HandshakeRate {
    double tokens = 0;
    std::int64_t at = 0;
    Address source{};
    void refill(std::int64_t now, double rate, double most) {
        tokens = std::min(most, tokens + static_cast<double>(std::max<std::int64_t>(now - at, 0)) * 1e-9 * rate);
        at = std::max(at, now);
    }
};
// Whose turn a handshake takes: a proven address's IPv4 address or IPv6 network of 48 bits, one turn for all unproven ones since a sender can forge any.
Address turn_of(Address source, bool validated) {
    if (!validated) return {};
    if (source.kind == Address::Kind::IPv6) std::fill(source.bytes.begin() + 6, source.bytes.end(), std::uint8_t{0});
    return source;
}
// The Initials of a client whose handshake has not had its turn.
struct Arriving {
    platform::SocketAddress from;
    Address source, network;
    std::string cid;  // the client's destination id, by which its next Initials are found
    ngtcp2_cid original{};
    bool validated = false;
    std::int64_t since = 0;
    std::vector<std::vector<std::uint8_t>> packets;
};

struct QuicServer::Impl {
    QuicServerConfig config;
    Settings settings;
    platform::UdpSocket socket;
    SockAddr local;
    ptls_context_t context{};
    ClientHelloCheck client_hello;
    ptls_minicrypto_secp256r1sha256_sign_certificate_t sign{};
    std::vector<ptls_iovec_t> certificates;
    ConnMap by_cid;
    std::vector<std::shared_ptr<Conn>> conns;
    std::deque<std::shared_ptr<Conn>> waiting;
    std::deque<Arriving> arriving;
    std::deque<Address> served;  // networks in the order of their latest turn
    HandshakeRate all, answers, checks;
    std::vector<HandshakeRate> sources;  // those below their full burst
    std::int64_t now = 0;
    std::array<std::uint8_t, 32> retry_secret{};
    QuicServerStats stats;

    // Whether `rate`, `per_second` with a tenth of a second at once, still pays for what a stranger's packet asks.
    [[nodiscard]] bool pay(HandshakeRate& rate, std::uint32_t per_second) {
        if (per_second == 0) return true;
        rate.refill(now, per_second, std::max(per_second / 10.0, 1.0));
        if (rate.tokens < 1) { ++stats.refused; return false; }
        --rate.tokens;
        return true;
    }

    // RFC 9000 section 8.1: a Retry proves the source address before the server keeps any state for it
    void send_retry(const ngtcp2_pkt_hd& hd, const platform::SocketAddress& from, std::size_t received) {
        if (!pay(answers, config.retries_per_second)) return;
        SockAddr remote;
        remote.set(from);
        ngtcp2_cid scid;
        scid.datalen = kCidBytes;
        randombytes_buf(scid.data, kCidBytes);
        std::array<std::uint8_t, NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2> token{};
        const ngtcp2_ssize length = ngtcp2_crypto_generate_retry_token2(token.data(), retry_secret.data(), retry_secret.size(), hd.version, remote.addr().addr, remote.length, &scid, &hd.dcid,
                                                                         static_cast<ngtcp2_tstamp>(now));
        if (length < 0) return;
        std::array<std::uint8_t, kPacketBuffer> buf{};
        const ngtcp2_ssize n = ngtcp2_crypto_write_retry(buf.data(), std::min(buf.size(), 3 * received), hd.version, &hd.scid, &scid, &hd.dcid, token.data(), static_cast<std::size_t>(length));
        if (n <= 0) return;
        ++stats.retries;
        (void)socket.send_to(from, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
    }

    ~Impl() {
        for (const std::shared_ptr<Conn>& c : conns) {
            c->map = nullptr;
            c->socket = nullptr;
            c->closed = true;
        }
    }

    void version_negotiation(const platform::SocketAddress& from, const ngtcp2_version_cid& vc) {
        if (!pay(answers, config.retries_per_second)) return;
        std::array<std::uint8_t, kPacketBuffer> buf{};
        const std::uint32_t versions[] = {kQuicVersion1};
        std::uint8_t unused = 0;
        randombytes_buf(&unused, 1);
        const ngtcp2_ssize n = ngtcp2_pkt_write_version_negotiation(buf.data(), buf.size(), unused, vc.scid, vc.scidlen, vc.dcid, vc.dcidlen, versions, 1);
        if (n > 0) (void)socket.send_to(from, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
    }

    void accept_new(const platform::SocketAddress& from, std::span<const std::uint8_t> packet) {
        ngtcp2_pkt_hd hd;
        if (ngtcp2_accept(&hd, packet.data(), packet.size()) != 0) return;
        const std::string cid = cid_key(hd.dcid.data, hd.dcid.datalen);
        if (const auto known = std::ranges::find(arriving, cid, &Arriving::cid); known != arriving.end()) {
            if (known->from == from && known->packets.size() < kMaxHelloPackets) known->packets.emplace_back(packet.begin(), packet.end());
            return;
        }
        const Address source = jage::net::source_of(Address::from(from));
        std::size_t unvalidated = 0, from_source = 0;
        for (const Arriving& a : arriving) {
            unvalidated += a.validated ? 0 : 1;
            from_source += a.source == source ? 1 : 0;
        }
        for (const std::shared_ptr<Conn>& c : conns) {
            if (c->established || c->closed) continue;
            unvalidated += c->validated ? 0 : 1;
            from_source += c->source == source ? 1 : 0;
        }
        ngtcp2_cid original = hd.dcid;
        bool validated = false;
        if (hd.tokenlen != 0 && hd.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2) {
            if (!pay(checks, config.token_checks_per_second)) return;
            SockAddr remote;
            remote.set(from);
            if (ngtcp2_crypto_verify_retry_token2(&original, hd.token, hd.tokenlen, retry_secret.data(), retry_secret.size(), hd.version, remote.addr().addr, remote.length, &hd.dcid,
                                                  static_cast<ngtcp2_duration>(config.retry_token_life_ns), static_cast<ngtcp2_tstamp>(now)) != 0) {
                ++stats.refused;
                return;
            }
            validated = true;
        }
        // a forged source spends at most half of the burst, so the address's owner still has the other half
        const bool limited = config.handshakes_per_second != 0;
        const double most = source_burst();
        const auto spent = std::ranges::find(sources, source, &HandshakeRate::source);
        if (spent != sources.end()) spent->refill(now, config.source_handshakes_per_second, most);
        const double left = spent != sources.end() ? spent->tokens : most;
        if (!validated && (unvalidated >= config.retry_threshold || from_source >= config.max_handshakes_per_source || (limited && left < most / 2 + 1))) {
            send_retry(hd, from, packet.size());
            return;
        }
        // even a proven source gets a bounded share and rate
        const Address network = turn_of(source, validated);
        if (from_source >= config.max_handshakes_per_source * 4 || (limited && left < 1) || !make_place(network)) { ++stats.refused; return; }
        if (limited && spent != sources.end()) --spent->tokens;
        else if (limited) sources.push_back({most - 1, now, source});
        Arriving& a = arriving.emplace_back();
        a.from = from;
        a.source = source;
        a.network = network;
        a.cid = cid;
        a.original = original;
        a.validated = validated;
        a.since = now;
        a.packets.emplace_back(packet.begin(), packet.end());
    }

    [[nodiscard]] double source_burst() const { return static_cast<double>(config.source_handshakes_per_second) * kSourceBurst; }

    // In a full server the network that waits with the most gives up its newest, unless the newcomer's waits with as many.
    [[nodiscard]] bool make_place(const Address& network) {
        if (conns.size() + arriving.size() < config.max_connections) return true;
        std::unordered_map<Address, std::size_t, AddressHash> held;
        for (const Arriving& a : arriving) ++held[a.network];
        const auto most = std::ranges::max_element(held, {}, [](const auto& h) { return h.second; });
        if (most == held.end() || most->second <= held[network] + 1) return false;
        const auto newest = std::ranges::find(arriving.rbegin(), arriving.rend(), most->first, &Arriving::network);
        arriving.erase(std::next(newest).base());
        ++stats.refused;
        return true;
    }

    // The oldest of the network whose latest turn lies furthest back.
    [[nodiscard]] Arriving take_next() {
        const auto turn = [&](const Arriving& a) {
            const auto it = std::ranges::find(served, a.network);
            return it == served.end() ? std::ptrdiff_t{-1} : it - served.begin();
        };
        const auto next = std::ranges::min_element(arriving, {}, turn);
        Arriving a = std::move(*next);
        arriving.erase(next);
        if (const auto it = std::ranges::find(served, a.network); it != served.end()) served.erase(it);
        served.push_back(a.network);
        if (served.size() > kServedNetworks) served.pop_front();
        return a;
    }

    // At most one in a poll: the rest waits, and nobody waits longer than a handshake may take.
    void begin_handshakes() {
        stats.refused += std::erase_if(arriving, [&](const Arriving& a) { return now - a.since > config.handshake_timeout_ns; });
        const bool limited = config.handshakes_per_second != 0;
        all.refill(now, config.handshakes_per_second, 1);
        while (!arriving.empty() && (!limited || all.tokens >= 1)) {
            if (limited) --all.tokens;
            begin(take_next());
        }
        std::erase_if(sources, [&](HandshakeRate& s) {
            s.refill(now, config.source_handshakes_per_second, source_burst());
            return s.tokens >= source_burst();
        });
    }

    void begin(const Arriving& a) {
        ngtcp2_pkt_hd hd;
        if (ngtcp2_accept(&hd, a.packets.front().data(), a.packets.front().size()) != 0) return;
        const platform::SocketAddress& from = a.from;
        const ngtcp2_cid original = a.original;
        const bool validated = a.validated;
        auto c = std::make_shared<Conn>();
        c->validated = validated;
        c->source = a.source;
        c->self = c;
        c->server = true;
        c->socket = &socket;
        c->local = local;
        c->remote.set(from);
        c->peer = Address::from(from);
        c->map = &by_cid;
        c->now = now;
        c->ref = {&get_conn, c.get()};
        ngtcp2_cid scid;
        scid.datalen = kCidBytes;
        randombytes_buf(scid.data, kCidBytes);
        ngtcp2_settings s;
        ngtcp2_settings_default(&s);
        s.initial_ts = static_cast<ngtcp2_tstamp>(now);
        s.handshake_timeout = static_cast<ngtcp2_duration>(config.handshake_timeout_ns);
        if (validated) {
            s.token = hd.token;
            s.tokenlen = hd.tokenlen;
            s.token_type = NGTCP2_TOKEN_TYPE_RETRY;
        }
        ngtcp2_transport_params p;
        transport_params(p, settings);
        p.original_dcid = original;
        p.original_dcid_present = 1;
        if (validated) {
            p.retry_scid = hd.dcid;
            p.retry_scid_present = 1;
        }
        ngtcp2_path path{c->local.addr(), c->remote.addr(), nullptr};
        const ngtcp2_callbacks cb = callbacks(true);
        if (ngtcp2_conn_server_new(&c->conn, &hd.scid, &scid, &path, hd.version, &cb, &s, &p, nullptr, c.get()) != 0) return;
        ngtcp2_crypto_picotls_ctx_init(&c->tls);
        c->tls.ptls = ptls_server_new(&context);
        if (c->tls.ptls == nullptr) return;
        *ptls_get_data_ptr(c->tls.ptls) = &c->ref;
        c->extensions[0].type = UINT16_MAX;
        c->extensions[1].type = UINT16_MAX;
        c->tls.handshake_properties.additional_extensions = c->extensions;
        if (ngtcp2_crypto_picotls_configure_server_session(&c->tls) != 0) return;
        ngtcp2_conn_set_tls_native_handle(c->conn, &c->tls);
        for (const std::string& key : {cid_key(hd.dcid.data, hd.dcid.datalen), cid_key(scid.data, scid.datalen)}) {
            by_cid[key] = c;
            c->cids.push_back(key);
        }
        conns.push_back(c);
        waiting.push_back(c);
        ++stats.accepted;
        for (const std::vector<std::uint8_t>& packet : a.packets) read(*c, from, packet);
    }

    // A known connection id passes every limit on Initials, so an unfinished handshake has a share of its own.
    void read(Conn& c, const platform::SocketAddress& from, std::span<const std::uint8_t> packet) {
        if (!c.established && (packet.front() & 0x80) != 0 && ++c.handshake_packets > kMaxHandshakePackets) {
            ++stats.over_share;
            return;
        }
        ++stats.read;
        c.now = now;
        c.read(from, packet);
    }

    void receive(const platform::SocketAddress& from, std::span<const std::uint8_t> packet) {
        ngtcp2_version_cid vc;
        const int rv = ngtcp2_pkt_decode_version_cid(&vc, packet.data(), packet.size(), kCidBytes);
        if (rv == NGTCP2_ERR_VERSION_NEGOTIATION) {
            version_negotiation(from, vc);
            return;
        }
        if (rv != 0) return;
        const auto it = by_cid.find(cid_key(vc.dcid, vc.dcidlen));
        if (it != by_cid.end()) {
            read(*it->second, from, packet);
            return;
        }
        accept_new(from, packet);
    }
};

QuicServer::QuicServer() : impl_(std::make_unique<Impl>()) {}
QuicServer::~QuicServer() = default;

bool QuicServer::open(const QuicServerConfig& config, std::string& error) {
    Impl& m = *impl_;
    if (sodium_init() < 0) return error = "libsodium did not initialise", false;
    if (config.identity.chain.empty()) return error = "a QUIC server needs a certificate (make_self_signed_identity or load_pem_identity)", false;
    m.config = config;
    m.settings = {std::max(config.idle_timeout_ns, config.handshake_timeout_ns), config.max_streams, config.stream_window, config.max_datagram_frame_size};  // the idle timer also runs in the handshake
    platform::SocketAddress bind;
    if (!config.bind.to(bind) || !m.socket.open(bind, std::size_t{4} << 20)) return error = "cannot bind " + to_string(config.bind), false;
    m.local.set(m.socket.local_address());
    randombytes_buf(m.retry_secret.data(), m.retry_secret.size());
    init_context(m.context, jage_ptls_server_suites);
    m.client_hello.super.cb = &check_client_hello;
    m.client_hello.names = &m.config.server_names;
    m.context.on_client_hello = &m.client_hello.super;
    for (const std::vector<std::uint8_t>& der : m.config.identity.chain) m.certificates.push_back({const_cast<std::uint8_t*>(der.data()), der.size()});
    m.context.certificates.list = m.certificates.data();
    m.context.certificates.count = m.certificates.size();
    x509::use_sodium_rng();
    if (ptls_minicrypto_init_secp256r1sha256_sign_certificate(&m.sign, ptls_iovec_init(m.config.identity.private_key.data(), 32)) != 0)
        return error = "the private key is not a P-256 key", false;
    m.context.sign_certificate = &m.sign.super;
    if (ngtcp2_crypto_picotls_configure_server_context(&m.context) != 0) return error = "ngtcp2 rejected the TLS context", false;
    return true;
}

void QuicServer::poll(std::int64_t now_ns) {
    Impl& m = *impl_;
    m.now = now_ns;
    std::array<std::uint8_t, kPacketBuffer> buf{};
    const std::uint64_t before = m.socket.passed_over();
    for (std::size_t k = 0; k + (m.socket.passed_over() - before) < kMaxReceivesPerPoll; ++k) {
        platform::SocketAddress from;
        const std::ptrdiff_t n = m.socket.recv_from(from, buf);
        if (n == platform::kPassedOver) continue;
        if (n <= 0) break;
        m.receive(from, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
    }
    m.stats.passed_over = m.socket.passed_over();
    m.begin_handshakes();
    for (const std::shared_ptr<Conn>& c : m.conns) {
        c->now = now_ns;
        c->timers();
        c->flush();
    }
    std::erase_if(m.waiting, [](const std::shared_ptr<Conn>& c) { return c->closed; });  // a handshake that timed out before anyone took it
    std::erase_if(m.conns, [&](const std::shared_ptr<Conn>& c) {
        if (!c->closed || (c->handed_out && !c->released)) return false;
        for (const std::string& key : c->cids) m.by_cid.erase(key);
        c->map = nullptr;
        return true;
    });
}

std::unique_ptr<QuicConnection> QuicServer::accept() {
    Impl& m = *impl_;
    while (!m.waiting.empty()) {
        std::shared_ptr<Conn> c = std::move(m.waiting.front());
        m.waiting.pop_front();
        if (!c->closed) {
            c->handed_out = true;
            return std::make_unique<Handle>(std::move(c));
        }
        c->released = true;  // closed before anyone took it
    }
    return nullptr;
}

bool QuicServer::wait(int timeout_ms) { return impl_->socket.wait(timeout_ms); }
Address QuicServer::local_address() const { return Address::from(impl_->socket.local_address()); }
std::size_t QuicServer::connection_count() const noexcept { return impl_->conns.size(); }
QuicServerStats QuicServer::stats() const noexcept {
    QuicServerStats s = impl_->stats;
    s.waiting = impl_->arriving.size();
    return s;
}

std::unique_ptr<QuicConnection> quic_connect(const Address& server, const QuicClientConfig& config, std::int64_t now_ns, std::string& error) {
    if (sodium_init() < 0) return error = "libsodium did not initialise", nullptr;
    if (config.certificate_hashes.empty()) return error = "minicrypto verifies no certificate chain: pin the server's certificate hash", nullptr;
    platform::SocketAddress target;
    if (!server.to(target)) return error = "not an IP address: " + to_string(server), nullptr;
    auto c = std::make_shared<Conn>();
    c->self = c;
    c->now = now_ns;
    c->peer = server;
    platform::SocketAddress bind;
    bind.v6 = target.v6;
    if (!c->own_socket.open(bind)) return error = "cannot open a UDP socket", nullptr;
    c->socket = &c->own_socket;
    c->local.set(c->own_socket.local_address());
    c->remote.set(target);
    c->ref = {&get_conn, c.get()};
    init_context(c->client_context, g_client_suites);
    c->verifier.super.cb = &verify_certificate;
    c->verifier.super.algos = g_verify_algorithms;
    c->verifier.pins = config.certificate_hashes;
    c->client_context.verify_certificate = &c->verifier.super;
    if (ngtcp2_crypto_picotls_configure_client_context(&c->client_context) != 0) return error = "ngtcp2 rejected the TLS context", nullptr;
    ngtcp2_cid dcid, scid;
    dcid.datalen = kCidBytes;
    scid.datalen = kCidBytes;
    randombytes_buf(dcid.data, kCidBytes);
    randombytes_buf(scid.data, kCidBytes);
    ngtcp2_settings s;
    ngtcp2_settings_default(&s);
    s.initial_ts = static_cast<ngtcp2_tstamp>(now_ns);
    s.handshake_timeout = static_cast<ngtcp2_duration>(config.handshake_timeout_ns);
    ngtcp2_transport_params p;
    transport_params(p, {std::max(config.idle_timeout_ns, config.handshake_timeout_ns), config.max_streams, config.stream_window, config.max_datagram_frame_size});
    ngtcp2_path path{c->local.addr(), c->remote.addr(), nullptr};
    const ngtcp2_callbacks cb = callbacks(false);
    if (ngtcp2_conn_client_new(&c->conn, &dcid, &scid, &path, kQuicVersion1, &cb, &s, &p, nullptr, c.get()) != 0) return error = "ngtcp2 refused the connection", nullptr;
    ngtcp2_crypto_picotls_ctx_init(&c->tls);
    c->tls.ptls = ptls_client_new(&c->client_context);
    if (c->tls.ptls == nullptr) return error = "picotls refused the client", nullptr;
    *ptls_get_data_ptr(c->tls.ptls) = &c->ref;
    c->extensions[0].type = UINT16_MAX;
    c->extensions[1].type = UINT16_MAX;
    c->tls.handshake_properties.additional_extensions = c->extensions;
    if (ngtcp2_crypto_picotls_configure_client_session(&c->tls, c->conn) != 0) return error = "ngtcp2 rejected the TLS session", nullptr;
    c->tls.handshake_properties.client.negotiated_protocols.list = g_h3_list;
    c->tls.handshake_properties.client.negotiated_protocols.count = 1;
    (void)ptls_set_server_name(c->tls.ptls, config.server_name.c_str(), config.server_name.size());
    ngtcp2_conn_set_tls_native_handle(c->conn, &c->tls);
    auto handle = std::make_unique<Handle>(std::move(c));
    handle->poll(now_ns);
    return handle;
}

}  // namespace jage::net
