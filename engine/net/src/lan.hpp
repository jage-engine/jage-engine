#pragma once
#include <array>
#include <cstdint>
#include <span>

#include "cpace.hpp"
#include "jage/net/host.hpp"
#include "jage/net/token.hpp"

// The client side of the LAN protocol as functions of bytes (lan.cpp): what a beacon and a host's answers to a join carry.
namespace jage::net::lan_detail {

inline constexpr std::size_t kMaxName = 64;  // the longest game name a beacon carries; parse_beacon refuses a longer one
inline constexpr std::size_t kPaddedBytes = 1200;  // client messages outweigh every answer (a grant is 1117 bytes): no amplification

// A beacon of the build's protocol: the game's name, players and host id, and the game port it names; false for anything else.
[[nodiscard]] bool parse_beacon(std::span<const std::uint8_t> datagram, std::uint64_t protocol_id, LanGame& game, std::uint16_t& port);

// One join as the client sees it: `message` is the datagram to send now, first the hello, then the proof.
struct JoinState {
    std::uint64_t protocol_id = 0;
    LanGame game;
    cpace::Sid sid{};
    cpace::Party self;
    cpace::Point yb{};
    cpace::Isk isk{};
    bool shared = false;
    std::array<std::uint8_t, kPaddedBytes> message{};
};
enum class JoinReply : std::uint8_t { Ignored, Refused, Proof, Granted, Denied };
[[nodiscard]] bool start_join(JoinState& join, const LanGame& game, std::uint64_t protocol_id, std::uint32_t join_code);
[[nodiscard]] JoinReply join_reply(JoinState& join, std::span<const std::uint8_t> datagram, std::array<std::uint8_t, kConnectTokenBytes>& token);

}  // namespace jage::net::lan_detail
