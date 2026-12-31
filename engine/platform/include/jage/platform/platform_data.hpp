#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::platform {

// Data a platform port gives the desktop tools (manual chapter 04, "Platform data"): JSON objects from the files
// JAGE_PLATFORM_DATA names (separated like PATH), read once on first use, never in a frame.
void add_platform_data(core::json::Value document);  // a tool's or a test's own, searched after the files
// The member `key` of the object `section` in the first document that has one; null when none does.
[[nodiscard]] const core::json::Value* platform_data_member(std::string_view section, std::string_view key);
[[nodiscard]] std::string platform_data_text(std::string_view section, std::string_view key);  // its string, else empty
[[nodiscard]] std::vector<std::string> platform_data_keys(std::string_view section);  // the members of `section` over all documents, first seen first

}  // namespace jage::platform
