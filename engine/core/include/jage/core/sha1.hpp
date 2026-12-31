#pragma once
#include <array>
#include <cstdint>
#include <span>

namespace jage::core {

// SHA-1 (FIPS 180-4) for identifiers other tools give in it (a WebSocket accept key, a certificate's fingerprint); never for security.
[[nodiscard]] std::array<std::uint8_t, 20> sha1(std::span<const std::uint8_t> data) noexcept;

}  // namespace jage::core
