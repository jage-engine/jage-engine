#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace jage::core {

// SHA-256 for content addressing (derivation keys, cache entries, determinism checks). Own code,
// no dependency; the hex form is what cache paths and the manifest carry.
struct Sha256 {
    std::array<std::uint8_t, 32> bytes{};
    [[nodiscard]] std::string hex() const;
    [[nodiscard]] bool operator==(const Sha256&) const noexcept = default;
};
[[nodiscard]] Sha256 sha256(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] Sha256 sha256(std::string_view text) noexcept;

// HMAC-SHA256 (RFC 2104) for request signing, and a comparison whose time does not depend on where the inputs differ.
[[nodiscard]] Sha256 hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) noexcept;
[[nodiscard]] inline Sha256 hmac_sha256(std::string_view key, std::string_view message) noexcept {
    return hmac_sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(key.data()), key.size()), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(message.data()), message.size()));
}
[[nodiscard]] bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

// The block function in use: "armv8" (the SHA2 instructions), "sha-ni" (x86, checked at run time) or "portable".
[[nodiscard]] const char* sha256_backend() noexcept;
// The portable block function alone, whatever the CPU offers: the reference the instruction paths are tested against.
[[nodiscard]] Sha256 sha256_portable(std::span<const std::uint8_t> data) noexcept;

class Sha256Stream {
public:
    Sha256Stream() noexcept;
    void update(std::span<const std::uint8_t> data) noexcept;
    void update(std::string_view text) noexcept { update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }
    [[nodiscard]] Sha256 finish() noexcept;
    friend Sha256 sha256_portable(std::span<const std::uint8_t> data) noexcept;
private:
    void blocks(const std::uint8_t* p, std::size_t count) noexcept;
    std::uint32_t h_[8];
    std::uint8_t buf_[64];
    std::size_t buffered_ = 0;
    std::uint64_t total_ = 0;
    bool portable_ = false;
};

}  // namespace jage::core
