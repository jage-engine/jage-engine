#include "openssl_api.hpp"

#include <atomic>
#include <mutex>

namespace jage::platform::openssl {
namespace {

template <typename Fn>
bool bind(const Library& library, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(library.symbol(name));
    return out != nullptr;
}

}  // namespace

std::unique_ptr<Api> load(const char* ssl_name, const char* crypto_name, std::string& error) {
    auto a = std::make_unique<Api>();
    std::string why;
    if (!a->crypto.open(crypto_name, why) || !a->ssl.open(ssl_name, why)) {
        error = "this system has no OpenSSL 3, which JAGE takes for https (" + why + ")";
        return nullptr;
    }
    const char* missing = nullptr;
#define JAGE_OPENSSL_BIND(result, name, parameters) if (missing == nullptr && !bind(a->ssl, #name, a->name)) missing = #name;
    JAGE_OPENSSL_SSL_FUNCTIONS(JAGE_OPENSSL_BIND)
#undef JAGE_OPENSSL_BIND
#define JAGE_OPENSSL_BIND(result, name, parameters) if (missing == nullptr && !bind(a->crypto, #name, a->name)) missing = #name;
    JAGE_OPENSSL_CRYPTO_FUNCTIONS(JAGE_OPENSSL_BIND)
#undef JAGE_OPENSSL_BIND
    if (missing != nullptr) {
        error = std::string("the OpenSSL of this system is not a complete OpenSSL 3, which JAGE takes for https: it lacks ") + missing;
        return nullptr;
    }
    if (a->OPENSSL_init_ssl(kInitNoAtExit, nullptr) != 1) {
        a->ERR_clear_error();
        error = "the OpenSSL 3 of this system, which JAGE takes for https, does not start";
        // its state may be half made: the libraries stay mapped
        (void)a.release();
        return nullptr;
    }
    return a;
}

const Api* api(std::string* error) {
    static std::atomic<const Api*> kept{nullptr};
    if (const Api* a = kept.load(std::memory_order_acquire)) return a;
    static std::mutex m;
    const std::lock_guard<std::mutex> lock(m);
    if (const Api* a = kept.load(std::memory_order_relaxed)) return a;
    std::string why;
    // only a success is kept: a person may install the package while the program runs
    const Api* made = load("libssl.so.3", "libcrypto.so.3", why).release();
    if (made == nullptr && error != nullptr) *error = std::move(why);
    kept.store(made, std::memory_order_release);
    return made;
}

}  // namespace jage::platform::openssl
