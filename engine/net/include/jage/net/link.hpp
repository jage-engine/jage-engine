#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/platform/net.hpp"

// Datagram links the transport runs over: UDP, the in-process loopback, the simulator, WebSocket and WebTransport sessions.
namespace jage::net {

constexpr std::size_t kMaxDatagram = 1200;  // QUIC's floor: fits the IPv6 minimum MTU with headers
constexpr std::size_t kMinDatagram = 1100;  // the smallest datagram a link must carry (a fragment, an ack and the header)

struct Address {
    enum class Kind : std::uint8_t { None = 0, IPv4 = 1, IPv6 = 2, Local = 3 };
    Kind kind = Kind::None;
    std::array<std::uint8_t, 16> bytes{};  // IPv4 in the first four bytes; Local: the 64-bit id little-endian
    std::uint16_t port = 0;

    [[nodiscard]] bool operator==(const Address&) const noexcept = default;
    [[nodiscard]] bool valid() const noexcept { return kind != Kind::None; }
    [[nodiscard]] static Address ipv4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d, std::uint16_t port) noexcept;
    [[nodiscard]] static Address local(std::uint64_t id, std::uint16_t port = 0) noexcept;
    [[nodiscard]] static Address from(const platform::SocketAddress& a) noexcept;
    [[nodiscard]] bool to(platform::SocketAddress& out) const noexcept;
    [[nodiscard]] std::uint64_t local_id() const noexcept;
    [[nodiscard]] std::uint64_t hash() const noexcept;  // seeded per process, for hash tables only
};
// "1.2.3.4:5", "[::1]:5", "local:7" or "local:7:5"; a host name resolves (IPv4 first).
[[nodiscard]] bool parse_address(std::string_view text, Address& out);
[[nodiscard]] std::string to_string(const Address& a);

struct AddressHash {
    std::size_t operator()(const Address& a) const noexcept { return static_cast<std::size_t>(a.hash()); }
};

struct RelayQuality {
    std::int32_t ping_ms = -1;
    std::int32_t loss_ppm = -1;
    std::uint32_t pop = 0;
};

class Link {
public:
    virtual ~Link() = default;
    [[nodiscard]] virtual RelayQuality quality(const Address&) const { return {}; }
    [[nodiscard]] virtual bool relay() const noexcept { return false; }
    [[nodiscard]] virtual bool direct(const Address&) const noexcept { return false; }
    // the transport's Server took `peer` as a client, and let it go again (its goodbye was sent): a link with sessions ends the one of a client that left
    virtual void joined(const Address&) {}
    virtual void disconnected(const Address&) {}
    // whom a limit per source counts `peer` under: a session link names the machine at the other end
    [[nodiscard]] virtual Address source(const Address& peer) const { return peer; }
    // the machine `peer` comes from, with its port: of a session what the server saw or its proxy named
    [[nodiscard]] virtual Address remote(const Address& peer) const { return peer; }
    // false when the datagram could not be handed over (the transport treats it as lost)
    virtual bool send(const Address& to, std::span<const std::uint8_t> datagram) = 0;
    // bytes of the next datagram, 0 when none is waiting, platform::kPassedOver when only datagrams without content were taken and more
    // may wait (ask again), another negative value when the link failed
    virtual std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) = 0;
    // the datagrams `receive` took and passed over so far
    [[nodiscard]] virtual std::uint64_t passed_over() const noexcept { return 0; }
    [[nodiscard]] virtual Address local_address() const = 0;
    // true once the link ended for good (a WebSocket or WebTransport session that closed or failed): a negative receive from such a link is final, from UDP it is an error that passes
    [[nodiscard]] virtual bool closed() const noexcept { return false; }
    // the largest datagram to `peer` now, between kMinDatagram and kMaxDatagram (a WebTransport datagram is smaller)
    [[nodiscard]] virtual std::size_t max_datagram(const Address& peer) const { (void)peer; return kMaxDatagram; }
    // true when `send` and `receive` may run on any thread, one call at a time: the keep-alive thread uses such a link
    [[nodiscard]] virtual bool any_thread() const noexcept { return false; }
    // The process ran again after a suspension, in which a phone may have closed its sockets: the link goes on from a fresh one, a server's
    // on the port it had.
    virtual void reopen(bool same_port) { (void)same_port; }
    // The keep-alive thread, before and after it uses the link: what the owner's thread moves in and out of its queues otherwise.
    virtual void exchange() {}
    // the latest send this link could not hand over and why (UDP: the OS error, chapter 04); kind None while none failed
    [[nodiscard]] virtual platform::SendFailure send_failure() const { return {}; }
};

// A provider's own way to move datagrams, callable from any thread while nobody takes and feeds: `receive` hands out the next one of an
// admitted peer (its bytes, 0 when none waits), `send` takes one.
struct RelayExchange {
    std::uint32_t (*receive)(void* context, std::uint64_t* peer, std::uint8_t* bytes, std::uint32_t size) = nullptr;
    void (*send)(void* context, std::uint64_t peer, const std::uint8_t* bytes, std::uint32_t size) = nullptr;
    void* context = nullptr;
    [[nodiscard]] bool valid() const noexcept { return receive != nullptr && send != nullptr; }
};

