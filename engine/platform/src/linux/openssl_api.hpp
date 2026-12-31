#pragma once
// OpenSSL 3 as the TLS client uses it: opaque types and the functions loaded at run time, no header of it (manual 04, "TLS on Linux").
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "jage/platform/library.hpp"

namespace jage::platform::openssl {

struct Ssl;
struct SslContext;
struct SslMethod;
struct Bio;
struct BioMethod;
struct Certificate;  // X509
struct VerifyParam;  // X509_VERIFY_PARAM

// The library's own names and values; each page is docs.openssl.org/3.0/man3/<page>.
constexpr std::uint64_t kInitNoAtExit = 0x00080000;       // OPENSSL_init_crypto: worker threads may still be in a call at exit
constexpr int kCtrlSetTlsExtHostName = 55;                // SSL_set_tlsext_host_name, with the type TLSEXT_NAMETYPE_host_name
constexpr long kNameTypeHostName = 0;
constexpr int kCtrlSetMinProtoVersion = 123;              // SSL_CTX_set_min_proto_version
constexpr int kCtrlGetMinProtoVersion = 130;              // SSL_CTX_get_min_proto_version
constexpr long kTls12 = 0x0303;
constexpr std::uint64_t kOpNoRenegotiation = std::uint64_t{1} << 30;  // SSL_CTX_set_options
constexpr int kVerifyNone = 0, kVerifyPeer = 1;           // SSL_CTX_set_verify
constexpr long kVerifyOk = 0;                             // SSL_get_verify_result: X509_V_OK
constexpr unsigned kCheckNoPartialWildcards = 0x4;        // X509_check_host
constexpr unsigned kCheckNeverSubject = 0x20;
constexpr int kErrorNone = 0, kErrorWantRead = 2, kErrorZeroReturn = 6;  // SSL_get_error
constexpr int kBioSetMemEofReturn = 130;                  // BIO_s_mem: BIO_set_mem_eof_return
constexpr int kVersionText = 0;                           // OpenSSL_version: OPENSSL_VERSION

using VerifyCallback = int (*)(int, void*);

// X(result, name, parameters)
#define JAGE_OPENSSL_SSL_FUNCTIONS(X)                                                     \
    X(int, OPENSSL_init_ssl, (std::uint64_t, const void*))                                \
    X(const SslMethod*, TLS_client_method, ())                                            \
    X(SslContext*, SSL_CTX_new, (const SslMethod*))                                       \
    X(void, SSL_CTX_free, (SslContext*))                                                  \
    X(long, SSL_CTX_ctrl, (SslContext*, int, long, void*))                                \
    X(std::uint64_t, SSL_CTX_set_options, (SslContext*, std::uint64_t))                   \
    X(int, SSL_CTX_set_default_verify_paths, (SslContext*))                               \
    X(Ssl*, SSL_new, (SslContext*))                                                       \
    X(void, SSL_free, (Ssl*))                                                             \
    X(long, SSL_ctrl, (Ssl*, int, long, void*))                                           \
    X(void, SSL_set_verify, (Ssl*, int, VerifyCallback))                                  \
    X(VerifyParam*, SSL_get0_param, (Ssl*))                                               \
    X(void, SSL_set_bio, (Ssl*, Bio*, Bio*))                                              \
    X(void, SSL_set_connect_state, (Ssl*))                                                \
    X(int, SSL_do_handshake, (Ssl*))                                                      \
    X(int, SSL_read_ex, (Ssl*, void*, std::size_t, std::size_t*))                         \
    X(int, SSL_write_ex, (Ssl*, const void*, std::size_t, std::size_t*))                  \
    X(int, SSL_shutdown, (Ssl*))                                                          \
    X(int, SSL_get_error, (const Ssl*, int))                                              \
    X(long, SSL_get_verify_result, (const Ssl*))                                          \
    X(Certificate*, SSL_get1_peer_certificate, (const Ssl*))

#define JAGE_OPENSSL_CRYPTO_FUNCTIONS(X)                                                  \
    X(int, X509_VERIFY_PARAM_set1_host, (VerifyParam*, const char*, std::size_t))         \
    X(int, X509_VERIFY_PARAM_set1_ip, (VerifyParam*, const unsigned char*, std::size_t))  \
    X(void, X509_VERIFY_PARAM_set_hostflags, (VerifyParam*, unsigned))                    \
    X(void, X509_free, (Certificate*))                                                    \
    X(int, i2d_X509, (const Certificate*, unsigned char**))                               \
    X(const char*, X509_get_default_cert_file, ())                                        \
    X(const char*, X509_get_default_cert_dir, ())                                         \
    X(const char*, X509_get_default_cert_file_env, ())                                    \
    X(const char*, X509_get_default_cert_dir_env, ())                                     \
    X(Bio*, BIO_new, (const BioMethod*))                                                  \
    X(const BioMethod*, BIO_s_mem, ())                                                    \
    X(int, BIO_free, (Bio*))                                                              \
    X(long, BIO_ctrl, (Bio*, int, long, void*))                                           \
    X(std::size_t, BIO_ctrl_pending, (Bio*))                                              \
    X(int, BIO_read, (Bio*, void*, int))                                                  \
    X(int, BIO_write, (Bio*, const void*, int))                                           \
    X(const char*, OpenSSL_version, (int))                                                \
    X(void, ERR_clear_error, ())

struct Api {
#define JAGE_OPENSSL_MEMBER(result, name, parameters) result (*name) parameters = nullptr;
    JAGE_OPENSSL_SSL_FUNCTIONS(JAGE_OPENSSL_MEMBER)
    JAGE_OPENSSL_CRYPTO_FUNCTIONS(JAGE_OPENSSL_MEMBER)
#undef JAGE_OPENSSL_MEMBER
    Library crypto, ssl;
};

// Loads both libraries, looks each function up once and starts them; nullptr with a plain sentence in `error` when one is missing.
[[nodiscard]] std::unique_ptr<Api> load(const char* ssl_name, const char* crypto_name, std::string& error);

// The system's libssl.so.3, loaded on the first call and kept until the process ends; nullptr while it cannot be loaded, `error` says why.
[[nodiscard]] const Api* api(std::string* error = nullptr);

}  // namespace jage::platform::openssl
