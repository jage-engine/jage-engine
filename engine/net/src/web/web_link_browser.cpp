#include <emscripten/emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "datagram_ring.hpp"
#include "jage/net/web_link.hpp"
#include "jage/net/websocket.hpp"

// The engine's main thread never returns to its event loop, so one worker of its own holds the browser's network objects (library_webnet.js).
extern "C" {
void jage_webnet_open(int id, int webtransport, const char* url, const char* protocol, const std::uint8_t* pins, int count, int timeout_ms, std::uint8_t* buffer, int size, int datagram);
int jage_webnet_send(int id, const std::uint8_t* data, int size);
void jage_webnet_close(int id);
}

namespace jage::net {
namespace {

using jage::net::Address;

constexpr std::size_t kIncoming = 512, kOutgoing = 256;  // datagrams between two frames of the game, both ways

struct Session {
    int id = 0;
    WebEndpoint endpoint;
    int timeout_ms = 0;
    std::mutex mutex;  // everything below
    WebLink::State state = WebLink::State::Opening;
    DatagramRing in{kIncoming}, out{kOutgoing};
    bool flushing = false;  // the network thread was asked to send
    std::size_t max_datagram = jage::net::kMinDatagram;
    std::string failure;
};
using Shared = std::shared_ptr<Session>;

// The network thread's own: its sessions by id, and the buffer events leave their bytes or their text in.
std::unordered_map<int, Shared>& sessions() {
    static auto* s = new std::unordered_map<int, Shared>();
    return *s;
}
std::array<std::uint8_t, 2048> g_buffer{};

Shared find(int id) {
    const auto it = sessions().find(id);
    return it == sessions().end() ? nullptr : it->second;
}

void* network_main(void*) {
    emscripten_set_thread_name(pthread_self(), "jage.webnet");
    emscripten_exit_with_live_runtime();
}

// Hands `fn` its own hold of the session on the network thread; calls arrive in the order they were made.
bool post(void (*fn)(void*), const Shared& session) {
    static std::mutex mutex;
    static pthread_t thread{};
    static bool started = false;
    {
        const std::lock_guard lock(mutex);
        if (!started) {
            started = ::pthread_create(&thread, nullptr, &network_main, nullptr) == 0;
            if (!started) return false;
            (void)::pthread_detach(thread);
        }
    }
    auto* held = new Shared(session);
    if (emscripten_proxy_async(emscripten_proxy_get_system_queue(), thread, fn, held) != 0) return true;
    delete held;
    return false;
}

Shared take(void* held) {
    const std::unique_ptr<Shared> s(static_cast<Shared*>(held));
    return *s;
}

void open_here(void* held) {
    const Shared s = take(held);
    sessions()[s->id] = s;
    const std::string url = s->endpoint.url();
    const std::string protocol(jage::net::kWebSocketSubprotocol);
    static_assert(sizeof(jage::net::Mac) == 32);
    const auto* pins = s->endpoint.certificate_hashes.empty() ? nullptr : s->endpoint.certificate_hashes.front().data();
    jage_webnet_open(s->id, s->endpoint.webtransport ? 1 : 0, url.c_str(), protocol.c_str(), pins, static_cast<int>(s->endpoint.certificate_hashes.size()), s->timeout_ms, g_buffer.data(),
                     static_cast<int>(g_buffer.size()), static_cast<int>(jage::net::kMaxDatagram));
}

void flush(Session& s) {
    std::array<std::uint8_t, jage::net::kMaxDatagram> bytes;
    for (;;) {
        std::size_t n = 0;
        {
            const std::lock_guard lock(s.mutex);
            n = s.out.pop(bytes);
            if (n == 0) {
                s.flushing = false;
                return;
            }
        }
        (void)jage_webnet_send(s.id, bytes.data(), static_cast<int>(n));
    }
}
void flush_here(void* held) { flush(*take(held)); }

void close_here(void* held) {
    const Shared s = take(held);
    flush(*s);
    jage_webnet_close(s->id);
    sessions().erase(s->id);
}

class BrowserWebLink final : public WebLink {
public:
    explicit BrowserWebLink(Shared session) : session_(std::move(session)) {}
    ~BrowserWebLink() override { (void)post(&close_here, session_); }

