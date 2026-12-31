// TLS on macOS through Network.framework: blocking nw_connection streams, a PKCS#12 listener.
#include "jage/platform/tls.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#import <Network/Network.h>
#import <Security/Security.h>

#include "jage/core/sha256.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

// Never-destroyed id table: blocks capture only plain ids and look up state under a mutex (manual 04, "Objective-C blocks").
template <typename T>
class IdRegistry {
public:
    std::uint64_t add(std::shared_ptr<T> value) {
        const std::lock_guard<std::mutex> lock(m_);
        const std::uint64_t id = ++next_;
        entries_.emplace(id, std::move(value));
        return id;
    }
    std::shared_ptr<T> find(std::uint64_t id) const {
        const std::lock_guard<std::mutex> lock(m_);
        const auto it = entries_.find(id);
        return it != entries_.end() ? it->second : nullptr;
    }
    std::shared_ptr<T> take(std::uint64_t id) {
        const std::lock_guard<std::mutex> lock(m_);
        const auto it = entries_.find(id);
        if (it == entries_.end()) return nullptr;
        std::shared_ptr<T> out = std::move(it->second);
        entries_.erase(it);
        return out;
    }
    void remove(std::uint64_t id) {
        if (id == 0) return;
        const std::lock_guard<std::mutex> lock(m_);
        entries_.erase(id);
    }
private:
    mutable std::mutex m_;
    std::uint64_t next_ = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<T>> entries_;
};

// State shared between a connection's handler block and the stream that owns it.
struct Shared {
    std::mutex m;
    std::condition_variable cv;
    nw_connection_state_t state = nw_connection_state_invalid;
};

struct Drained {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    bool more = false;
};

struct Sent {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    bool ok = false;
};

struct Received {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    std::vector<std::uint8_t> bytes;
    bool final = false, failed = false;
};

bool wait_state(Shared& s, int timeout_ms, bool want_ready) {
    std::unique_lock<std::mutex> lock(s.m);
    s.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return s.state == nw_connection_state_ready || s.state == nw_connection_state_failed || s.state == nw_connection_state_cancelled; });
    return want_ready ? s.state == nw_connection_state_ready : s.state == nw_connection_state_cancelled;
}

void set_tls_floor(nw_protocol_options_t tls) {
    sec_protocol_options_t so = nw_tls_copy_sec_protocol_options(tls);
    sec_protocol_options_set_min_tls_protocol_version(so, tls_protocol_version_TLSv12);
}

std::string leaf_sha256(sec_protocol_metadata_t metadata) {
    std::string hash;
    bool first = true;
    std::string* const hash_ptr = &hash;
    bool* const first_ptr = &first;
    sec_protocol_metadata_access_peer_certificate_chain(metadata, ^(sec_certificate_t certificate) {
        if (!*first_ptr) return;
        *first_ptr = false;
        SecCertificateRef ref = sec_certificate_copy_ref(certificate);
        CFDataRef der = SecCertificateCopyData(ref);
        *hash_ptr = core::sha256(std::span<const std::uint8_t>(CFDataGetBytePtr(der), static_cast<std::size_t>(CFDataGetLength(der)))).hex();
        CFRelease(der);
        CFRelease(ref);
    });
    return hash;
}

// Listener state shared with the blocks the framework keeps.
struct Core {
    nw_listener_t listener = nullptr;
    dispatch_queue_t queue = nullptr;
    std::mutex m;
    std::condition_variable cv;
    struct Pending { nw_connection_t connection; std::shared_ptr<Shared> shared; std::uint64_t shared_id = 0; std::chrono::steady_clock::time_point started; };
    std::deque<Pending> pending;  // started, handshake not finished
    std::deque<Pending> ready;
    nw_listener_state_t state = nw_listener_state_invalid;
    std::uint16_t port = 0;
    sec_identity_t identity = nullptr;
    std::atomic<int> handshake_timeout_ms{10000};
    std::uint64_t dropped_since_note = 0;  // connections dropped since the last warning, under m
    std::int64_t last_note_ns = 0;
    // One warning per 10 s at most, with the count since the last one, so a flood shows without flooding the log; called under m.
    void note_dropped(const char* why) {
        ++dropped_since_note;
        const std::int64_t now = monotonic_ns();
        if (last_note_ns != 0 && now - last_note_ns < 10'000'000'000) return;
        last_note_ns = now;
        core::emit(core::Severity::Warning, "platform", std::string("TLS listener: ") + std::to_string(dropped_since_note) + " connection(s) dropped (" + why + ")");
        dropped_since_note = 0;
    }
};

IdRegistry<Shared>& shared_registry() { static auto* r = new IdRegistry<Shared>(); return *r; }
IdRegistry<Core>& core_registry() { static auto* r = new IdRegistry<Core>(); return *r; }
IdRegistry<std::string>& verify_registry() { static auto* r = new IdRegistry<std::string>(); return *r; }
IdRegistry<Drained>& drain_registry() { static auto* r = new IdRegistry<Drained>(); return *r; }
IdRegistry<Sent>& send_registry() { static auto* r = new IdRegistry<Sent>(); return *r; }
IdRegistry<Received>& recv_registry() { static auto* r = new IdRegistry<Received>(); return *r; }

}  // namespace

