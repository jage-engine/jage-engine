// The Linux TLS client against servers of this test: the system's OpenSSL 3 on both ends, every certificate made here (manual 04, "TLS on Linux").
#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <link.h>
#include <pthread.h>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "tls_linux.hpp"

namespace p = jage::platform;
namespace ossl = jage::platform::openssl;
using jage::test::kNetworkBudgetMs;

namespace {

struct Key;
struct Name;
struct Extension;
struct Digest;
struct Integer;
struct Time;
struct Session;

// The server half and the making of certificates; pages as in openssl_api.hpp.
#define JAGE_TEST_SSL_FUNCTIONS(X)                                                      \
    X(const ossl::SslMethod*, TLS_server_method, ())                                    \
    X(int, SSL_CTX_use_certificate, (ossl::SslContext*, ossl::Certificate*))            \
    X(int, SSL_CTX_use_PrivateKey, (ossl::SslContext*, Key*))                           \
    X(int, SSL_CTX_set_cipher_list, (ossl::SslContext*, const char*))                   \
    X(int, SSL_set_fd, (ossl::Ssl*, int))                                               \
    X(int, SSL_accept, (ossl::Ssl*))                                                    \
    X(int, SSL_connect, (ossl::Ssl*))                                                   \
    X(int, SSL_version, (const ossl::Ssl*))                                             \
    X(int, SSL_key_update, (ossl::Ssl*, int))                                           \
    X(int, SSL_new_session_ticket, (ossl::Ssl*))                                        \
    X(int, SSL_CTX_set_session_ticket_cb, (ossl::SslContext*, int (*)(ossl::Ssl*, void*), void*, void*)) \
    X(Session*, SSL_get_session, (const ossl::Ssl*))                                    \
    X(int, SSL_SESSION_set1_ticket_appdata, (Session*, const void*, std::size_t))       \
    X(void, SSL_set0_wbio, (ossl::Ssl*, ossl::Bio*))                                    \
    X(const char*, SSL_get_servername, (const ossl::Ssl*, int))
#define JAGE_TEST_CRYPTO_FUNCTIONS(X)                                                   \
    X(Key*, EVP_PKEY_Q_keygen, (void*, const char*, const char*, ...))                  \
    X(void, EVP_PKEY_free, (Key*))                                                      \
    X(const Digest*, EVP_sha256, ())                                                    \
    X(ossl::Certificate*, X509_new, ())                                                 \
    X(int, X509_up_ref, (ossl::Certificate*))                                           \
    X(int, X509_set_version, (ossl::Certificate*, long))                                \
    X(Integer*, X509_get_serialNumber, (ossl::Certificate*))                            \
    X(int, ASN1_INTEGER_set, (Integer*, long))                                          \
    X(Time*, X509_getm_notBefore, (const ossl::Certificate*))                           \
    X(Time*, X509_getm_notAfter, (const ossl::Certificate*))                            \
    X(Time*, X509_gmtime_adj, (Time*, long))                                            \
    X(int, X509_set_pubkey, (ossl::Certificate*, Key*))                                 \
    X(Name*, X509_get_subject_name, (const ossl::Certificate*))                         \
    X(int, X509_set_issuer_name, (ossl::Certificate*, const Name*))                     \
    X(int, X509_NAME_add_entry_by_txt, (Name*, const char*, int, const unsigned char*, int, int, int)) \
    X(Extension*, X509V3_EXT_conf_nid, (void*, void*, int, const char*))                \
    X(int, X509_add_ext, (ossl::Certificate*, Extension*, int))                         \
    X(void, X509_EXTENSION_free, (Extension*))                                          \
    X(int, X509_sign, (ossl::Certificate*, Key*, const Digest*))                        \
    X(int, X509_check_host, (ossl::Certificate*, const char*, std::size_t, unsigned, char**)) \
    X(int, PEM_write_bio_X509, (ossl::Bio*, const ossl::Certificate*))

struct Lib {
#define JAGE_TEST_MEMBER(result, name, parameters) result (*name) parameters = nullptr;
    JAGE_TEST_SSL_FUNCTIONS(JAGE_TEST_MEMBER)
    JAGE_TEST_CRYPTO_FUNCTIONS(JAGE_TEST_MEMBER)
#undef JAGE_TEST_MEMBER
    p::Library ssl, crypto;
    std::unique_ptr<ossl::Api> api;  // a table of the test's own, so that a broken client table does not hide here
    bool ok = false;

