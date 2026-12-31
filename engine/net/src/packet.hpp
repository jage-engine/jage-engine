#pragma once
#include <array>
#include <cstdint>
#include <span>

#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"

namespace jage::net {

enum class PacketType : std::uint8_t { Request = 0, Denied = 1, Challenge = 2, Response = 3, Payload = 4 };
constexpr std::size_t kRequestBytes = 1 + kVersionBytes + 8 + 8 + 1 + 12 + kSealedPrivateBytes;
constexpr std::size_t kDatagramBuffer = 1500;

struct Header {
    PacketType type = PacketType::Request;
    std::uint32_t connection_id = 0;
    std::uint64_t seq = 0;
    std::size_t bytes = 0;  // header length before the ciphertext
};

// The receive side's replay protection: a window of the last 256 sequence numbers (netcode.io's scheme).
class ReplayWindow {
public:
    ReplayWindow() noexcept { received_.fill(~std::uint64_t{0}); }
    [[nodiscard]] bool seen(std::uint64_t seq) const noexcept {
        if (seq + received_.size() <= most_recent_) return true;
        const std::uint64_t slot = received_[seq % received_.size()];
        return slot != ~std::uint64_t{0} && slot >= seq;
    }
    void mark(std::uint64_t seq) noexcept {
        if (seq > most_recent_) most_recent_ = seq;
        received_[seq % received_.size()] = seq;
    }
private:
    std::uint64_t most_recent_ = 0;
    std::array<std::uint64_t, 256> received_{};
};

// [prefix: type | (sequence bytes - 1) << 4] [connection id u32] [sequence, 1 to 8 bytes LE] [ciphertext + tag]
[[nodiscard]] bool parse_header(std::span<const std::uint8_t> datagram, Header& out) noexcept;
[[nodiscard]] std::size_t seal_packet(PacketType type, std::uint32_t connection_id, std::uint64_t seq, const Key& key, std::uint64_t protocol_id,
                                      std::span<const std::uint8_t> plain, std::span<std::uint8_t> out) noexcept;
// The keys of one connection: HMAC-SHA256 of the token's key over a label and the server's challenge, new for every connect.
[[nodiscard]] Key session_key(const Key& token_key, std::uint64_t challenge) noexcept;
// Decrypts into `plain` (at least datagram.size() bytes); the plaintext size, or -1 when the tag does not verify.
[[nodiscard]] std::ptrdiff_t open_packet(const Header& header, std::span<const std::uint8_t> datagram, const Key& key, std::uint64_t protocol_id,
                                         std::span<std::uint8_t> plain) noexcept;

}  // namespace jage::net
