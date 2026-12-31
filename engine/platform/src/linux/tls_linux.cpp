// TLS for clients on Linux: the system's OpenSSL 3 over two memory BIOs, the socket read and written here (manual 04, "TLS on Linux").
#include "tls_linux.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include "jage/core/sha256.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"

namespace jage::platform {
namespace {

using openssl::Api;

constexpr std::size_t kRecord = 16384;                          // the most plain text one TLS record carries
constexpr std::int64_t kContextKeptNs = 60'000'000'000;         // authorities installed or removed meanwhile count after this
constexpr int kTurnMs = 10;                                      // a write that needs the peer asks again after this long at most
constexpr int kLingerMs = 5000;                                 // a close waits this long at most when the stream has no timeout

// What every connection shares: the system's authorities, which take tens of milliseconds to read, and the lowest protocol.
struct Context {
    const Api& api;
    openssl::SslContext* ctx = nullptr;
    std::int64_t made_ns = 0;
    explicit Context(const Api& a) : api(a) {}
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() { if (ctx != nullptr) api.SSL_CTX_free(ctx); }
};

std::shared_ptr<const Context> make_context(const Api& api) {
    auto made = std::make_shared<Context>(api);
    api.ERR_clear_error();
    made->ctx = api.SSL_CTX_new(api.TLS_client_method());
    bool ok = made->ctx != nullptr && api.SSL_CTX_set_default_verify_paths(made->ctx) == 1;
    // a system that asks for a newer protocol keeps its own floor
    if (ok && api.SSL_CTX_ctrl(made->ctx, openssl::kCtrlGetMinProtoVersion, 0, nullptr) < openssl::kTls12)
        ok = api.SSL_CTX_ctrl(made->ctx, openssl::kCtrlSetMinProtoVersion, openssl::kTls12, nullptr) == 1;
    if (ok) (void)api.SSL_CTX_set_options(made->ctx, openssl::kOpNoRenegotiation);
    api.ERR_clear_error();
    made->made_ns = monotonic_ns();
    return ok ? made : nullptr;
}

std::shared_ptr<const Context> client_context(const Api& api) {
    static std::mutex m;
    static auto* kept = new std::shared_ptr<const Context>();
    const std::lock_guard<std::mutex> lock(m);
    if (*kept == nullptr || monotonic_ns() - (*kept)->made_ns > kContextKeptNs) *kept = make_context(api);
    return *kept;
}

// When a wait gives up; a timeout below 1 waits without limit.
struct Deadline {
    std::int64_t at_ns = 0;
    explicit Deadline(int timeout_ms) : at_ns(timeout_ms > 0 ? monotonic_ns() + std::int64_t{timeout_ms} * 1'000'000 : 0) {}
    [[nodiscard]] int left_ms() const {
        if (at_ns == 0) return -1;
        const std::int64_t left = at_ns - monotonic_ns();
        return left <= 0 ? 0 : static_cast<int>((left + 999'999) / 1'000'000);
    }
    [[nodiscard]] bool over() const { return left_ms() == 0; }
};

// Whether the socket became ready for `events`, or failed, before the deadline.
bool wait_socket(int fd, int events, const Deadline& until) {
    for (;;) {
        pollfd p{fd, static_cast<short>(events), 0};
        const int n = ::poll(&p, 1, until.left_ms());
        if (n > 0) return true;
        if (n == 0 || errno != EINTR || until.over()) return false;
    }
}

// Until bytes arrive, at most kTurnMs; a negative `fd` only pauses. False once the deadline is over.
bool wait_turn(int fd, const Deadline& until) {
    pollfd p{fd, POLLIN, 0};
    const int left = until.left_ms();
    (void)::poll(&p, 1, left < 0 ? kTurnMs : std::min(left, kTurnMs));
    return !until.over();
}

bool named_like_an_authority(const char* name) {
    // the directory form of OpenSSL: eight hex digits of the subject's hash, a dot and a number
    const std::string_view n(name);
    return n.size() >= 10 && n[8] == '.' && n.substr(0, 8).find_first_not_of("0123456789abcdef") == std::string_view::npos &&
           n.substr(9).find_first_not_of("0123456789") == std::string_view::npos;
}

}  // namespace

struct TlsStream::Impl {
    enum class Pushed { All, Blocked, Failed };