    Lib() {
        std::string error;
        api = ossl::load("libssl.so.3", "libcrypto.so.3", error);
        ok = api != nullptr && ssl.open("libssl.so.3", error) && crypto.open("libcrypto.so.3", error);
#define JAGE_TEST_BIND(result, name, parameters) if (ok) { name = reinterpret_cast<decltype(name)>(ssl.symbol(#name)); ok = name != nullptr; }
        JAGE_TEST_SSL_FUNCTIONS(JAGE_TEST_BIND)
#undef JAGE_TEST_BIND
#define JAGE_TEST_BIND(result, name, parameters) if (ok) { name = reinterpret_cast<decltype(name)>(crypto.symbol(#name)); ok = name != nullptr; }
        JAGE_TEST_CRYPTO_FUNCTIONS(JAGE_TEST_BIND)
#undef JAGE_TEST_BIND
        if (!ok) std::printf("    the test's OpenSSL functions do not load: %s\n", error.c_str());
    }
};

const Lib& lib() {
    static const Lib* const made = new Lib();
    return *made;
}

constexpr long kTls11 = 0x0302;
constexpr int kNidSubjectAltName = 85, kNidBasicConstraints = 87;
constexpr int kStringUtf8 = 0x1000;
constexpr int kCtrlExtraChainCert = 14, kCtrlSetMaxSendFragment = 52, kCtrlSetMaxProtoVersion = 124;
constexpr int kKeyUpdateRequested = 1;

struct Identity {
    ossl::Certificate* cert = nullptr;
    Key* key = nullptr;
    std::string pin;
};

struct Ask {
    std::string names = "DNS:localhost,IP:127.0.0.1";
    std::string common = "stand-in";
    long from_s = -3600, until_s = 3600;
    bool authority = false;
};

// Signed by `issuer`, or by its own key; kept until the process ends.
Identity make(const Ask& ask, const Identity* issuer) {
    const Lib& l = lib();
    static std::atomic<long> serial{1000};
    static std::mutex m;
    static auto* kept = new std::vector<Identity>();
    Identity id;
    id.key = l.EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    id.cert = l.X509_new();
    bool ok = id.key != nullptr && id.cert != nullptr && l.X509_set_version(id.cert, 2) == 1 && l.ASN1_INTEGER_set(l.X509_get_serialNumber(id.cert), serial.fetch_add(1)) == 1;
    ok = ok && l.X509_gmtime_adj(l.X509_getm_notBefore(id.cert), ask.from_s) != nullptr && l.X509_gmtime_adj(l.X509_getm_notAfter(id.cert), ask.until_s) != nullptr;
    ok = ok && l.X509_set_pubkey(id.cert, id.key) == 1;
    ok = ok && l.X509_NAME_add_entry_by_txt(l.X509_get_subject_name(id.cert), "CN", kStringUtf8, reinterpret_cast<const unsigned char*>(ask.common.data()), static_cast<int>(ask.common.size()), -1, 0) == 1;
    ok = ok && l.X509_set_issuer_name(id.cert, l.X509_get_subject_name(issuer != nullptr ? issuer->cert : id.cert)) == 1;
    const auto extend = [&](int nid, const std::string& value) {
        Extension* e = l.X509V3_EXT_conf_nid(nullptr, nullptr, nid, value.c_str());
        const bool added = e != nullptr && l.X509_add_ext(id.cert, e, -1) == 1;
        if (e != nullptr) l.X509_EXTENSION_free(e);
        return added;
    };
    ok = ok && extend(kNidBasicConstraints, ask.authority ? "critical,CA:TRUE" : "critical,CA:FALSE");
    ok = ok && (ask.names.empty() || extend(kNidSubjectAltName, ask.names));
    ok = ok && l.X509_sign(id.cert, issuer != nullptr ? issuer->key : id.key, l.EVP_sha256()) > 0;
    jage::test::check(ok, "a certificate is made");
    if (id.cert == nullptr) return id;
    std::vector<std::uint8_t> der(static_cast<std::size_t>(std::max(l.api->i2d_X509(id.cert, nullptr), 0)));
    unsigned char* at = der.data();
    if (!der.empty()) (void)l.api->i2d_X509(id.cert, &at);
    id.pin = jage::core::sha256(der).hex();
    const std::lock_guard<std::mutex> lock(m);
    kept->push_back(id);
    return id;
}

std::string pem(const Identity& id) {
    const Lib& l = lib();
    ossl::Bio* b = l.api->BIO_new(l.api->BIO_s_mem());
    std::string text;
    if (b != nullptr && l.PEM_write_bio_X509(b, id.cert) == 1) {
        text.resize(l.api->BIO_ctrl_pending(b));
        (void)l.api->BIO_read(b, text.data(), static_cast<int>(text.size()));
    }
    if (b != nullptr) (void)l.api->BIO_free(b);
    return text;
}

// The authority this process trusts as the system's own, through the variable OpenSSL reads; set before the first connection.
const Identity& root() {
    static const Identity* const made = [] {
        Ask ask;
        ask.names.clear();
        ask.common = "stand-in authority";
        ask.authority = true;
        static const jage::test::TempDir folder("tls-root");
        auto* id = new Identity(make(ask, nullptr));
        JAGE_CHECK(p::write_text(folder.child("root.pem"), pem(*id)) && p::set_env("SSL_CERT_FILE", folder.child("root.pem")) && p::set_env("SSL_CERT_DIR", folder.child("none")));
        return id;
    }();
    return *made;
}

std::vector<std::uint8_t> payload(std::size_t size, std::uint32_t seed) {
    std::vector<std::uint8_t> out(size);
    for (std::uint8_t& b : out) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(seed >> 24);
    }
    return out;
}

struct Seen {
    std::string name;  // the server name the client asked for
    int version = 0;
    std::size_t bytes = 0;
    bool orderly = false;  // the client ended with its closing record
    std::vector<std::uint8_t> data;
};

struct Plan {
    Identity who;
    std::vector<Identity> chain;
    long highest = 0;                                              // the newest protocol the server speaks; 0: all of them
    bool every_cipher = false;
    bool large_tickets = false;                                    // a session ticket of several KiB
    std::function<void(p::TcpStream&)> instead;                    // in place of the handshake
    std::function<void(p::TcpStream&, ossl::Ssl*, Seen&)> after;   // in place of the echo
};

