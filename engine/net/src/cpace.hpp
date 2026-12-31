#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

// CPace on ristretto255 with SHA-512 (draft-irtf-cfrg-cpace), composed from libsodium's ristretto255 and hash primitives.
namespace jage::net::cpace {

using Point = std::array<std::uint8_t, 32>;
using Scalar = std::array<std::uint8_t, 32>;
using Sid = std::array<std::uint8_t, 16>;
using Isk = std::array<std::uint8_t, 64>;

struct Party {
    Scalar y{};  // secret
    Point Y{};   // sent to the peer
};

// The generator from the password-related string (the join code), the channel identifier and the session id, a random y and Y = y g.
[[nodiscard]] bool start(std::string_view prs, std::span<const std::uint8_t> ci, const Sid& sid, Party& out);
[[nodiscard]] bool start_with_scalar(std::string_view prs, std::span<const std::uint8_t> ci, const Sid& sid, const Scalar& y, Party& out);  // test vectors
// ISK = H(lv(DSI "_ISK", sid, K) || lv(Ya, ADa) || lv(Yb, ADb)), K = y * peer; false for an invalid or identity point.
[[nodiscard]] bool finish(const Party& self, const Point& peer, const Sid& sid, const Point& initiator, std::span<const std::uint8_t> ad_initiator, const Point& responder,
                          std::span<const std::uint8_t> ad_responder, Isk& out);

}  // namespace jage::net::cpace