struct TlsStream::Impl {
    nw_connection_t connection = nullptr;
    dispatch_queue_t queue = nullptr;
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    std::uint64_t shared_id = 0;
    std::uint64_t verify_id = 0;
    int timeout_ms = 10000;
    bool eof = false;  // the reader's alone
    std::atomic<bool> sent_last{false};  // the last call was a send the peer may not have read yet; reader and writer thread both set it
    ~Impl() {
        shared_registry().remove(shared_id);
        verify_registry().remove(verify_id);
    }
};

namespace {
// a timed-out send or receive ends the connection but keeps the stream: the other thread may still be in a call, the owner's close frees it
void cancel_io(TlsStream::Impl& impl) noexcept { nw_connection_cancel(impl.connection); }
}  // namespace

bool tls_available() noexcept { return true; }
bool tls_listener_available() noexcept { return true; }
TlsMissing tls_missing() { return {}; }
std::string tls_library() { return {}; }
bool tls_session_stores_user_keys() noexcept { return true; }

TlsStream::TlsStream() noexcept = default;
TlsStream::~TlsStream() { close(); }
TlsStream::TlsStream(TlsStream&& other) noexcept : impl_(std::move(other.impl_)) {}
TlsStream& TlsStream::operator=(TlsStream&& other) noexcept {
    if (this != &other) { close(); impl_ = std::move(other.impl_); }
    return *this;
}

bool TlsStream::open() const noexcept {
    if (!impl_ || impl_->connection == nullptr) return false;
    std::lock_guard<std::mutex> lock(impl_->shared->m);
    return impl_->shared->state == nw_connection_state_ready;
}

void TlsStream::set_timeout(int ms) { if (impl_) impl_->timeout_ms = ms; }

void TlsStream::close() noexcept {
    if (!impl_) return;
    if (impl_->connection != nullptr) {
        if (impl_->sent_last.load(std::memory_order_relaxed) && open()) {
            // a cancel right after our last send dropped its final TLS record: wait until the peer has read and closed
            const dispatch_time_t until = dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(impl_->timeout_ms) * 1000000);
            bool more = true;
            while (more) {
                auto d = std::make_shared<Drained>();
                const std::uint64_t drain_id = drain_registry().add(d);
                nw_connection_receive(impl_->connection, 1, 65536, ^(dispatch_data_t, nw_content_context_t context, bool is_complete, nw_error_t error) {
                    if (const auto live = drain_registry().take(drain_id)) {
                        live->more = error == nullptr && !(is_complete && (context == nullptr || nw_content_context_get_is_final(context)));
                        dispatch_semaphore_signal(live->done);
                    }
                });
                more = dispatch_semaphore_wait(d->done, until) == 0 && d->more;
                drain_registry().remove(drain_id);
            }
        }
        nw_connection_cancel(impl_->connection);
        (void)wait_state(*impl_->shared, 2000, false);
        impl_->connection = nullptr;
    }
    impl_.reset();
}

