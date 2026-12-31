#include "cpace.hpp"

#include <vector>

#include "third_party.hpp"

namespace jage::net::cpace {
namespace {

constexpr std::string_view kDsi = "CPaceRistretto255";
constexpr std::size_t kHashBlock = 128;  // SHA-512's input block, H.s_in_bytes

void leb128(std::vector<std::uint8_t>& out, std::size_t n) {
    do {
        std::uint8_t b = static_cast<std::uint8_t>(n & 0x7f);
        n >>= 7;
        if (n != 0) b |= 0x80;
        out.push_back(b);
    } while (n != 0);
}

void lv(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> data) {
    leb128(out, data.size());
    out.insert(out.end(), data.begin(), data.end());
}

std::span<const std::uint8_t> bytes(std::string_view s) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); }

std::size_t lv_size(std::size_t n) {
    std::vector<std::uint8_t> v;
    leb128(v, n);
    return v.size() + n;
}

bool generator(std::string_view prs, std::span<const std::uint8_t> ci, const Sid& sid, Point& g) {
    // generator_string = lv_cat(DSI, PRS, zero_bytes(len_zpad), CI, sid), len_zpad = max(0, s_in_bytes - 1 - lv(PRS) - lv(DSI))
    const std::size_t used = lv_size(prs.size()) + lv_size(kDsi.size()) + 1;
    const std::size_t zpad = kHashBlock > used ? kHashBlock - used : 0;
    std::vector<std::uint8_t> s;
    lv(s, bytes(kDsi));
    lv(s, bytes(prs));
    lv(s, std::vector<std::uint8_t>(zpad, 0));
    lv(s, ci);
    lv(s, sid);
    std::array<std::uint8_t, 64> h{};
    crypto_hash_sha512(h.data(), s.data(), s.size());
    sodium_memzero(s.data(), s.size());
    return crypto_core_ristretto255_from_hash(g.data(), h.data()) == 0;
}

}  // namespace

bool start_with_scalar(std::string_view prs, std::span<const std::uint8_t> ci, const Sid& sid, const Scalar& y, Party& out) {
    if (sodium_init() < 0) return false;
    Point g{};
    if (!generator(prs, ci, sid, g)) return false;
    out.y = y;
    return crypto_scalarmult_ristretto255(out.Y.data(), out.y.data(), g.data()) == 0;
}

bool start(std::string_view prs, std::span<const std::uint8_t> ci, const Sid& sid, Party& out) {
    if (sodium_init() < 0) return false;
    Scalar y{};
    crypto_core_ristretto255_scalar_random(y.data());
    const bool ok = start_with_scalar(prs, ci, sid, y, out);
    sodium_memzero(y.data(), y.size());
    return ok;
}

bool finish(const Party& self, const Point& peer, const Sid& sid, const Point& initiator, std::span<const std::uint8_t> ad_initiator, const Point& responder,
            std::span<const std::uint8_t> ad_responder, Isk& out) {
    if (crypto_core_ristretto255_is_valid_point(peer.data()) != 1) return false;
    Point k{};
    if (crypto_scalarmult_ristretto255(k.data(), self.y.data(), peer.data()) != 0) return false;  // the identity is refused
    std::vector<std::uint8_t> s;
    lv(s, bytes("CPaceRistretto255_ISK"));
    lv(s, sid);
    lv(s, k);
    lv(s, initiator);
    lv(s, ad_initiator);
    lv(s, responder);
    lv(s, ad_responder);
    crypto_hash_sha512(out.data(), s.data(), s.size());
    sodium_memzero(k.data(), k.size());
    sodium_memzero(s.data(), s.size());
    return true;
}

}  // namespace jage::net::cpace
