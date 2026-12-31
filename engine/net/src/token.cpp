#include "jage/net/token.hpp"

#include <cstring>

#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::size_t kAdBytes = kVersionBytes + 8 + 8 + 1;

std::array<std::uint8_t, kAdBytes> token_ad(std::uint64_t protocol_id, std::uint64_t expire_unix, std::uint8_t key_id) noexcept {
    std::array<std::uint8_t, kAdBytes> ad{};
    std::memcpy(ad.data(), kProtocolVersion.data(), kVersionBytes);
    wire::store_le64(ad.data() + 16, protocol_id);
    wire::store_le64(ad.data() + 24, expire_unix);
    ad[32] = key_id;
    return ad;
}

bool write_servers(wire::Writer& w, std::span<const Address> servers) {
    w.u8(static_cast<std::uint8_t>(servers.size()));
    for (std::size_t i = 0; i < kMaxTokenServers; ++i) {
        std::uint8_t a[kAddressBytes] = {};
        if (i < servers.size()) write_address(a, servers[i]);
        w.bytes(a);
    }
    return w.ok();
}

bool read_servers(wire::Reader& r, std::array<Address, kMaxTokenServers>& servers, std::uint8_t& count) {
    if (!r.u8(count) || count == 0 || count > kMaxTokenServers) return false;
    for (std::size_t i = 0; i < kMaxTokenServers; ++i) {
        std::span<const std::uint8_t> a;
        if (!r.bytes(a, kAddressBytes)) return false;
        if (i < count && !read_address(a.data(), servers[i])) return false;
    }
    return true;
}

}  // namespace

void write_address(std::uint8_t* out, const Address& a) noexcept {
    out[0] = static_cast<std::uint8_t>(a.kind);
    std::memcpy(out + 1, a.bytes.data(), 16);
    out[17] = static_cast<std::uint8_t>(a.port);
    out[18] = static_cast<std::uint8_t>(a.port >> 8);
}

bool read_address(const std::uint8_t* in, Address& out) noexcept {
    if (in[0] < 1 || in[0] > 3) return false;
    out.kind = static_cast<Address::Kind>(in[0]);
    std::memcpy(out.bytes.data(), in + 1, 16);
    out.port = static_cast<std::uint16_t>(in[17] | (in[18] << 8));
    return true;
}

// three identities of the longest subject end just before it
constexpr std::size_t kClaimAt = kUserDataBytes - 4;
static_assert(21 + 3 * (9 + 68) <= kClaimAt);

void write_claims(const TokenClaims& c, std::span<std::uint8_t, kUserDataBytes> d) noexcept {
    std::memset(d.data(), 0, d.size());
    wire::store_le64(d.data(), c.account);
    wire::store_le64(d.data() + 8, c.character);
    wire::store_le32(d.data() + 16, c.flags);
    std::size_t at = 21;
    for (const auto& entry : c.identities) {
        if (!entry.provider) continue;
        std::size_t n = 0;
        while (n < entry.subject.size() && entry.subject[n]) ++n;
        if (!n || n == entry.subject.size()) continue;
        wire::store_le64(d.data() + at, entry.provider);
        d[at + 8] = static_cast<std::uint8_t>(n);
        std::memcpy(d.data() + at + 9, entry.subject.data(), n);
        at += 9 + n;
        ++d[20];
    }
    wire::store_le32(d.data() + kClaimAt, c.claim);
}

TokenClaims read_claims(std::span<const std::uint8_t> d) noexcept {
    TokenClaims c;
    if (d.size() < 20) return c;
    c.account = std::uint64_t{wire::load_le32(d.data())} | std::uint64_t{wire::load_le32(d.data() + 4)} << 32;
    c.character = std::uint64_t{wire::load_le32(d.data() + 8)} | std::uint64_t{wire::load_le32(d.data() + 12)} << 32;
    c.flags = wire::load_le32(d.data() + 16);
    if (d.size() == kUserDataBytes) c.claim = wire::load_le32(d.data() + kClaimAt);
    if (d.size() < 21 || d[20] > c.identities.size()) return c;
    std::size_t at = 21;
    for (std::size_t i = 0; i < d[20]; ++i) {
        if (at + 9 > d.size()) break;
        auto& entry = c.identities[i];
        const std::size_t n = d[at + 8];
        if (!n || n >= entry.subject.size() || at + 9 + n > d.size() || std::memchr(d.data() + at + 9, 0, n)) break;
        entry.provider = std::uint64_t{wire::load_le32(d.data() + at)} | std::uint64_t{wire::load_le32(d.data() + at + 4)} << 32;
        std::memcpy(entry.subject.data(), d.data() + at + 9, n);
        at += 9 + n;
    }
    return c;
}

