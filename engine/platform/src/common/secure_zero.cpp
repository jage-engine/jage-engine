// Zeroing of secrets the optimiser keeps (manual 04, "Secrets on the command line"); its own file, since memset_s needs the macro first.
#if defined(__APPLE__)
#define __STDC_WANT_LIB_EXT1__ 1
#endif
#include <string.h>

#include <cstddef>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "jage/platform/secret.hpp"

namespace jage::platform {

void secure_zero(void* data, std::size_t size) noexcept {
    if (data == nullptr || size == 0) return;
#if defined(_WIN32)
    ::SecureZeroMemory(data, size);
#elif defined(__APPLE__)
    (void)::memset_s(data, size, 0, size);
#elif defined(__GLIBC__)
    ::explicit_bzero(data, size);
#else
    volatile unsigned char* p = static_cast<volatile unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) p[i] = 0;
#endif
}

void wipe(std::string& s) noexcept {
    secure_zero(s.data(), s.size());
    s.clear();
}

void wipe(std::vector<std::uint8_t>& v) noexcept {
    secure_zero(v.data(), v.size());
    v.clear();
}

WipeOnExit::~WipeOnExit() {
    if (string_ != nullptr) wipe(*string_);
    if (bytes_ != nullptr) wipe(*bytes_);
    secure_zero(raw_, size_);
}

}  // namespace jage::platform
