// QUIC identities: a self-signed ECDSA P-256 certificate built here, or a PEM chain and key a CA issued.
#define JAGE_NET_WITH_QUIC 1
#include "../third_party.hpp"

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <cstring>
#include <string>

#include "jage/net/quic.hpp"
#include "x509.hpp"

namespace jage::net {
namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint8_t kOidEcdsaSha256[] = {0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
constexpr std::uint8_t kOidCommonName[] = {0x06, 0x03, 0x55, 0x04, 0x03};
constexpr std::uint8_t kSpkiPrefix[] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x08,
                                        0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04};
// "no certificate authority", critical: Chrome takes no certificate without extensions, pinned or not
constexpr std::uint8_t kExtensions[] = {0xa3, 0x10, 0x30, 0x0e, 0x30, 0x0c, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x02, 0x30, 0x00};

void append(Bytes& out, std::span<const std::uint8_t> b) { out.insert(out.end(), b.begin(), b.end()); }

Bytes tlv(std::uint8_t tag, std::span<const std::uint8_t> content) {
    Bytes out{tag};
    const std::size_t n = content.size();
    if (n < 0x80) {
        out.push_back(static_cast<std::uint8_t>(n));
    } else if (n < 0x100) {
        out.push_back(0x81);
        out.push_back(static_cast<std::uint8_t>(n));
    } else {
        out.push_back(0x82);
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    }
    append(out, content);
    return out;
}

Bytes sequence(std::initializer_list<Bytes> parts) {
    Bytes content;
    for (const Bytes& p : parts) append(content, p);
    return tlv(0x30, content);
}

Bytes integer(std::span<const std::uint8_t> big_endian) {
    std::size_t skip = 0;
    while (skip + 1 < big_endian.size() && big_endian[skip] == 0) ++skip;
    Bytes v;
    if ((big_endian[skip] & 0x80) != 0) v.push_back(0);
    append(v, big_endian.subspan(skip));
    return tlv(0x02, v);
}

// YYMMDDHHMMSSZ from Unix seconds (Howard Hinnant's days-to-civil)
Bytes utc_time(std::uint64_t unix) {
    const std::int64_t days = static_cast<std::int64_t>(unix / 86400), secs = static_cast<std::int64_t>(unix % 86400);
    const std::int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2 ? 1 : 0);
    char text[16];
    std::snprintf(text, sizeof text, "%02d%02d%02d%02d%02d%02dZ", static_cast<int>(y % 100), static_cast<int>(m), static_cast<int>(d), static_cast<int>(secs / 3600),
                  static_cast<int>(secs / 60 % 60), static_cast<int>(secs % 60));
    return tlv(0x17, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text), 13));
}

int sodium_rng(std::uint8_t* dest, unsigned size) {
    randombytes_buf(dest, size);
    return 1;
}

Bytes pem_blocks(std::string_view pem, std::string_view label, std::vector<Bytes>& all) {
    const std::string begin = "-----BEGIN " + std::string(label) + "-----", end = "-----END " + std::string(label) + "-----";
    std::size_t at = 0;
    while ((at = pem.find(begin, at)) != std::string_view::npos) {
        const std::size_t body = at + begin.size(), stop = pem.find(end, body);
        if (stop == std::string_view::npos) break;
        const std::string_view b64 = pem.substr(body, stop - body);
        Bytes der(b64.size());
        std::size_t n = 0;
        if (sodium_base642bin(der.data(), der.size(), b64.data(), b64.size(), " \r\n\t", &n, nullptr, sodium_base64_VARIANT_ORIGINAL) == 0) {
            der.resize(n);
            all.push_back(std::move(der));
        }
        at = stop + end.size();
    }
    return all.empty() ? Bytes{} : all.front();
}

}  // namespace

namespace x509 {

bool p256_public_key(std::span<const std::uint8_t> certificate, std::array<std::uint8_t, 64>& out) {
    const auto it = std::search(certificate.begin(), certificate.end(), std::begin(kSpkiPrefix), std::end(kSpkiPrefix));
    if (it == certificate.end() || certificate.end() - it < static_cast<std::ptrdiff_t>(sizeof kSpkiPrefix + 64)) return false;
    std::copy_n(it + sizeof kSpkiPrefix, 64, out.begin());
    return true;
}

bool signature_from_der(std::span<const std::uint8_t> der, std::array<std::uint8_t, 64>& out) {
    if (der.size() < 8 || der[0] != 0x30 || der[1] != der.size() - 2) return false;
    std::size_t at = 2;
    for (int part = 0; part < 2; ++part) {
        if (at + 2 > der.size() || der[at] != 0x02) return false;
        std::size_t n = der[at + 1];
        at += 2;
        if (n == 0 || at + n > der.size()) return false;
        std::size_t from = at;
        while (n > 32 && der[from] == 0) ++from, --n;
        if (n > 32) return false;
        std::uint8_t* dest = out.data() + 32 * part;
        std::memset(dest, 0, 32);
        std::memcpy(dest + 32 - n, der.data() + from, n);
        at = from + n;
    }
    return at == der.size();
}

std::vector<std::uint8_t> signature_to_der(const std::array<std::uint8_t, 64>& raw) {
    return sequence({integer(std::span<const std::uint8_t>(raw.data(), 32)), integer(std::span<const std::uint8_t>(raw.data() + 32, 32))});
}

void use_sodium_rng() noexcept { uECC_set_rng(&sodium_rng); }

}  // namespace x509

