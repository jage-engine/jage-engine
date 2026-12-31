#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

#include "host_name.hpp"
#include "inbox.hpp"
#include "jage/net/web_link.hpp"
#include "jage/net/quic.hpp"
#include "jage/net/websocket.hpp"
#include "jage/net/webtransport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::net {
namespace {

using jage::net::Address;
namespace platform = jage::platform;

constexpr std::uint64_t kMaxPemBytes = 64 * 1024;
constexpr std::uint32_t kSelfSignedDays = 14;  // the longest a browser takes a pinned certificate
constexpr std::uint32_t kWaiting = 256, kWaitingPerSource = 32;  // sessions without a joined client: beside the clients, and from one address
constexpr std::uint32_t kArriving = 64;  // QUIC connections above those places: a full link sees each new one before it closes one for it
constexpr std::uint64_t kStreams = 8, kStreamWindow = 8 * 1024;  // HTTP/3's own: the CONNECT request, a control stream and two of QPACK

// A list as the links take it: empty for "*", which has to stand alone.
bool checked_list(const std::vector<std::string>& given, std::string_view what, std::vector<std::string>& out, std::string& error) {
    out.clear();
    if (given.empty()) {
        error = "a web listener names " + std::string(what) + ", or * for any";
        return false;
    }
    if (given.size() == 1 && given.front() == "*") return true;
    for (const std::string& g : given)
        if (g.empty() || g == "*") {
            error = "* stands alone in the list of " + std::string(what);
            return false;
        }
    out = given;
    for (std::string& name : out)
        for (char& c : name) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return true;
}

// Whether a client can send it: a browser writes a name outside ASCII in its xn-- form.
bool plain_ascii(std::string_view name) {
    return std::all_of(name.begin(), name.end(), [](char c) { return c > ' ' && c < 0x7f; });
}

// The host as a client names it: no root dot, an IPv6 address in its short form; false for what no client can name.
bool checked_host(std::string& host) {
    if (host.ends_with('.')) host.pop_back();
    if (host.empty() || !plain_ascii(host) || host.find_first_of("/@[]*") != std::string::npos) return false;
    if (host.find(':') == std::string::npos) return true;
    platform::SocketAddress a;
    if (!platform::numeric_address(host, a)) return false;
    host = platform::format_address(a);
    host = host.substr(1, host.rfind(']') - 1);
    return true;
}

// The origin as a browser sends it, without the port its scheme implies.
bool checked_origin(std::string& origin) {
    const std::size_t at = origin.find("://");
    if (at == 0 || at == std::string::npos || at + 3 == origin.size() || origin.find_first_of("/?#@*", at + 3) != std::string::npos || !plain_ascii(origin)) return false;
    for (const std::string_view implied : {std::string_view("https:443"), std::string_view("http:80")}) {
        const std::string_view scheme = implied.substr(0, implied.find(':')), port = implied.substr(implied.find(':'));
        if (std::string_view(origin).substr(0, at) == scheme && origin.ends_with(port)) origin.resize(origin.size() - port.size());
    }
    return origin.back() != ':';
}

bool checked_options(const WebListenerOptions& o, std::vector<std::string>& hosts, std::vector<std::string>& origins, std::string& error) {
    if (!checked_list(o.hosts, "the hosts it is addressed by", hosts, error) || !checked_list(o.origins, "the origins of its pages", origins, error)) return false;
    for (std::string& h : hosts)
        if (const std::string given = h; !checked_host(h)) {
            error = "\"" + given + "\" is no host: a name or an address in ASCII (a name with other letters in its xn-- form), without a scheme, brackets, a port or a wildcard";
            return false;
        }
    for (std::string& origin : origins)
        if (const std::string given = origin; !checked_origin(origin)) {
            error = "\"" + given + "\" is no origin: a scheme, a host and its port alone in ASCII, as in https://play.example";
            return false;
        }
    return true;
}

bool load_identity(const WebListenerOptions& o, const std::string& name, jage::net::QuicIdentity& out, std::string& error) {
    if (o.certificate.empty()) {
        if (!o.certificate_key.empty()) {
            error = "a certificate key came without its certificate";
            return false;
        }
        if (jage::net::make_self_signed_identity(name, kSelfSignedDays, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), out)) return true;
        error = "cannot make a self-signed certificate";
        return false;
    }
    std::vector<std::uint8_t> chain, key;
    const platform::WipeOnExit wipe_key(key);
    if (!platform::read_key_material("--cert-key", o.certificate_key, kMaxPemBytes, key, error)) return false;
    const auto text = [](const std::vector<std::uint8_t>& bytes) { return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()); };
    if (platform::read_file(o.certificate, chain) && jage::net::load_pem_identity(text(chain), text(key), out)) return true;
    error = "the certificate " + o.certificate + " and its key are no matching PEM P-256 pair";
    return false;
}