std::ptrdiff_t read_some(ossl::Ssl* ssl, std::span<std::uint8_t> out, bool& orderly) {
    const ossl::Api& api = *lib().api;
    std::size_t got = 0;
    api.ERR_clear_error();
    const int r = api.SSL_read_ex(ssl, out.data(), out.size(), &got);
    if (r == 1) return static_cast<std::ptrdiff_t>(got);
    orderly = api.SSL_get_error(ssl, r) == ossl::kErrorZeroReturn;
    return 0;
}

bool write_all(ossl::Ssl* ssl, std::span<const std::uint8_t> data) {
    const ossl::Api& api = *lib().api;
    std::size_t done = 0;
    api.ERR_clear_error();
    return data.empty() || (api.SSL_write_ex(ssl, data.data(), data.size(), &done) == 1 && done == data.size());
}

void echo(p::TcpStream&, ossl::Ssl* ssl, Seen& seen) {
    std::vector<std::uint8_t> piece(9001);
    for (int i = 1;; ++i) {
        const std::ptrdiff_t n = read_some(ssl, piece, seen.orderly);
        if (n <= 0) break;
        seen.bytes += static_cast<std::size_t>(n);
        // a new key every so often: the client's reader has to answer it (TLS 1.3)
        if (i % 40 == 0) (void)lib().SSL_key_update(ssl, kKeyUpdateRequested);
        if (!write_all(ssl, std::span<const std::uint8_t>(piece).first(static_cast<std::size_t>(n)))) break;
    }
    (void)lib().api->SSL_shutdown(ssl);
}

class Server {
public:
    explicit Server(Plan plan) : plan_(std::move(plan)) {
        const Lib& l = lib();
        const ossl::Api& api = *l.api;
        ctx_ = api.SSL_CTX_new(l.TLS_server_method());
        bool ok = ctx_ != nullptr && (!plan_.every_cipher || l.SSL_CTX_set_cipher_list(ctx_, "ALL:@SECLEVEL=0") == 1);
        if (ok && plan_.highest != 0) ok = api.SSL_CTX_ctrl(ctx_, ossl::kCtrlSetMinProtoVersion, plan_.highest, nullptr) == 1 && api.SSL_CTX_ctrl(ctx_, kCtrlSetMaxProtoVersion, plan_.highest, nullptr) == 1;
        ok = ok && l.SSL_CTX_use_certificate(ctx_, plan_.who.cert) == 1 && l.SSL_CTX_use_PrivateKey(ctx_, plan_.who.key) == 1;
        for (const Identity& c : plan_.chain) ok = ok && l.X509_up_ref(c.cert) == 1 && api.SSL_CTX_ctrl(ctx_, kCtrlExtraChainCert, 0, c.cert) == 1;
        const auto grow = [](ossl::Ssl* ssl, void*) { return lib().SSL_SESSION_set1_ticket_appdata(lib().SSL_get_session(ssl), payload(4000, 9).data(), 4000); };
        if (plan_.large_tickets) ok = ok && l.SSL_CTX_set_session_ticket_cb(ctx_, grow, nullptr, nullptr) == 1;
        jage::test::check(ok && listener_.listen("127.0.0.1", 0), "the test's server listens");
        thread_ = std::make_unique<jage::test::Thread>([this] { run(); });
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() {
        finish();
        if (ctx_ != nullptr) lib().api->SSL_CTX_free(ctx_);
    }
    [[nodiscard]] std::uint16_t port() const { return listener_.port(); }
    // Every connection served to its end: what each finished handshake brought.
    const std::vector<Seen>& finish() {
        stop_ = true;
        thread_.reset();
        return seen_;
    }

private:
    void run() {
        std::vector<std::unique_ptr<jage::test::Thread>> workers;
        while (!stop_) {
            auto tcp = std::make_shared<p::TcpStream>();
            if (!listener_.accept(*tcp, 20)) continue;
            workers.push_back(std::make_unique<jage::test::Thread>([this, tcp] { serve(*tcp); tcp->close(); }));
        }
    }
    void serve(p::TcpStream& tcp) {
        // OpenSSL writes to a socket without MSG_NOSIGNAL; the client's threads keep the signal, which must never come
        sigset_t pipe;
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        (void)pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
        tcp.set_timeout(kNetworkBudgetMs);
        if (plan_.instead) { plan_.instead(tcp); return; }
        const Lib& l = lib();
        ossl::Ssl* ssl = l.api->SSL_new(ctx_);
        if (ssl == nullptr) return;
        l.api->ERR_clear_error();
        if (l.SSL_set_fd(ssl, static_cast<int>(tcp.native())) == 1 && l.SSL_accept(ssl) == 1) {
            Seen seen;
            const char* name = l.SSL_get_servername(ssl, 0);
            seen.name = name != nullptr ? name : "";
            seen.version = l.SSL_version(ssl);
            (plan_.after ? plan_.after : echo)(tcp, ssl, seen);
            const std::lock_guard<std::mutex> lock(m_);
            seen_.push_back(std::move(seen));
        }
        l.api->SSL_free(ssl);
        l.api->ERR_clear_error();
    }

    Plan plan_;
    ossl::SslContext* ctx_ = nullptr;
    p::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::mutex m_;
    std::vector<Seen> seen_;
    std::unique_ptr<jage::test::Thread> thread_;
};

Plan plan_of(const Identity& who) {
    Plan plan;
    plan.who = who;
    return plan;
}

// Connects and has its bytes back.
bool reaches(std::string_view host, std::uint16_t port, const p::TlsClientOptions& options = {}) {
    p::TlsStream s;
    if (!s.connect(host, port, options, kNetworkBudgetMs)) return false;
    const std::vector<std::uint8_t> sent = payload(300, port);
    std::vector<std::uint8_t> back;
    bool ok = s.open() && s.send_all(sent);
    while (ok && back.size() < sent.size()) {
        std::uint8_t piece[64];
        const std::ptrdiff_t n = s.recv_some(piece);
        ok = n > 0;
        if (ok) back.insert(back.end(), piece, piece + n);
    }
    jage::test::check(ok && back == sent, "an accepted connection carries bytes both ways");
    return true;
}

// Whether the client takes a server that shows `who`; one it refuses gets no byte of the caller.
bool accepts(const Identity& who, std::string_view host, const p::TlsClientOptions& options = {}, std::vector<Identity> chain = {}) {
    Plan plan = plan_of(who);
    plan.chain = std::move(chain);
    Server server(std::move(plan));
    const bool reached = reaches(host, server.port(), options);
    std::size_t bytes = 0;
    for (const Seen& s : server.finish()) bytes += s.bytes;
    jage::test::check(reached ? bytes == 300 : bytes == 0, "only an accepted server gets the caller's bytes");
    return reached;
}

p::TlsClientOptions pinned(const std::string& pin, bool verify = true) {
    p::TlsClientOptions o;
    o.pinned_sha256 = pin;
    o.verify = verify;
    return o;
}

double seconds_since(std::int64_t start) { return static_cast<double>(p::monotonic_ns() - start) / 1e9; }

bool maps_openssl() {
    const auto named = [](dl_phdr_info* image, std::size_t, void*) { return image->dlpi_name != nullptr && std::strstr(image->dlpi_name, "libssl.so") != nullptr ? 1 : 0; };
    return ::dl_iterate_phdr(named, nullptr) == 1;
}

}  // namespace