bool TlsStream::connect(std::string_view host, std::uint16_t port, const TlsClientOptions& options, int timeout_ms) {
    close();
    auto impl = std::make_unique<Impl>();
    impl->queue = dispatch_queue_create("jage.tls.client", DISPATCH_QUEUE_SERIAL);
    impl->timeout_ms = timeout_ms;
    nw_endpoint_t endpoint = nw_endpoint_create_host(std::string(host).c_str(), std::to_string(port).c_str());
    const bool has_pin = !options.pinned_sha256.empty();
    if (has_pin) impl->verify_id = verify_registry().add(std::make_shared<std::string>(options.pinned_sha256));
    const std::uint64_t verify_id = impl->verify_id;
    const bool verify = options.verify;
    dispatch_queue_t queue = impl->queue;
    nw_parameters_t parameters = nw_parameters_create_secure_tcp(^(nw_protocol_options_t tls) {
        set_tls_floor(tls);
        if (has_pin || !verify) {
            sec_protocol_options_t so = nw_tls_copy_sec_protocol_options(tls);
            sec_protocol_options_set_verify_block(so, ^(sec_protocol_metadata_t metadata, sec_trust_t, sec_protocol_verify_complete_t complete) {
                if (!verify) { complete(true); return; }
                const auto pin = verify_registry().find(verify_id);
                complete(pin != nullptr && leaf_sha256(metadata) == *pin);
            }, queue);
        }
    }, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    impl->connection = nw_connection_create(endpoint, parameters);
    if (impl->connection == nullptr) return false;
    nw_connection_set_queue(impl->connection, impl->queue);
    impl->shared_id = shared_registry().add(impl->shared);
    const std::uint64_t shared_id = impl->shared_id;
    nw_connection_set_state_changed_handler(impl->connection, ^(nw_connection_state_t state, nw_error_t error) {
        const auto live = shared_registry().find(shared_id);
        if (!live) return;
        std::lock_guard<std::mutex> lock(live->m);
        // a refused certificate or unreachable host leaves the connection waiting: a failure here
        live->state = state == nw_connection_state_waiting && error != nullptr ? nw_connection_state_failed : state;
        live->cv.notify_all();
    });
    nw_connection_start(impl->connection);
    impl_ = std::move(impl);
    if (!wait_state(*impl_->shared, timeout_ms, true)) { close(); return false; }
    return true;
}

bool TlsStream::send_all(std::span<const std::uint8_t> data) {
    if (!impl_ || impl_->connection == nullptr) return false;
    std::size_t sent = 0;
    while (sent < data.size()) {
        const std::size_t n = std::min<std::size_t>(data.size() - sent, std::size_t{1} << 20);
        dispatch_data_t chunk = dispatch_data_create(data.data() + sent, n, impl_->queue, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        auto result = std::make_shared<Sent>();
        const std::uint64_t send_id = send_registry().add(result);
        nw_connection_send(impl_->connection, chunk, NW_CONNECTION_DEFAULT_STREAM_CONTEXT, true, ^(nw_error_t error) {
            if (const auto live = send_registry().take(send_id)) {
                live->ok = error == nullptr;
                dispatch_semaphore_signal(live->done);
            }
        });
        const bool ok_wait = dispatch_semaphore_wait(result->done, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(impl_->timeout_ms) * 1000000)) == 0;
        send_registry().remove(send_id);
        if (!ok_wait) { cancel_io(*impl_); return false; }
        if (!result->ok) return false;
        sent += n;
    }
    impl_->sent_last.store(true, std::memory_order_relaxed);
    return true;
}

std::ptrdiff_t TlsStream::recv_some(std::span<std::uint8_t> out) {
    if (!impl_ || impl_->connection == nullptr || out.empty()) return -1;
    if (impl_->eof) return 0;
    impl_->sent_last.store(false, std::memory_order_relaxed);
    const std::uint32_t max = static_cast<std::uint32_t>(std::min<std::size_t>(out.size(), std::size_t{1} << 20));
    for (;;) {
        auto got = std::make_shared<Received>();
        const std::uint64_t recv_id = recv_registry().add(got);
        nw_connection_receive(impl_->connection, 1, max, ^(dispatch_data_t content, nw_content_context_t context, bool is_complete, nw_error_t error) {
            const auto live = recv_registry().take(recv_id);
            if (!live) return;
            if (content != nullptr) {
                std::vector<std::uint8_t>* const bytes_ptr = &live->bytes;
                dispatch_data_apply(content, ^bool(dispatch_data_t, size_t, const void* buffer, size_t size) {
                    bytes_ptr->insert(bytes_ptr->end(), static_cast<const std::uint8_t*>(buffer), static_cast<const std::uint8_t*>(buffer) + size);
                    return true;
                });
            }
            // a complete message is the end of the stream only in the final context (Apple's netcat sample)
            live->final = is_complete && (context == nullptr || nw_content_context_get_is_final(context));
            live->failed = error != nullptr;
            dispatch_semaphore_signal(live->done);
        });
        const bool ok_wait = dispatch_semaphore_wait(got->done, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(impl_->timeout_ms) * 1000000)) == 0;
        recv_registry().remove(recv_id);
        if (!ok_wait) { cancel_io(*impl_); return -1; }
        if (!got->bytes.empty()) {
            std::copy(got->bytes.begin(), got->bytes.end(), out.begin());
            if (got->final) impl_->eof = true;
            return static_cast<std::ptrdiff_t>(got->bytes.size());
        }
        if (got->failed) return -1;
        if (got->final) break;
    }
    impl_->eof = true;
    return 0;
}

