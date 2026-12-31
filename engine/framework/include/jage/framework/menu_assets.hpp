#pragma once
#include "jage/ui/document.hpp"

namespace jage::framework {
[[nodiscard]] std::string_view menu_asset(std::string_view path);
bool menu_terms(jage::text::LocalizationManager& language);
}  // namespace jage::framework