    const Api& api;
    std::shared_ptr<const Context> context;
    TcpStream tcp;
    std::mutex m;  // the connection, both BIOs, `records` and `reader_waits`; only close holds it over a wait
    bool reader_waits = false;  // a receive waits for the socket: what arrives is its to take
    openssl::Ssl* ssl = nullptr;
    openssl::Bio* in = nullptr;   // records from the peer; `ssl` owns both
    openssl::Bio* out = nullptr;  // records for the peer
    std::vector<std::uint8_t> records;  // taken out of `out`, on the socket up to `sent`
    std::size_t sent = 0;
    std::array<std::uint8_t, kRecord + 512> arrived{};
    std::atomic<int> timeout_ms;
    std::atomic<bool> broken{false};     // failed or timed out: nothing goes in or out any more
    std::atomic<bool> sent_last{false};  // the last call was a send the peer may not have read yet

    Impl(const Api& a, int timeout) : api(a), timeout_ms(timeout) {}
    ~Impl() { if (ssl != nullptr) api.SSL_free(ssl); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    [[nodiscard]] int fd() const noexcept { return static_cast<int>(tcp.native()); }

    // The other thread may still be in a call: the socket ends for both, the owner's close frees it.
    void break_off() noexcept {
        broken.store(true, std::memory_order_release);
        tcp.shutdown();
    }

    // What a call of `ssl` that returned `result` ended with; under m, right after the call.
    [[nodiscard]] int outcome(int result) const {
        const int why = result > 0 ? openssl::kErrorNone : api.SSL_get_error(ssl, result);
        if (why != openssl::kErrorNone) api.ERR_clear_error();
        return why;
    }

    // Moves what `ssl` has written to the socket without waiting; under m.
    [[nodiscard]] Pushed push() {
        for (;;) {
            if (sent == records.size()) {
                sent = 0;
                records.resize(std::min(api.BIO_ctrl_pending(out), 4 * kRecord));
                if (records.empty()) return Pushed::All;
                const int taken = api.BIO_read(out, records.data(), static_cast<int>(records.size()));
                records.resize(taken > 0 ? static_cast<std::size_t>(taken) : 0);
                if (records.empty()) return Pushed::Failed;
            }
            const ssize_t n = ::send(fd(), records.data() + sent, records.size() - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) { sent += static_cast<std::size_t>(n); continue; }
            if (n < 0 && errno == EINTR) continue;
            return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? Pushed::Blocked : Pushed::Failed;
        }
    }

    // Takes what the socket holds without waiting: 1 for bytes, 0 for none yet, -1 when the connection ended or failed; under m.
    [[nodiscard]] int pull() {
        for (;;) {
            const ssize_t n = ::recv(fd(), arrived.data(), arrived.size(), MSG_DONTWAIT);
            if (n > 0) return api.BIO_write(in, arrived.data(), static_cast<int>(n)) == static_cast<int>(n) ? 1 : -1;
            if (n < 0 && errno == EINTR) continue;
            return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        }
    }

    [[nodiscard]] bool prepare(const std::string& host, bool chain);
    [[nodiscard]] bool handshake();
    [[nodiscard]] bool accepted(const TlsClientOptions& options);
};

// The connection's certificate rules, all set before its first byte; false when one cannot be set.
bool TlsStream::Impl::prepare(const std::string& host, bool chain) {
    api.ERR_clear_error();
    ssl = api.SSL_new(context->ctx);
    if (ssl == nullptr) return false;
    in = api.BIO_new(api.BIO_s_mem());
    out = api.BIO_new(api.BIO_s_mem());
    if (in == nullptr || out == nullptr) {
        if (in != nullptr) (void)api.BIO_free(in);
        if (out != nullptr) (void)api.BIO_free(out);
        return false;
    }
    api.SSL_set_bio(ssl, in, out);
    // an empty BIO asks to try again: the end of the connection is judged at the socket
    if (api.BIO_ctrl(in, openssl::kBioSetMemEofReturn, -1, nullptr) != 1 || api.BIO_ctrl(out, openssl::kBioSetMemEofReturn, -1, nullptr) != 1) return false;
    SocketAddress address{};
    const bool numeric = numeric_address(host, address);
    // an address is never a server name (RFC 6066, section 3)
    if (!numeric && api.SSL_ctrl(ssl, openssl::kCtrlSetTlsExtHostName, openssl::kNameTypeHostName, const_cast<char*>(host.c_str())) != 1) return false;
    if (chain) {
        openssl::VerifyParam* param = api.SSL_get0_param(ssl);
        if (param == nullptr) return false;
        api.X509_VERIFY_PARAM_set_hostflags(param, detail::kNameRules);
        const int named = numeric ? api.X509_VERIFY_PARAM_set1_ip(param, address.ip.data(), address.v6 ? address.ip.size() : std::size_t{4})
                                  : api.X509_VERIFY_PARAM_set1_host(param, host.data(), host.size());
        if (named != 1) return false;
    }
    api.SSL_set_verify(ssl, chain ? openssl::kVerifyPeer : openssl::kVerifyNone, nullptr);
    api.SSL_set_connect_state(ssl);
    return true;
}

bool TlsStream::Impl::handshake() {
    const Deadline until(timeout_ms.load(std::memory_order_relaxed));
    for (;;) {
        int events = POLLIN;
        {
            const std::lock_guard<std::mutex> lock(m);
            api.ERR_clear_error();
            const int why = outcome(api.SSL_do_handshake(ssl));
            const Pushed pushed = push();  // also the alert of a refusal
            if (why != openssl::kErrorNone && why != openssl::kErrorWantRead) return false;
            if (pushed == Pushed::Failed) return false;
            if (why == openssl::kErrorNone && pushed == Pushed::All) return true;
            if (pushed == Pushed::Blocked) events |= POLLOUT;
            if (why == openssl::kErrorNone) {
                events = POLLOUT;
            } else {
                const int got = pull();
                if (got < 0) return false;
                if (got > 0 && !until.over()) continue;
                if (got > 0) return false;
            }
        }
        if (!wait_socket(fd(), events, until)) return false;
    }
}

// Whether the server is the one `options` ask for; runs before any byte of the caller leaves.
bool TlsStream::Impl::accepted(const TlsClientOptions& options) {
    const std::lock_guard<std::mutex> lock(m);
    openssl::Certificate* leaf = api.SSL_get1_peer_certificate(ssl);
    if (leaf == nullptr) return false;
    bool ok = true;
    if (!options.pinned_sha256.empty()) {
        const int size = api.i2d_X509(leaf, nullptr);
        std::vector<std::uint8_t> der(size > 0 ? static_cast<std::size_t>(size) : 0);
        unsigned char* at = der.data();
        ok = !der.empty() && api.i2d_X509(leaf, &at) == size && core::sha256(der).hex() == options.pinned_sha256;
    } else if (options.verify) {
        ok = api.SSL_get_verify_result(ssl) == openssl::kVerifyOk;
    }
    api.X509_free(leaf);
    api.ERR_clear_error();
    return ok;
}

bool detail::holds_authorities(const std::string& file, const std::string& folders) {
    struct stat info{};
    if (!file.empty() && ::stat(file.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) return true;
    for (std::size_t from = 0; from <= folders.size();) {
        const std::size_t end = std::min(folders.find(':', from), folders.size());
        const std::string folder = folders.substr(from, end - from);
        from = end + 1;
        if (folder.empty()) continue;
        DIR* d = ::opendir(folder.c_str());
        if (d == nullptr) continue;
        bool found = false;
        while (!found) {
            const dirent* e = ::readdir(d);
            if (e == nullptr) break;
            found = named_like_an_authority(e->d_name);
        }
        ::closedir(d);
        if (found) return true;
    }
    return false;
}

bool detail::authorities_present(const Api& api) {
    const auto place = [](const char* variable, const char* standard) {
        const char* set = variable != nullptr ? ::secure_getenv(variable) : nullptr;
        return std::string(set != nullptr ? set : standard != nullptr ? standard : "");
    };
    return holds_authorities(place(api.X509_get_default_cert_file_env(), api.X509_get_default_cert_file()),
                             place(api.X509_get_default_cert_dir_env(), api.X509_get_default_cert_dir()));
}

bool tls_available() noexcept { return openssl::api() != nullptr; }

TlsMissing tls_missing() {
    std::string error;
    const Api* api = openssl::api(&error);
    if (api == nullptr) return {std::move(error), detail::kOpenSslPackages};
    if (!detail::authorities_present(*api)) return {"this system has no certificate authorities, by which JAGE knows an https server", detail::kAuthorityPackages};
    return {};
}

std::string tls_library() {
    const Api* api = openssl::api();
    const char* text = api != nullptr ? api->OpenSSL_version(openssl::kVersionText) : nullptr;
    return text != nullptr ? text : "";
}

TlsStream::TlsStream() noexcept = default;
TlsStream::~TlsStream() { close(); }
TlsStream::TlsStream(TlsStream&& other) noexcept : impl_(std::move(other.impl_)) {}
TlsStream& TlsStream::operator=(TlsStream&& other) noexcept {
    if (this != &other) { close(); impl_ = std::move(other.impl_); }
    return *this;
}

bool TlsStream::open() const noexcept { return impl_ && !impl_->broken.load(std::memory_order_acquire); }

void TlsStream::set_timeout(int ms) { if (impl_) impl_->timeout_ms.store(ms, std::memory_order_relaxed); }

bool TlsStream::connect(std::string_view host, std::uint16_t port, const TlsClientOptions& options, int timeout_ms) {
    close();
    // to OpenSSL an empty name asks for no check, a leading dot for any sub-domain, and a zero byte ends the name
    if (host.empty() || host.front() == '.' || host.find('\0') != std::string_view::npos) return false;
    const Api* api = openssl::api();
    if (api == nullptr) return false;
    auto impl = std::make_unique<Impl>(*api, timeout_ms);
    impl->context = client_context(*api);
    const bool chain = options.verify && options.pinned_sha256.empty();
    const std::string name(host);
    if (impl->context == nullptr || !impl->prepare(name, chain) || !impl->tcp.connect(name, port, timeout_ms)) return false;
    if (!impl->handshake() || !impl->accepted(options)) return false;
    impl_ = std::move(impl);
    return true;
}

bool TlsStream::send_all(std::span<const std::uint8_t> data) {
    if (!impl_) return false;
    Impl& c = *impl_;
    while (!data.empty()) {
        const std::size_t n = std::min(data.size(), kRecord);
        const Deadline until(c.timeout_ms.load(std::memory_order_relaxed));
        for (bool written = false;;) {
            Impl::Pushed pushed = Impl::Pushed::Failed;
            bool reader_waits = false;
            {
                const std::lock_guard<std::mutex> lock(c.m);
                if (c.broken.load(std::memory_order_relaxed)) return false;
                int why = openssl::kErrorNone;
                if (!written) {
                    std::size_t done = 0;
                    c.api.ERR_clear_error();
                    why = c.outcome(c.api.SSL_write_ex(c.ssl, data.data(), n, &done));
                    written = why == openssl::kErrorNone && done == n;
                }
                // half a message of the protocol has arrived: the same write is asked for again once its rest is there
                const bool rest = why == openssl::kErrorWantRead;
                if (written || rest) pushed = c.push();
                if (rest && pushed != Impl::Pushed::Failed) {
                    reader_waits = c.reader_waits;
                    const int taken = reader_waits ? 0 : c.pull();
                    if (taken > 0 && !until.over()) continue;
                    if (taken < 0) pushed = Impl::Pushed::Failed;
                }
                if (pushed == Impl::Pushed::Failed) { c.break_off(); return false; }
            }
            if (written && pushed == Impl::Pushed::All) break;
            if (written ? !wait_socket(c.fd(), POLLOUT, until) : !wait_turn(reader_waits ? -1 : c.fd(), until)) { c.break_off(); return false; }
        }
        data = data.subspan(n);
    }
    c.sent_last.store(true, std::memory_order_relaxed);
    return true;
}

std::ptrdiff_t TlsStream::recv_some(std::span<std::uint8_t> out) {
    if (!impl_ || out.empty()) return -1;
    Impl& c = *impl_;
    c.sent_last.store(false, std::memory_order_relaxed);
    const Deadline until(c.timeout_ms.load(std::memory_order_relaxed));
    for (;;) {
        int events = POLLIN;
        {
            const std::lock_guard<std::mutex> lock(c.m);
            c.reader_waits = false;
            if (c.broken.load(std::memory_order_relaxed)) return -1;
            std::size_t got = 0;
            c.api.ERR_clear_error();
            const int why = c.outcome(c.api.SSL_read_ex(c.ssl, out.data(), std::min(out.size(), std::size_t{1} << 20), &got));
            // an answer of the protocol, such as a new key; that it cannot leave is the next send's failure
            if (c.push() == Impl::Pushed::Blocked) events |= POLLOUT;
            if (why == openssl::kErrorNone) return static_cast<std::ptrdiff_t>(got);
            if (why == openssl::kErrorZeroReturn) return 0;
            // a connection that ends without the peer's closing record was cut: an error, never an orderly end
            const int taken = why == openssl::kErrorWantRead ? c.pull() : -1;
            if (taken < 0 || (taken > 0 && until.over())) { c.break_off(); return -1; }
            if (taken > 0) continue;
            c.reader_waits = true;
        }
        if (!wait_socket(c.fd(), events, until)) { c.break_off(); return -1; }
    }
}

void TlsStream::close() noexcept {
    if (!impl_) return;
    Impl& c = *impl_;
    if (!c.broken.load(std::memory_order_acquire)) {
        const int timeout = c.timeout_ms.load(std::memory_order_relaxed);
        const Deadline until(timeout > 0 ? timeout : kLingerMs);
        const std::lock_guard<std::mutex> lock(c.m);
        c.api.ERR_clear_error();
        (void)c.api.SSL_shutdown(c.ssl);
        c.api.ERR_clear_error();
        Impl::Pushed pushed = c.push();
        if (c.sent_last.load(std::memory_order_relaxed)) {
            while (pushed == Impl::Pushed::Blocked && wait_socket(c.fd(), POLLOUT, until)) pushed = c.push();
            // closing a socket with unread bytes resets it and drops our last records: read until the peer has closed
            if (pushed == Impl::Pushed::All) {
                (void)::shutdown(c.fd(), SHUT_WR);
                for (;;) {
                    const ssize_t n = ::recv(c.fd(), c.arrived.data(), c.arrived.size(), MSG_DONTWAIT);
                    if (n > 0 || (n < 0 && errno == EINTR)) { if (until.over()) break; continue; }
                    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) || !wait_socket(c.fd(), POLLIN, until)) break;
                }
            }
        }
    }
    impl_.reset();
}

}  // namespace jage::platform
