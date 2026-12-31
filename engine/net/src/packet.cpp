#include "packet.hpp"

#include <cstring>

#include "session.hpp"
#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::size_t kAdBytes = kVersionBytes + 8 + 1 + 4;

std::array<std::uint8_t, kAdBytes> packet_ad(std::uint64_t protocol_id, std::uint8_t prefix, std::uint32_t connection_id) noexcept {
    std::array<std::uint8_t, kAdBytes> ad{};
    std::memcpy(ad.data(), kProtocolVersion.data(), kVersionBytes);
    wire::store_le64(ad.data() + 16, protocol_id);
    ad[24] = prefix;
    wire::store_le32(ad.data() + 25, connection_id);
    return ad;
}

std::size_t sequence_bytes(std::uint64_t seq) noexcept {
    std::size_t n = 1;
    while (n < 8 && (seq >> (8 * n)) != 0) ++n;
    return n;
}

}  // namespace

bool parse_header(std::span<const std::uint8_t> datagram, Header& out) noexcept {
    if (datagram.size() < 1 + 4 + 1 + kTagBytes || datagram.size() > kMaxDatagram) return false;
    const std::uint8_t prefix = datagram[0];
    const std::uint8_t type = prefix & 0x0f;
    if ((prefix & 0x80) != 0 || type < static_cast<std::uint8_t>(PacketType::Denied) || type > static_cast<std::uint8_t>(PacketType::Payload)) return false;
    const std::size_t n = static_cast<std::size_t>((prefix >> 4) & 7) + 1;
    if (datagram.size() < 1 + 4 + n + kTagBytes) return false;
    wire::Reader r(datagram.subspan(1));
    std::uint64_t seq = 0;
    (void)r.u32(out.connection_id);
    (void)r.le(seq, n);
    out.type = static_cast<PacketType>(type);
    out.seq = seq;
    out.bytes = 1 + 4 + n;
    return true;
}

std::size_t seal_packet(PacketType type, std::uint32_t connection_id, std::uint64_t seq, const Key& key, std::uint64_t protocol_id,
                        std::span<const std::uint8_t> plain, std::span<std::uint8_t> out) noexcept {
    const std::size_t n = sequence_bytes(seq);
    const std::size_t total = 1 + 4 + n + plain.size() + kTagBytes;
    if (total > out.size() || total > kMaxDatagram) return 0;
    const auto prefix = static_cast<std::uint8_t>(static_cast<std::uint8_t>(type) | ((n - 1) << 4));
    wire::Writer w(out);
    w.u8(prefix);
    w.u32(connection_id);
    w.le(seq, n);
    const auto ad = packet_ad(protocol_id, prefix, connection_id);
    aead_seal(key, nonce_from_sequence(seq), ad, plain, out.subspan(w.size(), plain.size() + kTagBytes));
    return total;
}

Key session_key(const Key& token_key, std::uint64_t challenge) noexcept {
    std::uint8_t message[24] = {'j', 'a', 'g', 'e', '-', 'n', 'e', 't', ' ', 's', 'e', 's', 's', 'i', 'o', 'n'};
    wire::store_le64(message + 16, challenge);
    return hmac_sha256(token_key, message);
}

std::ptrdiff_t open_packet(const Header& header, std::span<const std::uint8_t> datagram, const Key& key, std::uint64_t protocol_id, std::span<std::uint8_t> plain) noexcept {
    const auto ad = packet_ad(protocol_id, datagram[0], header.connection_id);
    const std::span<const std::uint8_t> cipher = datagram.subspan(header.bytes);
    const std::size_t n = cipher.size() - kTagBytes;
    if (plain.size() < n) return -1;
    if (!aead_open(key, nonce_from_sequence(header.seq), ad, cipher, plain.first(n))) return -1;
    return static_cast<std::ptrdiff_t>(n);
}

}  // namespace jage::net
