// QUIC's ciphers on libsodium: minicrypto's AES takes 22 us a block and its ChaCha20-Poly1305 six times libsodium's time.
#include <sodium.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "picotls.h"
#include "picotls/minicrypto.h"
#include "picotls/openssl.h"

extern "C" {
#include "modes.h"
#include "prp.h"
}

namespace {
constexpr std::size_t kIvBytes = 12, kTagBytes = 16;
static_assert(crypto_ipcrypt_BYTES == PTLS_AES_BLOCK_SIZE && crypto_ipcrypt_KEYBYTES == PTLS_AES128_KEY_SIZE);

// libsodium's encryption of an address is AES-128 of its 16 bytes
void aes128_block(void* key, const std::uint8_t* in, std::uint8_t* out) { crypto_ipcrypt_encrypt(out, in, static_cast<const unsigned char*>(key)); }
const cf_prp g_aes128{PTLS_AES_BLOCK_SIZE, &aes128_block, nullptr};

template <std::size_t Key>
struct Aead {
    ptls_aead_context_t super;
    std::uint8_t key[Key];
    std::uint8_t iv[kIvBytes];
};
using Aes128Gcm = Aead<PTLS_AES128_KEY_SIZE>;
using ChaChaPoly = Aead<PTLS_CHACHA20_KEY_SIZE>;

struct Nonce {
    std::uint8_t bytes[kIvBytes];
    template <typename C>
    Nonce(const C& c, std::uint64_t seq) { ptls_aead__build_iv(c.super.algo, bytes, c.iv, seq); }
};

void aes128gcm_seal(ptls_aead_context_t* ctx, void* output, ptls_iovec_t* input, std::size_t count, std::uint64_t seq, const void* aad, std::size_t aad_bytes) {
    auto& c = *reinterpret_cast<Aes128Gcm*>(ctx);
    const Nonce nonce(c, seq);
    cf_gcm_ctx gcm;
    cf_gcm_encrypt_init(&g_aes128, c.key, &gcm, static_cast<const std::uint8_t*>(aad), aad_bytes, nonce.bytes, kIvBytes);
    auto* out = static_cast<std::uint8_t*>(output);
    for (std::size_t i = 0; i < count; out += input[i].len, ++i) cf_gcm_encrypt_update(&gcm, input[i].base, input[i].len, out);
    cf_gcm_encrypt_final(&gcm, out, kTagBytes);
}
std::size_t aes128gcm_open(ptls_aead_context_t* ctx, void* output, const void* input, std::size_t bytes, std::uint64_t seq, const void* aad, std::size_t aad_bytes) {
    auto& c = *reinterpret_cast<Aes128Gcm*>(ctx);
    if (bytes < kTagBytes) return SIZE_MAX;
    const Nonce nonce(c, seq);
    const auto* in = static_cast<const std::uint8_t*>(input);
    const std::size_t text = bytes - kTagBytes;
    if (cf_gcm_decrypt(&g_aes128, c.key, in, text, static_cast<const std::uint8_t*>(aad), aad_bytes, nonce.bytes, kIvBytes, in + text, kTagBytes, static_cast<std::uint8_t*>(output)) != 0) return SIZE_MAX;
    return text;
}

void chacha_seal(ptls_aead_context_t* ctx, void* output, ptls_iovec_t* input, std::size_t count, std::uint64_t seq, const void* aad, std::size_t aad_bytes) {
    auto& c = *reinterpret_cast<ChaChaPoly*>(ctx);
    const Nonce nonce(c, seq);
    auto* out = static_cast<std::uint8_t*>(output);
    const std::uint8_t* text = count == 1 ? input[0].base : out;
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < count; bytes += input[i].len, ++i)
        if (count != 1 && input[i].len != 0) std::memmove(out + bytes, input[i].base, input[i].len);
    (void)crypto_aead_chacha20poly1305_ietf_encrypt(out, nullptr, text, bytes, static_cast<const unsigned char*>(aad), aad_bytes, nullptr, nonce.bytes, c.key);
}
std::size_t chacha_open(ptls_aead_context_t* ctx, void* output, const void* input, std::size_t bytes, std::uint64_t seq, const void* aad, std::size_t aad_bytes) {
    auto& c = *reinterpret_cast<ChaChaPoly*>(ctx);
    if (bytes < kTagBytes) return SIZE_MAX;
    const Nonce nonce(c, seq);
    unsigned long long text = 0;
    const int rc = crypto_aead_chacha20poly1305_ietf_decrypt(static_cast<unsigned char*>(output), &text, nullptr, static_cast<const unsigned char*>(input), bytes,
                                                             static_cast<const unsigned char*>(aad), aad_bytes, nonce.bytes, c.key);
    return rc == 0 ? static_cast<std::size_t>(text) : SIZE_MAX;
}

template <typename C, auto Seal, auto Open>
int aead_setup(ptls_aead_context_t* ctx, int encrypts, const void* key, const void* iv) {
    auto& c = *reinterpret_cast<C*>(ctx);
    ctx->dispose_crypto = [](ptls_aead_context_t* p) { auto& d = *reinterpret_cast<C*>(p); sodium_memzero(d.key, sizeof(d.key)); sodium_memzero(d.iv, sizeof(d.iv)); };
    ctx->do_get_iv = [](ptls_aead_context_t* p, void* out) { std::memcpy(out, reinterpret_cast<C*>(p)->iv, kIvBytes); };
    ctx->do_set_iv = [](ptls_aead_context_t* p, const void* in) { std::memcpy(reinterpret_cast<C*>(p)->iv, in, kIvBytes); };
    ctx->do_encrypt_init = nullptr;
    ctx->do_encrypt_update = nullptr;
    ctx->do_encrypt_final = nullptr;
    ctx->do_encrypt = encrypts != 0 ? &ptls_aead__do_encrypt : nullptr;
    ctx->do_encrypt_v = encrypts != 0 ? Seal : nullptr;
    ctx->do_decrypt = encrypts != 0 ? nullptr : Open;
    std::memcpy(c.key, key, sizeof(c.key));
    std::memcpy(c.iv, iv, sizeof(c.iv));
    return 0;
}