struct TlsListener::Impl {
    std::shared_ptr<Core> core = std::make_shared<Core>();
    std::uint64_t core_id = 0;
    ~Impl() { core_registry().remove(core_id); }
};

TlsListener::TlsListener() noexcept = default;
TlsListener::~TlsListener() { close(); }
std::uint16_t TlsListener::port() const noexcept { return impl_ ? impl_->core->port : 0; }

void TlsListener::close() noexcept {
    if (!impl_) return;
    core_registry().remove(impl_->core_id);
    impl_->core_id = 0;
    Core& c = *impl_->core;
    if (c.listener != nullptr) nw_listener_cancel(c.listener);
    {
        std::lock_guard<std::mutex> lock(c.m);
        for (auto& p : c.pending) { nw_connection_cancel(p.connection); shared_registry().remove(p.shared_id); }
        for (auto& p : c.ready) { nw_connection_cancel(p.connection); shared_registry().remove(p.shared_id); }
        c.pending.clear();
        c.ready.clear();
        if (c.dropped_since_note > 0) {
            core::emit(core::Severity::Warning, "platform", std::string("TLS listener: ") + std::to_string(c.dropped_since_note) + " connection(s) dropped since the last warning");
            c.dropped_since_note = 0;
        }
    }
    impl_.reset();
}

bool TlsListener::listen(std::string_view bind_address, std::uint16_t port, std::span<const std::uint8_t> pkcs12, std::string_view password, std::string& error) {
    close();
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, pkcs12.data(), static_cast<CFIndex>(pkcs12.size()));
    CFStringRef pass = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(password.data()), static_cast<CFIndex>(password.size()), kCFStringEncodingUTF8, false);
    const void* keys[] = {kSecImportExportPassphrase, kSecImportToMemoryOnly};
    const void* values[] = {pass, kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef items = nullptr;
    const OSStatus status = SecPKCS12Import(data, options, &items);
    CFRelease(options);
    CFRelease(pass);
    CFRelease(data);
    if (status != errSecSuccess || items == nullptr || CFArrayGetCount(items) == 0) {
        error = status == errSecAuthFailed ? "the TLS bundle's password is wrong or the file is damaged" : "cannot read the PKCS#12 TLS bundle (OSStatus " + std::to_string(status) + ")";
        if (items != nullptr) CFRelease(items);
        return false;
    }
    SecIdentityRef identity = reinterpret_cast<SecIdentityRef>(const_cast<void*>(CFDictionaryGetValue(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(items, 0)), kSecImportItemIdentity)));
    if (identity == nullptr) { error = "the PKCS#12 bundle holds no certificate with a private key"; CFRelease(items); return false; }
    auto impl = std::make_unique<Impl>();
    std::shared_ptr<Core> core = impl->core;
    core->identity = sec_identity_create(identity);
    core->handshake_timeout_ms.store(handshake_timeout_ms_);
    CFRelease(items);
    core->queue = dispatch_queue_create("jage.tls.listener", DISPATCH_QUEUE_SERIAL);
    sec_identity_t const local_identity = core->identity;
    nw_parameters_t parameters = nw_parameters_create_secure_tcp(^(nw_protocol_options_t tls) {
        set_tls_floor(tls);
        sec_protocol_options_set_local_identity(nw_tls_copy_sec_protocol_options(tls), local_identity);
    }, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    const std::string bind(bind_address);
    if (!bind.empty() && bind != "0.0.0.0") {
        sockaddr_in addr{};
        addr.sin_len = sizeof addr;
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (inet_pton(AF_INET, bind.c_str(), &addr.sin_addr) != 1) { error = "cannot bind to " + bind; return false; }
        nw_parameters_set_local_endpoint(parameters, nw_endpoint_create_address(reinterpret_cast<const sockaddr*>(&addr)));
        core->listener = nw_listener_create(parameters);
    } else {
        core->listener = nw_listener_create_with_port(std::to_string(port).c_str(), parameters);
    }
    if (core->listener == nullptr) { error = "cannot create the TLS listener"; return false; }
    nw_listener_set_queue(core->listener, core->queue);
    impl->core_id = core_registry().add(core);
    const std::uint64_t core_id = impl->core_id;
    nw_listener_set_state_changed_handler(core->listener, ^(nw_listener_state_t state, nw_error_t) {
        const auto live = core_registry().find(core_id);
        if (!live) return;
        std::lock_guard<std::mutex> lock(live->m);
        live->state = state;
        if (state == nw_listener_state_ready) live->port = nw_listener_get_port(live->listener);
        live->cv.notify_all();
    });
    nw_listener_set_new_connection_handler(core->listener, ^(nw_connection_t connection) {
        const auto live = core_registry().find(core_id);
        if (!live) { nw_connection_cancel(connection); return; }
        auto shared = std::make_shared<Shared>();
        const std::uint64_t shared_id = shared_registry().add(shared);
        nw_connection_set_queue(connection, live->queue);
        nw_connection_set_state_changed_handler(connection, ^(nw_connection_state_t state, nw_error_t) {
            const auto live_shared = shared_registry().find(shared_id);
            if (live_shared) {
                std::lock_guard<std::mutex> lock(live_shared->m);
                live_shared->state = state;
                live_shared->cv.notify_all();
            }
            const auto live_core = core_registry().find(core_id);
            if (!live_core) return;
            bool drop_shared = false;
            {
                std::lock_guard<std::mutex> lock(live_core->m);
                for (auto it = live_core->pending.begin(); it != live_core->pending.end(); ++it) {
                    if (it->shared_id != shared_id) continue;
                    if (state == nw_connection_state_ready) {
                        // finished streams wait for accept up to the same cap; the oldest goes first
                        if (static_cast<int>(live_core->ready.size()) >= kTlsMaxPendingHandshakes) {
                            nw_connection_cancel(live_core->ready.front().connection);
                            shared_registry().remove(live_core->ready.front().shared_id);
                            live_core->ready.pop_front();
                            live_core->note_dropped("too many finished handshakes not yet accepted");
                        }
                        live_core->ready.push_back(*it);
                    }
                    if (state == nw_connection_state_failed) nw_connection_cancel(it->connection);  // only a cancel releases a failed handshake
                    if (state == nw_connection_state_ready || state == nw_connection_state_failed || state == nw_connection_state_cancelled) {
                        drop_shared = state != nw_connection_state_ready;
                        live_core->pending.erase(it);
                    }
                    break;
                }
                live_core->cv.notify_all();
            }
            if (drop_shared) shared_registry().remove(shared_id);
        });
        {
            std::lock_guard<std::mutex> lock(live->m);
            // at most kTlsMaxPendingHandshakes at once, the expired and then the oldest dropped first
            const auto now = std::chrono::steady_clock::now();
            const auto limit = std::chrono::milliseconds(live->handshake_timeout_ms.load());
            while (!live->pending.empty() && (now - live->pending.front().started > limit || static_cast<int>(live->pending.size()) >= kTlsMaxPendingHandshakes)) {
                if (now - live->pending.front().started <= limit) live->note_dropped("too many handshakes at once, the oldest dropped");
                nw_connection_cancel(live->pending.front().connection);
                shared_registry().remove(live->pending.front().shared_id);
                live->pending.pop_front();
            }
            live->pending.push_back(Core::Pending{connection, shared, shared_id, now});
        }
        nw_connection_start(connection);
    });
    nw_listener_start(core->listener);
    bool started = false;
    {
        std::unique_lock<std::mutex> lock(core->m);
        core->cv.wait_for(lock, std::chrono::seconds(5), [&] { return core->state == nw_listener_state_ready || core->state == nw_listener_state_failed; });
        started = core->state == nw_listener_state_ready;
    }
    impl_ = std::move(impl);
    if (!started) { error = "the TLS listener did not start on " + bind + ":" + std::to_string(port); close(); return false; }
    return true;
}

