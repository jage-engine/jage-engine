#pragma once
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>

#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/test.hpp"

namespace jage::test {

[[nodiscard]] inline bool require_udp() {
#if defined(__EMSCRIPTEN__)
    skip("a web page cannot open UDP sockets");
    return false;
#else
    return true;
#endif
}

// The longest a test waits for a loopback answer: the shared runner holds loopback traffic for up to about 11 s (manual 02).
inline constexpr int kNetworkBudgetMs = 60000;
inline constexpr std::int64_t kNetworkBudgetNs = std::int64_t{kNetworkBudgetMs} * 1'000'000;
inline constexpr std::uint32_t kNetworkBudgetSeconds = kNetworkBudgetMs / 1000;

// The time of an end that runs while its peer stands: a second further for each packet it hears, `ahead` of the real one. So a keep-alive
// thread the machine holds up costs the test real time and no connection, and one that never speaks still loses it.
template <class Packets, class Update>
bool hears(int packets, std::int64_t& ahead, const Packets& count, const Update& update) {
    for (; packets > 0; --packets) {
        const std::uint64_t before = count();
        const std::int64_t end = platform::monotonic_ns() + kNetworkBudgetNs;
        for (; count() == before; platform::sleep_ns(2'000'000)) {
            if (platform::monotonic_ns() > end) return false;
            update();
        }
        for (int i = 0; i < 4; ++i) {
            ahead += 250'000'000;
            update();
        }
    }
    return true;
}

// While it lives, a system that keeps its certificate authorities in files (Linux) has none; elsewhere it changes nothing.
class NoAuthorities {
public:
    explicit NoAuthorities(const std::string& absent) {
        for (Kept& k : kept_) {
            k.had = platform::get_env(k.name, k.value);
            check(platform::set_env(k.name, absent), "the authorities' place is set");
        }
    }
    ~NoAuthorities() {
        for (const Kept& k : kept_) (void)(k.had ? platform::set_env(k.name, k.value) : platform::unset_env(k.name));
    }
    NoAuthorities(const NoAuthorities&) = delete;
    NoAuthorities& operator=(const NoAuthorities&) = delete;

private:
    struct Kept {
        const char* name;
        std::string value{};
        bool had = false;
    };
    Kept kept_[2] = {{"SSL_CERT_FILE"}, {"SSL_CERT_DIR"}};
};

// True where a TLS listener can store its key. In a session that cannot (manual 28, "TLS key on Windows") checks that a listener refuses
// `bundle` with exactly its line, prints that line and the skip line and returns false.
[[nodiscard]] inline bool tls_keys_storable(std::span<const std::uint8_t> bundle) {
    if (platform::tls_session_stores_user_keys()) return true;
    platform::TlsListener listener;
    std::string error;
    check(!listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && error == platform::kTlsNoUserKeysRefusal, "a TLS listener refuses with the session's line");
    std::printf("    the TLS listener did not start: %s\n", error.c_str());
    std::printf("    skipped: %s\n", std::string(platform::kTlsNoUserKeys).c_str());
    return false;
}

}  // namespace jage::test