// The masks of header protection: AES-128 of the packet's sample, or ChaCha20 with the sample as its block number and nonce.
template <std::size_t Key>
struct Mask {
    ptls_cipher_context_t super;
    std::uint8_t key[Key];
    std::uint8_t sample[16];
};
using AesMask = Mask<PTLS_AES128_KEY_SIZE>;
using ChaChaMask = Mask<PTLS_CHACHA20_KEY_SIZE>;

template <typename M, auto Init, auto Transform>
int mask_setup(ptls_cipher_context_t* ctx, int, const void* key) {
    ctx->do_dispose = [](ptls_cipher_context_t* p) { sodium_memzero(reinterpret_cast<M*>(p)->key, sizeof(M::key)); };
    ctx->do_init = Init;
    ctx->do_transform = Transform;
    std::memcpy(reinterpret_cast<M*>(ctx)->key, key, sizeof(M::key));
    return 0;
}
void aes_mask_init(ptls_cipher_context_t*, const void*) {}
void aes_mask(ptls_cipher_context_t* ctx, void* output, const void* input, std::size_t) {
    aes128_block(reinterpret_cast<AesMask*>(ctx)->key, static_cast<const std::uint8_t*>(input), static_cast<std::uint8_t*>(output));
}
void chacha_mask_init(ptls_cipher_context_t* ctx, const void* sample) { std::memcpy(reinterpret_cast<ChaChaMask*>(ctx)->sample, sample, 16); }
void chacha_mask(ptls_cipher_context_t* ctx, void* output, const void* input, std::size_t bytes) {
    const auto& c = *reinterpret_cast<ChaChaMask*>(ctx);
    const std::uint32_t block = std::uint32_t{c.sample[0]} | std::uint32_t{c.sample[1]} << 8 | std::uint32_t{c.sample[2]} << 16 | std::uint32_t{c.sample[3]} << 24;
    (void)crypto_stream_chacha20_ietf_xor_ic(static_cast<unsigned char*>(output), static_cast<const unsigned char*>(input), bytes, c.sample + 4, block, c.key);
}
}  // namespace

// the types are const: in C++ the definitions need extern for external linkage
extern "C" {
extern ptls_cipher_algorithm_t jage_ptls_aes128ecb = {"AES128-ECB", PTLS_AES128_KEY_SIZE, PTLS_AES_BLOCK_SIZE, 0, sizeof(AesMask), &mask_setup<AesMask, &aes_mask_init, &aes_mask>};
extern ptls_cipher_algorithm_t jage_ptls_chacha20 = {"CHACHA20", PTLS_CHACHA20_KEY_SIZE, 1, PTLS_CHACHA20_IV_SIZE, sizeof(ChaChaMask), &mask_setup<ChaChaMask, &chacha_mask_init, &chacha_mask>};
extern ptls_aead_algorithm_t jage_ptls_aes128gcm = {"AES128-GCM", PTLS_AESGCM_CONFIDENTIALITY_LIMIT, PTLS_AESGCM_INTEGRITY_LIMIT, nullptr, &jage_ptls_aes128ecb,
    PTLS_AES128_KEY_SIZE, kIvBytes, kTagBytes, {PTLS_TLS12_AESGCM_FIXED_IV_SIZE, PTLS_TLS12_AESGCM_RECORD_IV_SIZE}, 0, 0, sizeof(Aes128Gcm), &aead_setup<Aes128Gcm, &aes128gcm_seal, &aes128gcm_open>};
extern ptls_aead_algorithm_t jage_ptls_chacha20poly1305 = {"CHACHA20-POLY1305", PTLS_CHACHA20POLY1305_CONFIDENTIALITY_LIMIT, PTLS_CHACHA20POLY1305_INTEGRITY_LIMIT, &jage_ptls_chacha20, nullptr,
    PTLS_CHACHA20_KEY_SIZE, kIvBytes, kTagBytes, {PTLS_TLS12_CHACHAPOLY_FIXED_IV_SIZE, PTLS_TLS12_CHACHAPOLY_RECORD_IV_SIZE}, 0, 0, sizeof(ChaChaPoly), &aead_setup<ChaChaPoly, &chacha_seal, &chacha_open>};
extern ptls_cipher_suite_t jage_ptls_aes128gcmsha256 = {PTLS_CIPHER_SUITE_AES_128_GCM_SHA256, &jage_ptls_aes128gcm, &ptls_minicrypto_sha256, PTLS_CIPHER_SUITE_NAME_AES_128_GCM_SHA256};
extern ptls_cipher_suite_t jage_ptls_chacha20poly1305sha256 = {PTLS_CIPHER_SUITE_CHACHA20_POLY1305_SHA256, &jage_ptls_chacha20poly1305, &ptls_minicrypto_sha256, PTLS_CIPHER_SUITE_NAME_CHACHA20_POLY1305_SHA256};
// what a server agrees on: a packet anybody forges costs AES-128-GCM in portable C twenty times as much
ptls_cipher_suite_t* jage_ptls_server_suites[] = {&jage_ptls_chacha20poly1305sha256, nullptr};
}