Mac QuicIdentity::leaf_sha256() const {
    Mac h{};
    if (!chain.empty()) crypto_hash_sha256(h.data(), chain.front().data(), chain.front().size());
    return h;
}

bool make_self_signed_identity(std::string_view common_name, std::uint32_t days, std::uint64_t now_unix, QuicIdentity& out) {
    if (sodium_init() < 0 || common_name.empty() || common_name.size() > 64 || days == 0) return false;
    x509::use_sodium_rng();
    std::array<std::uint8_t, 64> pub{};
    if (uECC_make_key(pub.data(), out.private_key.data(), uECC_secp256r1()) != 1) return false;
    std::array<std::uint8_t, 16> serial{};
    randombytes_buf(serial.data(), serial.size());
    serial[0] = static_cast<std::uint8_t>((serial[0] & 0x7f) | 0x01);
    const Bytes cn = tlv(0x0c, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(common_name.data()), common_name.size()));
    Bytes attribute(std::begin(kOidCommonName), std::end(kOidCommonName));
    append(attribute, cn);
    const Bytes name = sequence({tlv(0x31, tlv(0x30, attribute))});
    const std::uint64_t not_before = now_unix - 3600;  // an hour of clock skew, inside the total validity
    Bytes spki(std::begin(kSpkiPrefix), std::end(kSpkiPrefix));
    append(spki, pub);
    const Bytes algorithm = tlv(0x30, std::span<const std::uint8_t>(kOidEcdsaSha256));
    static constexpr std::uint8_t kVersion3[] = {0x02, 0x01, 0x02};
    const Bytes tbs = sequence({tlv(0xa0, kVersion3), integer(serial), algorithm, name, sequence({utc_time(not_before), utc_time(not_before + std::uint64_t{days} * 86400)}), name, spki, Bytes(std::begin(kExtensions), std::end(kExtensions))});
    std::array<std::uint8_t, 32> hash{};
    crypto_hash_sha256(hash.data(), tbs.data(), tbs.size());
    std::array<std::uint8_t, 64> sig{};
    if (uECC_sign(out.private_key.data(), hash.data(), 32, sig.data(), uECC_secp256r1()) != 1) return false;
    Bytes bits{0x00};
    append(bits, x509::signature_to_der(sig));
    out.chain = {sequence({tbs, algorithm, tlv(0x03, bits)})};
    return true;
}

bool load_pem_identity(std::string_view certificate_pem, std::string_view private_key_pem, QuicIdentity& out) {
    if (sodium_init() < 0) return false;
    std::vector<Bytes> chain, keys;
    (void)pem_blocks(certificate_pem, "CERTIFICATE", chain);
    (void)pem_blocks(private_key_pem, "EC PRIVATE KEY", keys);
    (void)pem_blocks(private_key_pem, "PRIVATE KEY", keys);
    if (chain.empty() || keys.empty()) return false;
    static constexpr std::uint8_t kSec1Key[] = {0x02, 0x01, 0x01, 0x04, 0x20};  // ECPrivateKey version 1, the 32-byte OCTET STRING
    const Bytes& key = keys.front();
    const auto it = std::search(key.begin(), key.end(), std::begin(kSec1Key), std::end(kSec1Key));
    if (it == key.end() || key.end() - it < static_cast<std::ptrdiff_t>(sizeof kSec1Key + 32)) return false;
    std::copy_n(it + sizeof kSec1Key, 32, out.private_key.begin());
    std::array<std::uint8_t, 64> from_key{}, from_cert{};
    if (uECC_compute_public_key(out.private_key.data(), from_key.data(), uECC_secp256r1()) != 1 || !x509::p256_public_key(chain.front(), from_cert) || from_key != from_cert) {
        sodium_memzero(out.private_key.data(), out.private_key.size());
        return false;
    }
    out.chain = std::move(chain);
    return true;
}

}  // namespace jage::net