// A dedicated server asks only for a listener: that loads no library, the first client does.
JAGE_TEST(tls_lazy, the_library_is_loaded_by_the_first_client_and_never_by_a_listener) {
    if (maps_openssl()) { jage::test::skip("another test of this process has loaded OpenSSL"); return; }
    JAGE_CHECK(!p::tls_listener_available() && p::tls_session_stores_user_keys());
    p::TlsListener listener;
    std::string error;
    const std::uint8_t bundle[] = {1, 2, 3};
    JAGE_CHECK(!listener.listen("127.0.0.1", 0, bundle, "", error) && error.find("TLS terminator") != std::string::npos);
    JAGE_CHECK(!maps_openssl());
    JAGE_CHECK(p::tls_available() && maps_openssl());
    JAGE_CHECK(p::tls_library().starts_with("OpenSSL 3."));
    std::printf("    %s\n", p::tls_library().c_str());
}

JAGE_TEST(tls_client, a_certificate_of_the_systems_authority_is_accepted_for_its_name_and_its_address) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Server server(plan_of(make({}, &root())));
    JAGE_CHECK(p::tls_available() && !p::tls_missing().any());
    JAGE_CHECK(reaches("localhost", server.port()) && reaches("LOCALHOST", server.port()) && reaches("127.0.0.1", server.port()));
    const std::vector<Seen>& seen = server.finish();
    JAGE_CHECK(seen.size() == 3);
    if (seen.size() != 3) return;
    // the server name goes with a name and never with an address
    std::vector<std::string> names;
    for (const Seen& s : seen) { names.push_back(s.name); JAGE_CHECK(s.version >= ossl::kTls12 && s.bytes == 300); }
    std::sort(names.begin(), names.end());
    JAGE_CHECK(names[0].empty() && names[1] == "LOCALHOST" && names[2] == "localhost");
    // both protocols the client speaks
    for (const long version : {ossl::kTls12, ossl::kTls12 + 1}) {
        Plan plan = plan_of(make({}, &root()));
        plan.highest = version;
        Server one(std::move(plan));
        JAGE_CHECK(reaches("localhost", one.port()));
        const std::vector<Seen>& got = one.finish();
        JAGE_CHECK(got.size() == 1 && got.front().version == version);
    }
}

