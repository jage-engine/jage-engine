#pragma once
#include <string>

#include "jage/schema/schema.hpp"

namespace jage::schema {

// Empty when every field of the type has its bytes to itself, else which two share some (manual 03).
[[nodiscard]] std::string shared_bytes_issue(const Type& t);

}  // namespace jage::schema
