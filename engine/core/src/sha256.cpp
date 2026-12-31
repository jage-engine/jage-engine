#include "jage/core/sha256.hpp"

#include <cstring>

#if (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_FEATURE_SHA2)
#include <arm_neon.h>
#define JAGE_SHA256_ARMV8 1
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#if defined(__clang__)
// clang-cl's immintrin.h leaves out what /arch does not enable
#include <smmintrin.h>
#include <tmmintrin.h>
#include <shaintrin.h>
#endif
#else
#include <cpuid.h>
#endif
#define JAGE_SHA256_SHANI 1
#endif

namespace jage::core {
namespace {
constexpr std::uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
constexpr std::uint32_t rotr(std::uint32_t x, int n) noexcept { return (x >> n) | (x << (32 - n)); }

void block_portable(std::uint32_t* state, const std::uint8_t* p) noexcept {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = static_cast<std::uint32_t>(p[i * 4]) << 24 | static_cast<std::uint32_t>(p[i * 4 + 1]) << 16 | static_cast<std::uint32_t>(p[i * 4 + 2]) << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + S1 + ch + K[i] + w[i];
        const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

#if defined(JAGE_SHA256_ARMV8)
// 16 groups of four rounds; the state is ABCD and EFGH as the instructions take it.
void blocks_armv8(std::uint32_t* h, const std::uint8_t* p, std::size_t count) noexcept {
    uint32x4_t abcd = vld1q_u32(h), efgh = vld1q_u32(h + 4);
    for (; count > 0; --count, p += 64) {
        const uint32x4_t abcd0 = abcd, efgh0 = efgh;
        uint32x4_t msg[4];
        for (int j = 0; j < 4; ++j) msg[j] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * j)));
        for (int i = 0; i < 16; ++i) {
            const uint32x4_t wk = vaddq_u32(msg[i & 3], vld1q_u32(K + 4 * i));
            const uint32x4_t prev = abcd;
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, prev, wk);
            if (i < 12) msg[i & 3] = vsha256su1q_u32(vsha256su0q_u32(msg[i & 3], msg[(i + 1) & 3]), msg[(i + 2) & 3], msg[(i + 3) & 3]);
        }
        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }
    vst1q_u32(h, abcd);
    vst1q_u32(h + 4, efgh);
}
#endif

#if defined(JAGE_SHA256_SHANI)
#if defined(__clang__) || defined(__GNUC__)
#define JAGE_SHANI_TARGET __attribute__((target("sha,sse4.1,ssse3")))
#else
#define JAGE_SHANI_TARGET
#endif
inline const __m128i* m128_in(const void* p) noexcept { return static_cast<const __m128i*>(p); }
inline __m128i* m128_out(void* p) noexcept { return static_cast<__m128i*>(p); }
// The same 16 groups; SHA-NI keeps the state as ABEF and CDGH.
JAGE_SHANI_TARGET void blocks_shani(std::uint32_t* h, const std::uint8_t* p, std::size_t count) noexcept {
    const __m128i mask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i tmp = _mm_shuffle_epi32(_mm_loadu_si128(m128_in(h)), 0xB1);
    __m128i cdgh = _mm_shuffle_epi32(_mm_loadu_si128(m128_in(h + 4)), 0x1B);
    __m128i abef = _mm_alignr_epi8(tmp, cdgh, 8);
    cdgh = _mm_blend_epi16(cdgh, tmp, 0xF0);
    for (; count > 0; --count, p += 64) {
        const __m128i abef0 = abef, cdgh0 = cdgh;
        __m128i msg[4];
        for (int j = 0; j < 4; ++j) msg[j] = _mm_shuffle_epi8(_mm_loadu_si128(m128_in(p + 16 * j)), mask);
        for (int i = 0; i < 16; ++i) {
            __m128i wk = _mm_add_epi32(msg[i & 3], _mm_loadu_si128(m128_in(K + 4 * i)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk);
            wk = _mm_shuffle_epi32(wk, 0x0E);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, wk);
            if (i < 12) {
                __m128i w = _mm_sha256msg1_epu32(msg[i & 3], msg[(i + 1) & 3]);
                w = _mm_add_epi32(w, _mm_alignr_epi8(msg[(i + 3) & 3], msg[(i + 2) & 3], 4));
                msg[i & 3] = _mm_sha256msg2_epu32(w, msg[(i + 3) & 3]);
            }
        }
        abef = _mm_add_epi32(abef, abef0);
        cdgh = _mm_add_epi32(cdgh, cdgh0);
    }
    tmp = _mm_shuffle_epi32(abef, 0x1B);
    cdgh = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128(m128_out(h), _mm_blend_epi16(tmp, cdgh, 0xF0));
    _mm_storeu_si128(m128_out(h + 4), _mm_alignr_epi8(cdgh, tmp, 8));
}