JAGE_TEST(tls_client, a_certificate_for_another_name_or_address_is_refused) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const auto named = [](std::string names, std::string common = "stand-in") {
        Ask ask;
        ask.names = std::move(names);
        ask.common = std::move(common);
        return make(ask, &root());
    };
    // a control beside each refusal: the same certificate is accepted where it belongs
    const Identity name = named("DNS:localhost"), address = named("IP:127.0.0.1");
    JAGE_CHECK(accepts(name, "localhost") && !accepts(name, "127.0.0.1"));
    JAGE_CHECK(accepts(address, "127.0.0.1") && !accepts(address, "localhost"));
    JAGE_CHECK(!accepts(named("DNS:other.example"), "localhost") && !accepts(named("IP:127.0.0.2"), "127.0.0.1"));
    // an IPv6 address, here the one that reaches an IPv4 listener, is compared in its sixteen bytes
    const char* const six = "::ffff:127.0.0.1";
    JAGE_CHECK(accepts(named("IP:::ffff:127.0.0.1"), six) && !accepts(named("IP:::ffff:127.0.0.2"), six) && !accepts(address, six) && !accepts(named("DNS:localhost"), six));
    // an address written as a name, a name below the server's
    JAGE_CHECK(!accepts(named("DNS:127.0.0.1"), "127.0.0.1") && !accepts(named("DNS:sub.localhost"), "localhost"));
    // the client's rules take no wildcard within a label, OpenSSL's own do
    const std::string_view inner = "localhost.a.example";
    const Identity part = named("DNS:loc*.a.example"), whole = named("DNS:*.a.example");
    const auto fits = [&](const Identity& id, unsigned rules) { return lib().X509_check_host(id.cert, inner.data(), inner.size(), rules, nullptr); };
    JAGE_CHECK(fits(part, p::detail::kNameRules) == 0 && fits(part, p::detail::kNameRules & ~ossl::kCheckNoPartialWildcards) == 1 && fits(whole, p::detail::kNameRules) == 1);
    // the subject's common name is no server name
    JAGE_CHECK(!accepts(named("", "localhost"), "localhost") && !accepts(named("DNS:other.example", "localhost"), "localhost"));
}

JAGE_TEST(tls_client, an_expired_certificate_an_early_one_and_an_unknown_issuer_are_refused) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Ask expired, early, authority;
    expired.from_s = -7200;
    expired.until_s = -3600;
    early.from_s = 3600;
    early.until_s = 7200;
    authority.authority = true;
    authority.names.clear();
    authority.common = "stand-in authority";  // the trusted one's name with another key
    const Identity good = make({}, &root());
    JAGE_CHECK(accepts(good, "localhost") && !accepts(make(expired, &root()), "localhost") && !accepts(make(early, &root()), "localhost"));
    const Identity stranger = make(authority, nullptr);
    JAGE_CHECK(!accepts(make({}, &stranger), "localhost") && !accepts(make({}, &stranger), "localhost", {}, {stranger}));
    JAGE_CHECK(!accepts(make({}, nullptr), "localhost"));
    // an authority of the trusted one's counts when the server sends it, a server's certificate never signs another
    authority.common = "stand-in intermediate";
    const Identity middle = make(authority, &root());
    JAGE_CHECK(accepts(make({}, &middle), "localhost", {}, {middle}) && !accepts(make({}, &middle), "localhost"));
    Ask under;
    under.common = "stand-in under a server";
    JAGE_CHECK(!accepts(make(under, &good), "localhost", {}, {good}));
}

JAGE_TEST(tls_client, a_pin_takes_exactly_its_certificate_and_only_verify_false_takes_any) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const Identity own = make({}, nullptr), trusted = make({}, &root());
    JAGE_CHECK(!accepts(own, "localhost") && accepts(own, "localhost", pinned(own.pin)) && accepts(own, "127.0.0.1", pinned(own.pin)));
    // a pin is asked for even where the system trusts the server or nothing is verified, and one that is no digest fits nothing
    JAGE_CHECK(!accepts(trusted, "localhost", pinned(own.pin)) && !accepts(own, "localhost", pinned(trusted.pin)) && !accepts(own, "localhost", pinned(trusted.pin, false)));
    JAGE_CHECK(!accepts(trusted, "localhost", pinned("0")) && !accepts(trusted, "localhost", pinned(trusted.pin.substr(0, 63))));
    JAGE_CHECK(accepts(own, "localhost", pinned({}, false)));
}

JAGE_TEST(tls_client, a_host_that_would_turn_the_name_check_off_is_refused) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Server server(plan_of(make({}, &root())));
    const p::TlsClientOptions any = pinned({}, false);
    using namespace std::string_view_literals;
    for (const std::string_view host : {""sv, ".localhost"sv, "localhost\0.example"sv, "\0"sv}) JAGE_CHECK(!reaches(host, server.port()) && !reaches(host, server.port(), any));
    JAGE_CHECK(reaches("localhost", server.port()));
}

