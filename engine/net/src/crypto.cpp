#include "jage/net/crypto.hpp"

#include "third_party.hpp"

#include <algorithm>
#include <cstring>

#include "wire.hpp"

namespace jage::net {
namespace {

// sodium_init picks implementations and seeds nothing we rely on; once per process, thread-safe.
void ensure_sodium() noexcept {
    static const bool ready = sodium_init() >= 0;
    (void)ready;
}

}  // namespace

void aead_seal(const Key& key, const Nonce& nonce, std::span<const std::uint8_t> ad, std::span<const std::uint8_t> plaintext, std::span<std::uint8_t> out) noexcept {
    ensure_sodium();
    unsigned long long mac_bytes = 0;
    crypto_aead_chacha20poly1305_ietf_encrypt_detached(out.data(), out.data() + plaintext.size(), &mac_bytes, plaintext.data(), plaintext.size(), ad.data(), ad.size(),
                                                       nullptr, nonce.data(), key.data());
}

bool aead_open(const Key& key, const Nonce& nonce, std::span<const std::uint8_t> ad, std::span<const std::uint8_t> ciphertext, std::span<std::uint8_t> out) noexcept {
    ensure_sodium();
    if (ciphertext.size() < kTagBytes) return false;
    const std::size_t n = ciphertext.size() - kTagBytes;
    if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(out.data(), nullptr, ciphertext.data(), n, ciphertext.data() + n, ad.data(), ad.size(), nonce.data(), key.data()) != 0) {
        if (!out.empty()) sodium_memzero(out.data(), std::min(out.size(), n));
        return false;
    }
    return true;
}

Nonce nonce_from_sequence(std::uint64_t sequence) noexcept {
    Nonce n{};
    wire::store_le64(n.data() + 4, sequence);
    return n;
}

void poly1305(const std::uint8_t key[32], std::span<const std::uint8_t> message, std::uint8_t tag[16]) noexcept {
    ensure_sodium();
    crypto_onetimeauth_poly1305(tag, message.data(), message.size(), key);
}

bool x25519(std::uint8_t out[32], const std::uint8_t scalar[32], const std::uint8_t point[32]) noexcept {
    ensure_sodium();
    return (point != nullptr ? crypto_scalarmult_curve25519(out, scalar, point) : crypto_scalarmult_curve25519_base(out, scalar)) == 0;
}

Mac hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) noexcept {
    ensure_sodium();
    crypto_auth_hmacsha256_state state;
    crypto_auth_hmacsha256_init(&state, key.data(), key.size());
    crypto_auth_hmacsha256_update(&state, message.data(), message.size());
    Mac mac{};
    crypto_auth_hmacsha256_final(&state, mac.data());
    sodium_memzero(&state, sizeof state);
    return mac;
}

bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    ensure_sodium();
    return a.size() == b.size() && (a.empty() || sodium_memcmp(a.data(), b.data(), a.size()) == 0);
}

void random_bytes(std::span<std::uint8_t> out) noexcept {
    ensure_sodium();
    if (!out.empty()) randombytes_buf(out.data(), out.size());
}

std::uint64_t random_u64() noexcept {
    std::array<std::uint8_t, 8> b{};
    random_bytes(b);
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < b.size(); ++i) v |= std::uint64_t{b[i]} << (8 * i);
    return v;
}

}  // namespace jage::net
