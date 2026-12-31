#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/net/link.hpp"

namespace jage::net {

// The host of an authority "name[:port]" or "[v6][:port]", without a trailing dot.
[[nodiscard]] std::string_view authority_host(std::string_view authority) noexcept;
// Whether the authority's host is one of `hosts` (ASCII case apart); an empty list takes any.
[[nodiscard]] bool host_listed(const std::vector<std::string>& hosts, std::string_view authority) noexcept;
[[nodiscard]] bool equal_names(std::string_view a, std::string_view b) noexcept;  // ASCII case apart
// An IPv4 address mapped into IPv6 as itself, any other unchanged.
[[nodiscard]] jage::net::Address unmapped(const jage::net::Address& a) noexcept;
// The one source an address counts as in a limit: without its port, an IPv4 address mapped into IPv6 as itself, an IPv6 one by its /64 network.
[[nodiscard]] jage::net::Address source_of(jage::net::Address a) noexcept;
// The last entry of X-Forwarded-For, the one the nearest proxy wrote, port 0 unless it names one; false when it is no numeric address.
[[nodiscard]] bool forwarded_address(std::string_view header, jage::net::Address& out) noexcept;

}  // namespace jage::net