JAGE_TEST(tls_client, a_server_that_hangs_up_is_an_error_and_only_its_closing_record_is_an_end) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const Identity who = make({}, &root());
    const std::vector<std::uint8_t> text = payload(5000, 7);
    const auto read_out = [](p::TlsStream& s, std::vector<std::uint8_t>& got) {
        std::uint8_t piece[1000];
        for (;;) {
            const std::ptrdiff_t n = s.recv_some(piece);
            if (n <= 0) return n;
            got.insert(got.end(), piece, piece + n);
        }
    };
    for (const bool orderly : {true, false}) {
        Plan plan = plan_of(who);
        plan.after = [&](p::TcpStream& tcp, ossl::Ssl* ssl, Seen&) {
            (void)write_all(ssl, text);
            if (orderly) (void)lib().api->SSL_shutdown(ssl);
            tcp.shutdown();
        };
        Server server(std::move(plan));
        p::TlsStream s;
        std::vector<std::uint8_t> got;
        JAGE_CHECK(s.connect("localhost", server.port(), {}, kNetworkBudgetMs));
        const std::ptrdiff_t end = read_out(s, got);
        JAGE_CHECK(got == text && (orderly ? end == 0 : end < 0));
        std::uint8_t more[8];
        const std::ptrdiff_t again = s.recv_some(more);
        JAGE_CHECK(orderly ? again == 0 : again < 0 && !s.open() && !s.send_all(text));
        s.close();
        JAGE_CHECK(!s.open() && s.recv_some(more) < 0 && !s.send_all(text));
    }
    // before and within the handshake
    for (const bool silent : {true, false}) {
        Plan plan = plan_of(who);
        plan.instead = [&](p::TcpStream& tcp) {
            std::uint8_t hello[64];
            if (!silent) { (void)tcp.recv_some(hello); (void)tcp.send_all(std::string_view("\x16\x03\x03\x00\x40\x02", 6)); }
        };
        Server server(std::move(plan));
        const std::int64_t start = p::monotonic_ns();
        JAGE_CHECK(!reaches("localhost", server.port()));
        (void)jage::test::hang_guard("a server that hangs up in the handshake", seconds_since(start), 30.0, "s");
    }
    // plain text where a handshake belongs
    Plan plan = plan_of(who);
    plan.instead = [](p::TcpStream& tcp) { (void)tcp.send_all(std::string_view("HTTP/1.1 400 Bad Request\r\n\r\n")); std::uint8_t b[1]; (void)tcp.wait_readable(5000); (void)tcp.recv_some(b); };
    Server server(std::move(plan));
    JAGE_CHECK(!reaches("localhost", server.port()) && !reaches("localhost", server.port(), pinned({}, false)));
}

JAGE_TEST(tls_client, a_silent_server_and_one_that_stops_reading_end_at_the_timeout) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const Identity who = make({}, &root());
    std::atomic<bool> done{false};
    const auto hold = [&] { while (!done) p::sleep_ns(5'000'000); };
    Plan mute = plan_of(who);
    mute.instead = [&](p::TcpStream&) { hold(); };
    Server silent(std::move(mute));
    p::TlsStream s;
    std::int64_t start = p::monotonic_ns();
    JAGE_CHECK(!s.connect("localhost", silent.port(), {}, 400));
    double took = seconds_since(start);
    JAGE_CHECK(took >= 0.4);
    (void)jage::test::hang_guard("a handshake nobody answers within 0.4 s", took, 30.0, "s");
    Plan idle = plan_of(who);
    idle.after = [&](p::TcpStream&, ossl::Ssl*, Seen&) { hold(); };
    Server quiet(std::move(idle));
    JAGE_CHECK(s.connect("localhost", quiet.port(), {}, kNetworkBudgetMs));
    s.set_timeout(300);
    start = p::monotonic_ns();
    std::uint8_t b[16];
    JAGE_CHECK(s.recv_some(b) < 0);
    took = seconds_since(start);
    JAGE_CHECK(took >= 0.3 && !s.open() && s.recv_some(b) < 0 && !s.send_all(b));
    (void)jage::test::hang_guard("a read nobody answers within 0.3 s", took, 30.0, "s");
    JAGE_CHECK(s.connect("localhost", quiet.port(), {}, kNetworkBudgetMs));
    s.set_timeout(300);
    start = p::monotonic_ns();
    JAGE_CHECK(!s.send_all(payload(std::size_t{64} << 20, 3)) && !s.open());
    (void)jage::test::hang_guard("a send nobody reads within 0.3 s", seconds_since(start), 60.0, "s");
    done = true;
}

JAGE_TEST(tls_client, large_data_goes_both_ways_at_once_in_pieces_of_any_size) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const std::vector<std::uint8_t> sent = payload((std::size_t{3} << 20) + 4321, 11);
    for (const long version : {ossl::kTls12, ossl::kTls12 + 1}) {
        Plan plan = plan_of(make({}, &root()));
        plan.highest = version;
        Server server(std::move(plan));
        p::TlsStream s;
        JAGE_CHECK(s.connect("localhost", server.port(), {}, kNetworkBudgetMs));
        // one thread writes while the other reads
        std::atomic<bool> wrote{false};
        std::vector<std::uint8_t> back;
        {
            const jage::test::Thread writer([&] {
                std::size_t at = 0;
                bool ok = true;
                for (std::size_t n = 1; ok && at < sent.size(); n = n * 3 + 1) {
                    const std::size_t piece = std::min(n, sent.size() - at);
                    ok = s.send_all(std::span<const std::uint8_t>(sent).subspan(at, piece));
                    at += piece;
                }
                wrote = ok;
            });
            std::vector<std::uint8_t> piece(70001);
            for (std::size_t n = 1; back.size() < sent.size(); n = n % 70001 + 977) {
                const std::ptrdiff_t got = s.recv_some(std::span<std::uint8_t>(piece).first(std::min(n, piece.size())));
                if (got <= 0) break;
                back.insert(back.end(), piece.begin(), piece.begin() + got);
            }
        }
        JAGE_CHECK(wrote && back.size() == sent.size() && back == sent);
        s.close();
        const std::vector<Seen>& seen = server.finish();
        JAGE_CHECK(seen.size() == 1 && seen.front().bytes == sent.size() && seen.front().orderly && seen.front().version == version);
    }
}