// The QUIC server under its sessions, as one link. Both run on a thread of their own: what strangers send costs the game's thread nothing.
class WebTransportListener final : public jage::net::Link {
public:
    WebTransportListener() = default;
    WebTransportListener(const WebTransportListener&) = delete;
    WebTransportListener& operator=(const WebTransportListener&) = delete;
    ~WebTransportListener() override {
        if (!thread_.joinable) return;
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        ring();
        platform::join_thread(thread_);
    }
    bool open(const jage::net::QuicServerConfig& quic, jage::net::WebTransportServerConfig sessions, std::string& error) {
        if (!quic_.open(quic, error)) return false;
        link_.emplace(quic_, std::move(sessions));
        (void)quic_.local_address().to(bell_at_);
        platform::SocketAddress from = bell_at_;
        from.port = 0;
        if (!bell_.open(from)) return error = "cannot open the socket that wakes the WebTransport listener", false;
        if (std::ranges::all_of(bell_at_.ip, [](std::uint8_t b) { return b == 0; })) {  // every interface: ring on this machine's own
            bell_at_.ip[bell_at_.v6 ? 15 : 3] = 1;
            if (!bell_at_.v6) bell_at_.ip[0] = 127;
        }
        if (platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStackBytes, &thread_main, this, thread_)) return true;
        return error = "cannot start the WebTransport listener's thread", false;
    }
    [[nodiscard]] std::uint16_t port() const { return quic_.local_address().port; }
    void joined(const Address& peer) override { give({Command::Joined, peer, {}}); }
    void disconnected(const Address& peer) override { give({Command::Disconnected, peer, {}}); }
    [[nodiscard]] Address source(const Address& peer) const override {
        const Address machine = remote(peer);
        return machine == peer ? peer : source_of(machine);
    }
    [[nodiscard]] Address remote(const Address& peer) const override {
        std::lock_guard lock(mutex_);
        const auto it = sessions_.find(peer);
        return it == sessions_.end() ? peer : it->second.remote;
    }
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override {
        {
            std::lock_guard lock(mutex_);
            const auto it = sessions_.find(to);
            if (it == sessions_.end() || datagram.empty() || datagram.size() > it->second.max_datagram) return false;
            Session& s = it->second;
            if (std::exchange(s.round, round_) != round_) s.queued = 0;
            if (++s.queued > kSendShare) return false;
        }
        give({Command::Send, to, {datagram.begin(), datagram.end()}});
        return true;
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override { return inbox_.pop(from, out); }
    [[nodiscard]] std::uint64_t passed_over() const noexcept override { return passed_over_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool any_thread() const noexcept override { return true; }
    [[nodiscard]] Address local_address() const override { return Address::local(0, jage::net::kWebTransportPort); }
    [[nodiscard]] std::size_t max_datagram(const Address& peer) const override {
        std::lock_guard lock(mutex_);
        const auto it = sessions_.find(peer);
        return it == sessions_.end() ? jage::net::kMaxDatagram : it->second.max_datagram;
    }
private:
    static constexpr std::size_t kThreadStackBytes = std::size_t{1} << 20;
    static constexpr std::size_t kRound = 1024;      // datagrams of the sessions before the game's own have their turn
    static constexpr std::uint32_t kSendShare = 256; // datagrams the game sends one session in a round
    static constexpr int kWaitMs = 5;                // between two looks at the connections' timers

    struct Command {
        enum Kind : std::uint8_t { Send, Joined, Disconnected } kind = Send;
        Address peer;
        std::vector<std::uint8_t> datagram;
    };
    struct Session {
        Address remote;
        std::size_t max_datagram = 0;
        std::uint64_t round = 0;
        std::uint32_t queued = 0;
    };

    static void thread_main(void* self) noexcept { static_cast<WebTransportListener*>(self)->run(); }

    void ring() {
        const std::uint8_t bell = 0;
        (void)bell_.send_to(bell_at_, std::span<const std::uint8_t>(&bell, 1));
    }
    void give(Command c) {
        bool asleep = false;
        {
            std::lock_guard lock(mutex_);
            commands_.push_back(std::move(c));
            asleep = std::exchange(asleep_, false);
        }
        if (asleep) ring();
    }

    void run() {
        std::vector<Command> commands;
        std::array<std::uint8_t, jage::net::kMaxDatagram> in{};
        std::int64_t looked = 0;
        for (bool stop = false, woken = false; !stop;) {
            {
                std::lock_guard lock(mutex_);
                stop = stop_;
                commands.swap(commands_);
                ++round_;
            }
            for (const Command& c : commands) {
                if (c.kind == Command::Send) (void)link_->send(c.peer, c.datagram);
                else if (c.kind == Command::Joined) link_->joined(c.peer);
                else link_->disconnected(c.peer);
            }
            commands.clear();
            Address from;
            for (std::size_t k = 0; k < kRound; ++k) {
                const std::ptrdiff_t n = link_->receive(from, in);
                if (n <= 0) break;
                take(from, std::span<const std::uint8_t>(in).first(static_cast<std::size_t>(n)));
            }
            if (const std::int64_t now = platform::monotonic_ns(); now - looked >= kWaitMs * std::int64_t{1'000'000}) {
                looked = now;
                look();
                passed_over_.store(quic_.stats().passed_over, std::memory_order_relaxed);
            }
            {
                std::lock_guard lock(mutex_);
                if (stop || stop_ || !commands_.empty()) continue;
                asleep_ = !woken;
            }
            woken = quic_.wait(woken ? 0 : kWaitMs);  // what a datagram set off goes out in the round after it
            std::lock_guard lock(mutex_);
            asleep_ = false;
        }
    }

    void take(const Address& from, std::span<const std::uint8_t> datagram) {
        {
            std::lock_guard lock(mutex_);
            if (const auto [it, fresh] = sessions_.try_emplace(from); fresh) it->second = {link_->remote(from), link_->max_datagram(from), 0, 0};
        }
        (void)inbox_.push(from.local_id(), from, datagram);
    }

    // What the game may ask of a session: gone with it, its largest datagram as the path is now.
    void look() {
        std::lock_guard lock(mutex_);
        std::erase_if(sessions_, [&](auto& s) {
            const std::size_t payload = link_->max_datagram_payload(s.first);
            if (payload != 0) s.second.max_datagram = payload;
            return link_->remote(s.first) == s.first;
        });
    }

    jage::net::QuicServer quic_;
    std::optional<jage::net::WebTransportServerLink> link_;
    platform::UdpSocket bell_;  // a datagram of one byte to our own port ends the thread's wait
    platform::SocketAddress bell_at_;
    platform::ThreadHandle thread_;
    Inbox inbox_;
    std::atomic<std::uint64_t> passed_over_{0};
    mutable std::mutex mutex_;  // guards what follows
    std::vector<Command> commands_;
    std::unordered_map<Address, Session, jage::net::AddressHash> sessions_;
    std::uint64_t round_ = 0;
    bool stop_ = false, asleep_ = false;
};

}  // namespace