void TlsListener::set_handshake_timeout(int ms) noexcept {
    if (ms < 1) return;
    handshake_timeout_ms_ = ms;
    if (impl_) impl_->core->handshake_timeout_ms.store(ms);
}

bool TlsListener::accept(TlsStream& out, int timeout_ms) {
    if (!impl_) return false;
    Core& c = *impl_->core;
    std::unique_lock<std::mutex> lock(c.m);
    // a handshake that never finishes does not hold its slot
    const auto now = std::chrono::steady_clock::now();
    const auto limit = std::chrono::milliseconds(c.handshake_timeout_ms.load());
    for (auto it = c.pending.begin(); it != c.pending.end();) {
        if (now - it->started > limit) {
            nw_connection_cancel(it->connection);
            shared_registry().remove(it->shared_id);
            it = c.pending.erase(it);
        } else ++it;
    }
    if (!c.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !c.ready.empty(); })) return false;
    Core::Pending p = std::move(c.ready.front());
    c.ready.pop_front();
    lock.unlock();
    auto stream = std::make_unique<TlsStream::Impl>();
    stream->connection = p.connection;
    stream->shared = p.shared;
    stream->shared_id = p.shared_id;
    stream->queue = c.queue;
    out.close();
    out.impl_ = std::move(stream);
    return true;
}

}  // namespace jage::platform