// A session ticket of several records whose rest comes late: a send within it waits like the reader and nothing is lost.
JAGE_TEST(tls_client, a_send_within_half_a_protocol_message_waits_for_its_rest) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Plan plan = plan_of(make({}, &root()));
    plan.highest = ossl::kTls12 + 1;
    plan.large_tickets = true;
    std::atomic<bool> half{false};
    plan.after = [&](p::TcpStream& tcp, ossl::Ssl* ssl, Seen& seen) {
        const Lib& l = lib();
        const ossl::Api& api = *l.api;
        ossl::Bio* out = api.BIO_new(api.BIO_s_mem());  // the test sends the records itself
        l.SSL_set0_wbio(ssl, out);
        const auto written = [&] {
            std::vector<std::uint8_t> records(api.BIO_ctrl_pending(out));
            if (!records.empty()) (void)api.BIO_read(out, records.data(), static_cast<int>(records.size()));
            return records;
        };
        JAGE_CHECK(api.SSL_ctrl(ssl, kCtrlSetMaxSendFragment, 512, nullptr) == 1 && l.SSL_new_session_ticket(ssl) == 1 && api.SSL_do_handshake(ssl) == 1);
        const std::vector<std::uint8_t> ticket = written();
        const std::size_t first = ticket.size() > 5 ? std::size_t{5} + ticket[3] * std::size_t{256} + ticket[4] : 0;
        JAGE_CHECK(first > 0 && first < ticket.size());
        if (first == 0 || first >= ticket.size()) return;
        (void)tcp.send_all(std::span<const std::uint8_t>(ticket).first(first));
        half = true;
        p::sleep_ns(500'000'000);
        (void)tcp.send_all(std::span<const std::uint8_t>(ticket).subspan(first));
        std::vector<std::uint8_t> piece(4096);
        const std::ptrdiff_t n = read_some(ssl, piece, seen.orderly);
        piece.resize(static_cast<std::size_t>(n));
        seen.data = piece;
        (void)write_all(ssl, piece);
        (void)api.SSL_shutdown(ssl);
        (void)tcp.send_all(written());
    };
    Server server(std::move(plan));
    p::TlsStream s;
    JAGE_CHECK(s.connect("localhost", server.port(), {}, kNetworkBudgetMs));
    const std::vector<std::uint8_t> sent = payload(1000, 17);
    std::vector<std::uint8_t> back(sent.size());
    std::size_t got = 0;
    {
        const jage::test::Thread reader([&] {
            for (std::ptrdiff_t n = 1; n > 0 && got < back.size(); got += static_cast<std::size_t>(std::max<std::ptrdiff_t>(n, 0))) n = s.recv_some(std::span<std::uint8_t>(back).subspan(got));
        });
        const std::int64_t start = p::monotonic_ns();
        while (!half && seconds_since(start) < 30.0) p::sleep_ns(1'000'000);
        p::sleep_ns(100'000'000);  // the reader has taken the first record in
        JAGE_CHECK(s.send_all(sent) && s.open());
    }
    JAGE_CHECK(got == sent.size() && back == sent);
    s.close();
    const std::vector<Seen>& seen = server.finish();
    JAGE_CHECK(seen.size() == 1 && seen.front().data == sent);
}

// The peer reads late: closing right after the last send still brings it every byte and the closing record.
JAGE_TEST(tls_client, a_close_after_the_last_send_loses_nothing) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Plan plan = plan_of(make({}, &root()));
    plan.after = [](p::TcpStream&, ossl::Ssl* ssl, Seen& seen) {
        const std::vector<std::uint8_t> greeting = payload(20000, 5);  // what the client never reads
        (void)write_all(ssl, greeting);
        p::sleep_ns(300'000'000);
        std::vector<std::uint8_t> piece(4096);
        for (;;) {
            const std::ptrdiff_t n = read_some(ssl, piece, seen.orderly);
            if (n <= 0) break;
            seen.data.insert(seen.data.end(), piece.begin(), piece.begin() + n);
        }
    };
    Server server(std::move(plan));
    const std::vector<std::uint8_t> sent = payload(200000, 21);
    p::TlsStream s;
    JAGE_CHECK(s.connect("localhost", server.port(), {}, kNetworkBudgetMs) && s.send_all(sent));
    s.close();
    const std::vector<Seen>& seen = server.finish();
    JAGE_CHECK(seen.size() == 1 && seen.front().data == sent && seen.front().orderly);
}

JAGE_TEST(tls_client, several_workers_connect_at_once_and_a_moved_stream_goes_on) {
    if (!lib().ok) { JAGE_CHECK(false); return; }
    Server server(plan_of(make({}, &root()))), other(plan_of(make({}, nullptr)));
    constexpr int kWorkers = 8, kRounds = 4;
    std::atomic<int> good{0}, refused{0};
    {
        std::vector<std::unique_ptr<jage::test::Thread>> workers;
        for (int i = 0; i < kWorkers; ++i)
            workers.push_back(std::make_unique<jage::test::Thread>([&, i] {
                for (int k = 0; k < kRounds; ++k) {
                    if ((i + k) % 2 == 0) good += reaches("localhost", server.port()) ? 1 : 0;
                    else refused += reaches("localhost", other.port()) ? 0 : 1;
                }
            }));
    }
    JAGE_CHECK(good == kWorkers * kRounds / 2 && refused == kWorkers * kRounds / 2);
    p::TlsStream a;
    JAGE_CHECK(a.connect("localhost", server.port(), {}, kNetworkBudgetMs));
    p::TlsStream b = std::move(a);
    std::uint8_t byte[1] = {42};
    JAGE_CHECK(b.open() && b.send_all(byte));
    byte[0] = 0;
    JAGE_CHECK(b.recv_some(byte) == 1 && byte[0] == 42);
}