bool issue_connect_token(const Key& token_key, const TokenRequest& request, std::span<std::uint8_t, kConnectTokenBytes> out) {
    TokenSecrets s;
    random_bytes(s.client_to_server);
    random_bytes(s.server_to_client);
    random_bytes(s.nonce);
    return issue_connect_token(token_key, request, s, out);
}

bool issue_connect_token(const Key& token_key, const TokenRequest& request, const TokenSecrets& secrets, std::span<std::uint8_t, kConnectTokenBytes> out) {
    if (request.servers.empty() || request.servers.size() > kMaxTokenServers || request.expire_seconds == 0 || request.timeout_seconds == 0) return false;
    for (const Address& a : request.servers) if (!a.valid()) return false;
    const Key& c2s = secrets.client_to_server;
    const Key& s2c = secrets.server_to_client;
    const Nonce& nonce = secrets.nonce;
    const std::uint64_t expire = request.now_unix + request.expire_seconds;

    std::array<std::uint8_t, kSealedPrivateBytes> sealed{};
    wire::Writer p(std::span<std::uint8_t>(sealed.data(), kPrivateTokenBytes));
    p.u64(request.client_id);
    p.u32(request.timeout_seconds);
    write_servers(p, request.servers);
    p.bytes(c2s);
    p.bytes(s2c);
    p.bytes(request.user_data);
    if (!p.ok()) return false;
    const auto ad = token_ad(request.protocol_id, expire, request.key_id);
    aead_seal(token_key, nonce, ad, std::span<const std::uint8_t>(sealed.data(), kPrivateTokenBytes), sealed);

    std::memset(out.data(), 0, out.size());
    wire::Writer w(out);
    w.bytes(kProtocolVersion);
    w.u64(request.protocol_id);
    w.u64(request.now_unix);
    w.u64(expire);
    w.u8(request.key_id);
    w.bytes(nonce);
    w.u32(request.timeout_seconds);
    write_servers(w, request.servers);
    w.bytes(c2s);
    w.bytes(s2c);
    w.bytes(sealed);
    return w.ok();
}

bool parse_connect_token(std::span<const std::uint8_t> bytes, ConnectToken& out) {
    if (bytes.size() != kConnectTokenBytes || std::memcmp(bytes.data(), kProtocolVersion.data(), kVersionBytes) != 0) return false;
    wire::Reader r(bytes.subspan(kVersionBytes));
    r.u64(out.protocol_id);
    r.u64(out.create_unix);
    r.u64(out.expire_unix);
    r.u8(out.key_id);
    r.copy(out.nonce);
    r.u32(out.timeout_seconds);
    if (!r.ok() || !read_servers(r, out.servers, out.server_count)) return false;
    r.copy(out.client_to_server);
    r.copy(out.server_to_client);
    r.copy(out.sealed);
    return r.ok() && out.timeout_seconds > 0 && out.expire_unix > out.create_unix;
}

bool open_private_token(const Key& token_key, std::uint64_t protocol_id, std::uint64_t expire_unix, std::uint8_t key_id, const Nonce& nonce,
                        std::span<const std::uint8_t, kSealedPrivateBytes> sealed, PrivateToken& out) {
    std::array<std::uint8_t, kPrivateTokenBytes> plain{};
    const auto ad = token_ad(protocol_id, expire_unix, key_id);
    if (!aead_open(token_key, nonce, ad, sealed, plain)) return false;
    wire::Reader r(plain);
    r.u64(out.client_id);
    r.u32(out.timeout_seconds);
    if (!r.ok() || !read_servers(r, out.servers, out.server_count)) return false;
    r.copy(out.client_to_server);
    r.copy(out.server_to_client);
    r.copy(out.user_data);
    return r.ok() && out.timeout_seconds > 0;
}

}  // namespace jage::net
