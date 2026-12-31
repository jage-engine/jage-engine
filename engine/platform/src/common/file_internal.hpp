#pragma once
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace jage::platform::detail {

// One new folder that only its owner may enter, its parent there already; `taken`: something lies at the name, which stays as it is.
[[nodiscard]] bool create_private_directory(std::string_view path, bool& taken);
// The bytes of a pipe or a device to its end; empty for a path that is neither.
[[nodiscard]] std::optional<bool> read_stream(std::string_view path, std::vector<std::uint8_t>& out);

}  // namespace jage::platform::detail
