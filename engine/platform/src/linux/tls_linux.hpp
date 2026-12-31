#pragma once
// Inside of the Linux TLS client that its tests look at.
#include <string>

#include "openssl_api.hpp"

namespace jage::platform::detail {

// The packages that hold libssl.so.3, for a sentence a person can follow.
inline constexpr const char* kOpenSslPackages = "install the package libssl3 (Debian, Ubuntu), openssl-libs (Fedora to 44), openssl3-libs (Fedora from 45 on), openssl-3 (Arch) or libopenssl3 (openSUSE)";
inline constexpr const char* kAuthorityPackages = "install the package ca-certificates (ca-certificates-mozilla on openSUSE)";

// How a certificate has to name its server: a wildcard only as a whole label, the subject's common name never.
inline constexpr unsigned kNameRules = openssl::kCheckNoPartialWildcards | openssl::kCheckNeverSubject;

// Whether the file or a folder of certificate authorities that OpenSSL reads by default holds one; `folders` is separated by colons.
[[nodiscard]] bool holds_authorities(const std::string& file, const std::string& folders);
[[nodiscard]] bool authorities_present(const openssl::Api& api);

}  // namespace jage::platform::detail
