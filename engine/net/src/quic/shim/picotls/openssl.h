/* ngtcp2's picotls crypto backend names the OpenSSL backend's algorithms: these are ours on libsodium (ciphers.cpp), SHA-256 is minicrypto's. */
#ifndef JAGE_PICOTLS_OPENSSL_SHIM_H
#define JAGE_PICOTLS_OPENSSL_SHIM_H
#include <sodium.h>
#include "picotls/minicrypto.h"
#ifdef __cplusplus
extern "C" {
#endif
extern ptls_cipher_algorithm_t jage_ptls_aes128ecb, jage_ptls_chacha20;
extern ptls_aead_algorithm_t jage_ptls_aes128gcm, jage_ptls_chacha20poly1305;
extern ptls_cipher_suite_t jage_ptls_aes128gcmsha256, jage_ptls_chacha20poly1305sha256;
extern ptls_cipher_suite_t *jage_ptls_server_suites[];
#ifdef __cplusplus
}
#endif
#define ptls_openssl_aes128gcm jage_ptls_aes128gcm
#define ptls_openssl_aes256gcm ptls_minicrypto_aes256gcm  /* named by ngtcp2, in no list of suites */
#define ptls_openssl_chacha20poly1305 jage_ptls_chacha20poly1305
#define ptls_openssl_aes128ecb jage_ptls_aes128ecb
#define ptls_openssl_aes256ecb ptls_minicrypto_aes256ecb
#define ptls_openssl_chacha20 jage_ptls_chacha20
#define ptls_openssl_sha256 ptls_minicrypto_sha256
#define ptls_openssl_random_bytes randombytes_buf
#define PTLS_OPENSSL_HAVE_CHACHA20_POLY1305 1
#endif
