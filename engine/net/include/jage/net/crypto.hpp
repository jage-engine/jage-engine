#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

// The transport's cryptography on libsodium (manual 25): ChaCha20-Poly1305 (RFC 8439), X25519 (RFC 7748), HMAC-SHA256, randomness.
namespace jage::net {

using Key = std::array<std::uint8_t, 32>;
using Nonce = std::array<std::uint8_t, 12>;
using Mac = std::array<std::uint8_t, 32>;
constexpr std::size_t kTagBytes = 16;

// AEAD_CHACHA20_POLY1305: `out` holds plaintext.size() + 16 bytes; in place is allowed.
void aead_seal(const Key& key, const Nonce& nonce, std::span<const std::uint8_t> ad, std::span<const std::uint8_t> plaintext, std::span<std::uint8_t> out) noexcept;
// `out` holds ciphertext.size() - 16 bytes; false (and `out` zeroed) when the tag does not verify.
[[nodiscard]] bool aead_open(const Key& key, const Nonce& nonce, std::span<const std::uint8_t> ad, std::span<const std::uint8_t> ciphertext, std::span<std::uint8_t> out) noexcept;
[[nodiscard]] Nonce nonce_from_sequence(std::uint64_t sequence) noexcept;  // 4 zero bytes, the sequence little-endian

void poly1305(const std::uint8_t key[32], std::span<const std::uint8_t> message, std::uint8_t tag[16]) noexcept;  // the one-time authenticator alone

// X25519 scalar multiplication, with the base point when `point` is null; false for a low-order point (an all-zero result).
[[nodiscard]] bool x25519(std::uint8_t out[32], const std::uint8_t scalar[32], const std::uint8_t point[32] = nullptr) noexcept;

[[nodiscard]] Mac hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) noexcept;
[[nodiscard]] bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

// The random source of keys, nonces, challenges and sequence starts: libsodium's (the system generator).
void random_bytes(std::span<std::uint8_t> out) noexcept;
[[nodiscard]] std::uint64_t random_u64() noexcept;

}  // namespace jage::net