// Queues at the boundary with an authenticated message provider; any thread may call it.
class RelayLink final : public Link {
public:
    explicit RelayLink(std::uint64_t id);
    ~RelayLink() override;
    [[nodiscard]] static Address address(std::uint64_t id) { return Address::local(id, 65535); }
    [[nodiscard]] static bool is_address(const Address& a) { return a.kind == Address::Kind::Local && a.port == 65535; }
    [[nodiscard]] Address local_address() const override { return local_; }
    [[nodiscard]] bool relay() const noexcept override { return true; }
    [[nodiscard]] std::size_t max_datagram(const Address&) const override { return kMinDatagram; }
    [[nodiscard]] RelayQuality quality(const Address& peer) const override;
    [[nodiscard]] bool admit(std::uint64_t id, std::span<const std::uint8_t> grant = {});
    void revoke(std::uint64_t id);
    void disconnected(const Address& peer) override { revoke(peer.local_id()); }
    [[nodiscard]] bool admitted(std::uint64_t id) const;
    void set_exchange(const RelayExchange& exchange);  // an empty one ends it: no call runs once this returns
    [[nodiscard]] bool any_thread() const noexcept override;  // with an exchange
    void exchange() override;
    [[nodiscard]] std::uint16_t open_udp(const Address& endpoint, bool host);
    [[nodiscard]] bool direct(const Address& peer) const noexcept override;
    [[nodiscard]] platform::SendFailure send_failure() const override;  // the direct UDP path's; a datagram it refused goes over the relay
    [[nodiscard]] std::uint64_t passed_over() const noexcept override;  // the direct UDP path's, with those no admitted peer sent
    [[nodiscard]] bool measure(std::uint64_t id, RelayQuality sample);
    [[nodiscard]] bool feed(std::uint64_t id, std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::uint32_t take(std::uint64_t& id, std::span<std::uint8_t> out);
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
private:
    struct Route;
    mutable std::recursive_mutex mutex_;
    RelayExchange exchange_;
    std::unique_ptr<class UdpLink> udp_;
    Address target_;
    std::uint64_t passed_over_ = 0;
    std::vector<std::size_t> free_indices_;
    std::ptrdiff_t receive_udp(Address& from, std::span<std::uint8_t> out);
    struct Packet { std::uint64_t id; std::vector<std::uint8_t> data; };
    using Queue = std::deque<Packet>;
    bool put(Queue& q, std::uint64_t id, std::span<const std::uint8_t> bytes);
    static std::uint32_t get(Queue& q, std::uint64_t& id, std::span<std::uint8_t> out);
    Address local_;
    Queue in_, out_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Route>> peers_;
};

class UdpLink final : public Link {
public:
    [[nodiscard]] bool open(const Address& bind, std::size_t buffer_bytes = std::size_t{1} << 21);
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override;  // on any thread, also while another one runs reopen
    [[nodiscard]] platform::SendFailure send_failure() const override { return socket_.last_send_failure(); }
    [[nodiscard]] std::uint64_t passed_over() const noexcept override { return socket_.passed_over(); }
    [[nodiscard]] bool any_thread() const noexcept override { return true; }
    void reopen(bool same_port) override;  // on another port, which the server follows, unless the link was bound to one of its own
    [[nodiscard]] platform::UdpSocket& socket() noexcept JAGE_LIFETIMEBOUND { return socket_; }
private:
    void bound();
    platform::UdpSocket socket_;
    mutable std::mutex at_mutex_;
    Address at_;  // the socket's address, under at_mutex_
    platform::SocketAddress bind_{};
    std::size_t buffer_bytes_ = 0;
};

// In-process links for the editor's multiplayer play and tests: deterministic FIFO delivery, thread-safe.
class LoopbackHub {
public:
    explicit LoopbackHub(std::size_t queue_limit = 4096) : queue_limit_(queue_limit) {}
    struct Stats { std::uint64_t delivered = 0, dropped = 0; };
    [[nodiscard]] Stats stats() const;
private:
    friend class LoopbackLink;
    struct Datagram { Address from; std::vector<std::uint8_t> bytes; };
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::deque<Datagram>> queues_;
    std::vector<std::vector<std::uint8_t>> spare_;
    std::size_t queue_limit_;
    Stats stats_;
};

class LoopbackLink final : public Link {
public:
    LoopbackLink(LoopbackHub& hub, std::uint64_t id);
    ~LoopbackLink() override;
    LoopbackLink(const LoopbackLink&) = delete;
    LoopbackLink& operator=(const LoopbackLink&) = delete;
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override { return Address::local(id_); }
    [[nodiscard]] platform::SendFailure send_failure() const override;  // Unreachable: no link has the address; TooLarge; Other: not a local address
    void rebind(std::uint64_t id);  // a new address, as a NAT rebinding or a network change gives a client
private:
    void refuse(platform::SendFailureKind kind, std::string text);  // under the hub's lock
    LoopbackHub& hub_;
    std::uint64_t id_;
    platform::SendFailure failure_;
};

}  // namespace jage::net