JAGE_TEST(tls_client, a_system_without_the_library_or_its_authorities_names_the_package) {
    std::string error;
    JAGE_CHECK(ossl::load("libjage-no-such-ssl.so.3", "libcrypto.so.3", error) == nullptr && error.find("has no OpenSSL 3") != std::string::npos && error.find("(libjage-no-such-ssl.so.3: ") != std::string::npos);
    JAGE_CHECK(ossl::load("libssl.so.3", "libjage-no-such-crypto.so.3", error) == nullptr && error.find("has no OpenSSL 3") != std::string::npos);
    // a library of that name without the functions
    JAGE_CHECK(ossl::load("libcrypto.so.3", "libcrypto.so.3", error) == nullptr && error.find("it lacks OPENSSL_init_ssl") != std::string::npos);
    JAGE_CHECK(ossl::load("libssl.so.3", "libc.so.6", error) == nullptr && error.find("it lacks X509_VERIFY_PARAM_set1_host") != std::string::npos);
    const jage::test::TempDir tmp("tls-authorities");
    const std::string empty = tmp.child("empty"), hashed = tmp.child("hashed"), other = tmp.child("other");
    JAGE_CHECK(p::create_directories(empty) && p::create_directories(hashed) && p::create_directories(other));
    JAGE_CHECK(p::write_text(p::join(hashed, "0a1b2c3d.0"), "x") && p::write_text(p::join(other, "README"), "x") && p::write_text(tmp.child("none.pem"), "") && p::write_text(tmp.child("all.pem"), "x"));
    const auto holds = [](const std::string& file, const std::string& folders) { return p::detail::holds_authorities(file, folders); };
    JAGE_CHECK(!holds("", "") && !holds(tmp.child("absent.pem"), empty) && !holds(tmp.child("none.pem"), other + ":" + tmp.child("absent")) && !holds(empty, ""));
    JAGE_CHECK(holds(tmp.child("all.pem"), "") && holds("", hashed) && holds("", empty + ":" + hashed));
    (void)root();
    JAGE_CHECK(!p::tls_missing().any());
    std::string file, folder;
    JAGE_CHECK(p::get_env("SSL_CERT_FILE", file) && p::get_env("SSL_CERT_DIR", folder) && p::set_env("SSL_CERT_FILE", tmp.child("absent.pem")) && p::set_env("SSL_CERT_DIR", empty));
    const p::TlsMissing lack = p::tls_missing();
    std::printf("    %s\n", lack.sentence().c_str());
    JAGE_CHECK(p::tls_available() && lack.any() && lack.what.find("no certificate authorities") != std::string::npos && lack.fix.find("ca-certificates") != std::string::npos);
    JAGE_CHECK(p::set_env("SSL_CERT_FILE", file) && p::set_env("SSL_CERT_DIR", folder) && !p::tls_missing().any());
}

// A system whose own settings allow old protocols: the client still speaks none below TLS 1.2, the control does.
JAGE_TEST(tls_floor, a_server_that_speaks_only_an_old_protocol_is_refused_whatever_the_system_allows) {
    if (maps_openssl()) { jage::test::skip("another test of this process has loaded OpenSSL"); return; }
    const jage::test::TempDir tmp("tls-floor");
    JAGE_CHECK(p::write_text(tmp.child("old.cnf"), "openssl_conf = conf\n[conf]\nssl_conf = ssl\n[ssl]\nsystem_default = low\n[low]\nMinProtocol = TLSv1\nCipherString = ALL:@SECLEVEL=0\n"));
    JAGE_CHECK(p::set_env("OPENSSL_CONF", tmp.child("old.cnf")));
    if (!lib().ok) { JAGE_CHECK(false); return; }
    const Lib& l = lib();
    const Identity who = make({}, &root());
    Plan plan = plan_of(who);
    plan.highest = kTls11;
    plan.every_cipher = true;
    Server old(std::move(plan)), current(plan_of(who));
    const auto control = [&](std::uint16_t port) {
        ossl::SslContext* ctx = l.api->SSL_CTX_new(l.api->TLS_client_method());
        ossl::Ssl* ssl = ctx != nullptr ? l.api->SSL_new(ctx) : nullptr;
        p::TcpStream tcp;
        int version = 0;
        if (ssl != nullptr && tcp.connect("127.0.0.1", port, kNetworkBudgetMs) && l.SSL_set_fd(ssl, static_cast<int>(tcp.native())) == 1 && l.SSL_connect(ssl) == 1) version = l.SSL_version(ssl);
        if (ssl != nullptr) l.api->SSL_free(ssl);
        if (ctx != nullptr) l.api->SSL_CTX_free(ctx);
        l.api->ERR_clear_error();
        return version;
    };
    JAGE_CHECK(control(old.port()) == kTls11);
    JAGE_CHECK(!reaches("localhost", old.port()) && !reaches("localhost", old.port(), pinned(who.pin)) && !reaches("localhost", old.port(), pinned({}, false)));
    JAGE_CHECK(reaches("localhost", current.port()));
}
