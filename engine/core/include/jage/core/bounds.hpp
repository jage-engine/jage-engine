#pragma once

#include <type_traits>

namespace jage::core {

// Does the remaining span hold count elements of each bytes?
template <typename S>
    requires std::is_unsigned_v<S>
[[nodiscard]] constexpr bool in_bounds(S size, S at, S count, S each = 1) noexcept {
    return at <= size && each != 0 && count <= (size - at) / each;
}

}  // namespace jage::core
