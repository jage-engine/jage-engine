#pragma once
// libsodium, picotls, micro-ecc and ngtcp2 come in through -I (searched before system directories, so the pins win), quiet here.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push, 0)
#pragma warning(disable : 4576)  // picotls.h's inline functions use C compound literals
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#endif

#include <sodium.h>
#if defined(JAGE_NET_WITH_QUIC)
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_picotls.h>
#include <picotls.h>
#include <picotls/minicrypto.h>
#include "quic/shim/picotls/openssl.h"
#include <uECC.h>
#if defined(_WIN32)
// picotls.h pulls in its wincompat.h, whose macros would erase __attribute__ in every header after it (the intrinsics among them)
#undef __attribute__
#undef ssize_t
#undef strcasecmp
#undef gettimeofday
#endif
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