bool cpu_has_shani() noexcept {
    unsigned regs1[4] = {}, regs7[4] = {};
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuidex(r, 1, 0);
    for (int i = 0; i < 4; ++i) regs1[i] = static_cast<unsigned>(r[i]);
    __cpuidex(r, 7, 0);
    for (int i = 0; i < 4; ++i) regs7[i] = static_cast<unsigned>(r[i]);
#else
    if (__get_cpuid_max(0, nullptr) < 7) return false;
    __get_cpuid(1, &regs1[0], &regs1[1], &regs1[2], &regs1[3]);
    __get_cpuid_count(7, 0, &regs7[0], &regs7[1], &regs7[2], &regs7[3]);
#endif
    const bool ssse3 = ((regs1[2] >> 9) & 1u) != 0, sse41 = ((regs1[2] >> 19) & 1u) != 0, sha = ((regs7[1] >> 29) & 1u) != 0;
    return ssse3 && sse41 && sha;
}
#endif

enum class Backend { Portable, Armv8, ShaNi };

Backend detect() noexcept {
#if defined(JAGE_SHA256_ARMV8)
    return Backend::Armv8;
#elif defined(JAGE_SHA256_SHANI)
    return cpu_has_shani() ? Backend::ShaNi : Backend::Portable;
#else
    return Backend::Portable;
#endif
}

Backend backend() noexcept {
    static const Backend b = detect();
    return b;
}

}  // namespace

const char* sha256_backend() noexcept {
    switch (backend()) {
        case Backend::Armv8: return "armv8";
        case Backend::ShaNi: return "sha-ni";
        case Backend::Portable: break;
    }
    return "portable";
}

Sha256Stream::Sha256Stream() noexcept : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, buf_{} {}

void Sha256Stream::blocks(const std::uint8_t* p, std::size_t count) noexcept {
    [[maybe_unused]] const Backend b = portable_ ? Backend::Portable : backend();
#if defined(JAGE_SHA256_ARMV8)
    if (b == Backend::Armv8) { blocks_armv8(h_, p, count); return; }
#endif
#if defined(JAGE_SHA256_SHANI)
    if (b == Backend::ShaNi) { blocks_shani(h_, p, count); return; }
#endif
    for (; count > 0; --count, p += 64) block_portable(h_, p);
}

void Sha256Stream::update(std::span<const std::uint8_t> data) noexcept {
    total_ += data.size();
    std::size_t i = 0;
    if (buffered_ > 0) {
        while (buffered_ < 64 && i < data.size()) buf_[buffered_++] = data[i++];
        if (buffered_ == 64) { blocks(buf_, 1); buffered_ = 0; }
    }
    const std::size_t whole = (data.size() - i) / 64;
    if (whole > 0) { blocks(data.data() + i, whole); i += whole * 64; }
    while (i < data.size()) buf_[buffered_++] = data[i++];
}

Sha256 Sha256Stream::finish() noexcept {
    const std::uint64_t bits = total_ * 8;
    std::uint8_t pad[72] = {0x80};
    const std::size_t pad_len = (buffered_ < 56 ? 56 - buffered_ : 120 - buffered_);
    update(std::span<const std::uint8_t>(pad, pad_len));
    std::uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    update(std::span<const std::uint8_t>(len, 8));
    Sha256 out;
    for (int i = 0; i < 8; ++i) { out.bytes[static_cast<std::size_t>(i) * 4] = static_cast<std::uint8_t>(h_[i] >> 24); out.bytes[static_cast<std::size_t>(i) * 4 + 1] = static_cast<std::uint8_t>(h_[i] >> 16); out.bytes[static_cast<std::size_t>(i) * 4 + 2] = static_cast<std::uint8_t>(h_[i] >> 8); out.bytes[static_cast<std::size_t>(i) * 4 + 3] = static_cast<std::uint8_t>(h_[i]); }
    return out;
}

std::string Sha256::hex() const {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s(64, '0');
    for (std::size_t i = 0; i < 32; ++i) { s[i * 2] = digits[bytes[i] >> 4]; s[i * 2 + 1] = digits[bytes[i] & 15]; }
    return s;
}
Sha256 sha256(std::span<const std::uint8_t> data) noexcept { Sha256Stream s; s.update(data); return s.finish(); }
Sha256 sha256(std::string_view text) noexcept { Sha256Stream s; s.update(text); return s.finish(); }
Sha256 sha256_portable(std::span<const std::uint8_t> data) noexcept { Sha256Stream s; s.portable_ = true; s.update(data); return s.finish(); }

Sha256 hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) noexcept {
    std::uint8_t block[64] = {};
    if (key.size() > 64) { const Sha256 k = sha256(key); std::memcpy(block, k.bytes.data(), 32); }
    else if (!key.empty()) std::memcpy(block, key.data(), key.size());
    std::uint8_t ipad[64], opad[64];
    for (std::size_t i = 0; i < 64; ++i) { ipad[i] = static_cast<std::uint8_t>(block[i] ^ 0x36); opad[i] = static_cast<std::uint8_t>(block[i] ^ 0x5c); }
    Sha256Stream inner;
    inner.update(std::span<const std::uint8_t>(ipad, 64));
    inner.update(message);
    const Sha256 inner_hash = inner.finish();
    Sha256Stream outer;
    outer.update(std::span<const std::uint8_t>(opad, 64));
    outer.update(std::span<const std::uint8_t>(inner_hash.bytes.data(), 32));
    return outer.finish();
}

bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    std::uint8_t diff = static_cast<std::uint8_t>(a.size() != b.size());
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) diff = static_cast<std::uint8_t>(diff | (a[i] ^ b[i]));
    return diff == 0;
}

}  // namespace jage::core
