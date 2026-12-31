#include <atomic>
#include <utility>

#include "jage/net/web_link.hpp"
#include "jage/net/quic.hpp"
#include "jage/net/websocket.hpp"
#include "jage/net/webtransport.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

// The engine's own web links behind the endpoint a page uses: name resolution and the WebSocket upgrade block, so a thread runs them.
namespace jage::net {
namespace {

using jage::net::Address;
namespace platform = jage::platform;

constexpr std::size_t kOpenStackBytes = std::size_t{1} << 20;

// What the opening thread and the link share: a link that goes first leaves the thread its half.
struct Opening {
    WebEndpoint endpoint;
    int timeout_ms = 0;
    jage::net::WebSocketClientLink websocket;
    Address server;  // WebTransport: the resolved address
    std::atomic<bool> done{false};
    bool ok = false;
};

void open_main(void* arg) noexcept {
    const std::unique_ptr<std::shared_ptr<Opening>> held(static_cast<std::shared_ptr<Opening>*>(arg));
    Opening& o = **held;
    platform::set_current_thread_name("jage.web.open");
    if (o.endpoint.webtransport) {
        const bool v6 = o.endpoint.host.find(':') != std::string::npos;
        o.ok = parse_address((v6 ? "[" + o.endpoint.host + "]" : o.endpoint.host) + ":" + std::to_string(o.endpoint.port), o.server);
    } else {
        o.ok = o.websocket.connect(o.endpoint.url(), {}, o.timeout_ms);
    }
    o.done.store(true, std::memory_order_release);
}

class NativeWebLink final : public WebLink {
public:
    explicit NativeWebLink(std::shared_ptr<Opening> opening) : opening_(std::move(opening)) {}

    [[nodiscard]] State state() const override {
        if (failed_ || ended_) return State::Closed;
        if (!opened_) return State::Opening;
        if (!opening_->endpoint.webtransport) return opening_->websocket.connected() ? State::Open : State::Closed;
        switch (webtransport_->state()) {
            case jage::net::WebTransportState::Connecting: return State::Opening;
            case jage::net::WebTransportState::Open: return State::Open;
            case jage::net::WebTransportState::Closed:
            case jage::net::WebTransportState::Failed: break;
        }
        return State::Closed;
    }
    [[nodiscard]] std::string failure() const override {
        if (failed_) return failure_;
        if (webtransport_ == nullptr) return {};
        const int status = webtransport_->status();
        if (status >= 300) return "the server answered " + std::to_string(status) + " to " + opening_->endpoint.url();
        return webtransport_->state() == jage::net::WebTransportState::Failed ? "the WebTransport session with " + opening_->endpoint.url() + " failed: " + webtransport_->close_message() : failure_;
    }

    bool send(const Address& to, std::span<const std::uint8_t> datagram) override {
        advance();
        return state() == State::Open && base()->send(to, datagram);
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        advance();
        if (failed_) return -1;
        if (!opened_) return 0;
        const std::ptrdiff_t n = base()->receive(from, out);
        if (n < 0 && base()->closed()) ended_ = true;
        return n;
    }
    [[nodiscard]] Address local_address() const override {
        return opening_->endpoint.webtransport ? Address::local(1, jage::net::kWebTransportPort) : Address::local(0, jage::net::kWebSocketPortMarker);
    }
    [[nodiscard]] bool closed() const noexcept override { return failed_ || ended_; }
    // the sockets of a WebSocket have a thread of their own; QUIC runs on the thread that updates the client
    [[nodiscard]] bool any_thread() const noexcept override { return !opening_->endpoint.webtransport; }
    [[nodiscard]] std::size_t max_datagram(const Address& peer) const override { return opened_ ? base()->max_datagram(peer) : jage::net::kMinDatagram; }
    [[nodiscard]] platform::SendFailure send_failure() const override {
        platform::SendFailure f;
        if (const std::string why = failure(); !why.empty()) {
            f.kind = platform::SendFailureKind::Other;
            f.text = why;
        }
        return f;
    }

private:
    [[nodiscard]] jage::net::Link* base() const { return webtransport_ != nullptr ? static_cast<jage::net::Link*>(webtransport_.get()) : &opening_->websocket; }
    void fail(std::string why) {
        failure_ = std::move(why);
        failed_ = true;
    }
    // Takes over what the opening thread finished; QUIC runs on the caller's thread from there.
    void advance() {
        if (opened_ || failed_ || !opening_->done.load(std::memory_order_acquire)) return;
        const WebEndpoint& e = opening_->endpoint;
        if (!opening_->ok) return fail(e.webtransport ? "no address for " + e.host : "no WebSocket session with " + e.url() + " (the log names the refusal)");
        if (e.webtransport) {
            jage::net::QuicClientConfig qc;
            qc.server_name = e.host;
            qc.certificate_hashes = e.certificate_hashes;
            qc.handshake_timeout_ns = std::int64_t{opening_->timeout_ms} * 1'000'000;
            std::string error;
            quic_ = quic_connect(opening_->server, qc, platform::monotonic_ns(), error);
            if (quic_ == nullptr) return fail(error);
            jage::net::WebTransportClientConfig wc;
            wc.authority = e.url().substr(8);
            wc.authority.resize(wc.authority.find('/'));
            wc.path = e.path;
            wc.handshake_timeout_ns = qc.handshake_timeout_ns;
            webtransport_ = std::make_unique<jage::net::WebTransportClientLink>(*quic_, wc);
        }
        opened_ = true;
    }

    std::shared_ptr<Opening> opening_;
    std::unique_ptr<jage::net::QuicConnection> quic_;
    std::unique_ptr<jage::net::WebTransportClientLink> webtransport_;
    std::atomic<bool> opened_{false}, failed_{false}, ended_{false};
    std::string failure_;  // written once, before failed_
};

}  // namespace

std::unique_ptr<WebLink> open_web_link(const WebEndpoint& endpoint, int timeout_ms, std::string& error) {
    if (endpoint.webtransport && endpoint.certificate_hashes.empty()) {
        error = "outside a browser a WebTransport server is trusted by its certificate's hash alone: add #sha-256=<64 hex digits>, or join over UDP";
        return nullptr;
    }
    auto opening = std::make_shared<Opening>();
    opening->endpoint = endpoint;
    opening->timeout_ms = timeout_ms;
    auto held = std::make_unique<std::shared_ptr<Opening>>(opening);
    platform::ThreadHandle thread;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, kOpenStackBytes, &open_main, held.get(), thread)) {
        error = "cannot start the thread that opens the web session";
        return nullptr;
    }
    (void)held.release();
    platform::detach_thread(thread);
    return std::make_unique<NativeWebLink>(std::move(opening));
}

}  // namespace jage::net
