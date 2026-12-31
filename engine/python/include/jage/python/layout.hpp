#pragma once
#include <cstdint>

#include "jage/schema/schema.hpp"

namespace jage::python {

// FNV-1a 64 over everything the generated conversions depend on; checked at import.
[[nodiscard]] std::uint64_t layout_hash(const schema::Type& t) noexcept;

}  // namespace jage::python
