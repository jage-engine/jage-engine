#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <vector>

// The few X.509 and ECDSA encodings the QUIC identity needs: P-256 only.
namespace jage::net::x509 {

// The uncompressed P-256 point (X and Y, 64 bytes) of a certificate's SubjectPublicKeyInfo; false when it has none.
[[nodiscard]] bool p256_public_key(std::span<const std::uint8_t> certificate, std::array<std::uint8_t, 64>& out);
// An ECDSA-Sig-Value (DER SEQUENCE of r and s) as the 64-byte r || s that micro-ecc takes, and back.
[[nodiscard]] bool signature_from_der(std::span<const std::uint8_t> der, std::array<std::uint8_t, 64>& out);
[[nodiscard]] std::vector<std::uint8_t> signature_to_der(const std::array<std::uint8_t, 64>& raw);
// Sets micro-ecc's random source to libsodium's; called before every key generation or signature.
void use_sodium_rng() noexcept;

}  // namespace jage::net::x509