bool listen_websocket(const Address& bind, const WebListenerOptions& options, WebListener& out, std::string& error) {
    jage::net::WebSocketServerOptions o;
    if (!checked_options(options, o.allowed_hosts, o.allowed_origins, error)) return false;
    if (bind.kind != Address::Kind::IPv4) {
        error = "a WebSocket listener binds an IPv4 address";
        return false;
    }
    for (const std::string& proxy : options.proxies) {
        platform::SocketAddress a;
        if (!platform::numeric_address(proxy, a)) {
            error = "\"" + proxy + "\" is no proxy: its numeric address, without a port";
            return false;
        }
        o.proxies.push_back(Address::from(a));
    }
    o.max_sessions = options.max_clients + kWaiting;
    o.max_waiting_per_source = kWaitingPerSource;
    o.join_timeout_ms = options.join_timeout_ms;
    std::string ip = to_string(bind);
    ip.resize(ip.rfind(':'));
    auto link = std::make_unique<jage::net::WebSocketServerLink>();
    if (!link->listen(ip, bind.port, o)) {
        error = "cannot listen for WebSocket on " + to_string(bind);
        return false;
    }
    out.port = link->port();
    out.certificate_sha256.clear();
    out.link = std::move(link);
    return true;
}

bool listen_webtransport(const Address& bind, const WebListenerOptions& options, WebListener& out, std::string& error) {
    jage::net::QuicServerConfig quic;
    jage::net::WebTransportServerConfig sessions;
    const platform::WipeOnExit wipe_key(quic.identity.private_key.data(), quic.identity.private_key.size());
    if (!checked_options(options, sessions.allowed_hosts, sessions.allowed_origins, error)) return false;
    if (!load_identity(options, sessions.allowed_hosts.empty() ? "localhost" : sessions.allowed_hosts.front(), quic.identity, error)) return false;
    quic.bind = bind;
    quic.server_names = sessions.allowed_hosts;
    quic.max_connections = options.max_clients + kWaiting + kArriving;
    quic.max_streams = kStreams;
    quic.stream_window = kStreamWindow;
    sessions.max_connections = sessions.max_sessions = options.max_clients + kWaiting;
    sessions.max_waiting_per_source = kWaitingPerSource;
    sessions.max_streams_per_session = 0;
    sessions.join_timeout_ns = std::int64_t{options.join_timeout_ms} * 1'000'000;
    auto link = std::make_unique<WebTransportListener>();
    if (!link->open(quic, std::move(sessions), error)) return false;
    out.port = link->port();
    out.certificate_sha256.clear();
    for (const std::uint8_t b : quic.identity.leaf_sha256()) {
        constexpr std::string_view digits = "0123456789abcdef";
        out.certificate_sha256 += digits[b >> 4];
        out.certificate_sha256 += digits[b & 15];
    }
    out.link = std::move(link);
    return true;
}

}  // namespace jage::net