    [[nodiscard]] State state() const override {
        const std::lock_guard lock(session_->mutex);
        return session_->state;
    }
    [[nodiscard]] std::string failure() const override {
        const std::lock_guard lock(session_->mutex);
        return session_->failure;
    }
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override {
        if (!(to == session_->endpoint.server_address())) return false;
        {
            const std::lock_guard lock(session_->mutex);
            if (session_->state != State::Open || !session_->out.push(datagram)) return false;
            if (std::exchange(session_->flushing, true)) return true;
        }
        if (post(&flush_here, session_)) return true;
        const std::lock_guard lock(session_->mutex);
        session_->flushing = false;
        return false;
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        const std::lock_guard lock(session_->mutex);
        const std::size_t n = session_->in.pop(out);
        if (n == 0) return session_->state == State::Closed ? -1 : 0;
        from = session_->endpoint.server_address();
        return static_cast<std::ptrdiff_t>(n);
    }
    [[nodiscard]] Address local_address() const override {
        const Address server = session_->endpoint.server_address();
        return Address::local(1 - server.local_id(), server.port);
    }
    [[nodiscard]] bool closed() const noexcept override {
        const std::lock_guard lock(session_->mutex);
        return session_->state == State::Closed && session_->in.empty();
    }
    [[nodiscard]] std::size_t max_datagram(const Address&) const override {
        const std::lock_guard lock(session_->mutex);
        return session_->max_datagram;
    }
    [[nodiscard]] jage::platform::SendFailure send_failure() const override {
        jage::platform::SendFailure f;
        const std::lock_guard lock(session_->mutex);
        if (session_->failure.empty()) return f;
        f.kind = jage::platform::SendFailureKind::Other;
        f.text = session_->failure;
        return f;
    }

private:
    Shared session_;
};

}  // namespace

std::unique_ptr<WebLink> open_web_link(const WebEndpoint& endpoint, int timeout_ms, std::string& error) {
    static std::atomic<int> next{1};
    auto s = std::make_shared<Session>();
    s->id = next.fetch_add(1);
    s->endpoint = endpoint;
    s->timeout_ms = timeout_ms;
    if (!post(&open_here, s)) {
        error = "cannot start the page's network thread";
        return nullptr;
    }
    return std::make_unique<BrowserWebLink>(std::move(s));
}

}  // namespace jage::net

// library_webnet.js calls these on the network thread.
extern "C" {
EMSCRIPTEN_KEEPALIVE void jage_webnet_opened(int id, int max_datagram) {
    const jage::net::Shared s = jage::net::find(id);
    if (s == nullptr) return;
    const std::lock_guard lock(s->mutex);
    s->state = jage::net::WebLink::State::Open;
    // a browser may name a size below what the path carries, and the transport sends no less than kMinDatagram
    s->max_datagram = std::clamp(static_cast<std::size_t>(std::max(max_datagram, 0)), jage::net::kMinDatagram, jage::net::kMaxDatagram);
}
EMSCRIPTEN_KEEPALIVE void jage_webnet_received(int id, int size) {
    const jage::net::Shared s = jage::net::find(id);
    if (s == nullptr) return;
    const std::lock_guard lock(s->mutex);
    (void)s->in.push({jage::net::g_buffer.data(), static_cast<std::size_t>(size)});
}
EMSCRIPTEN_KEEPALIVE void jage_webnet_closed(int id, int failed) {
    const jage::net::Shared s = jage::net::find(id);
    if (s == nullptr) return;
    const std::lock_guard lock(s->mutex);
    s->state = jage::net::WebLink::State::Closed;
    if (failed != 0) s->failure = reinterpret_cast<const char*>(jage::net::g_buffer.data());
}
}
