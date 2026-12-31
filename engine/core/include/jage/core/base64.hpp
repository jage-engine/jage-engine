#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::core {

// RFC 4648 base64 with padding; the reader also takes the URL-safe alphabet, missing padding and line ends.
[[nodiscard]] std::string base64_encode(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool base64_decode(std::string_view text, std::vector<std::uint8_t>& out);

}  // namespace jage::core
