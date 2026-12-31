// Non-Apple fallback for per-path backup exclusion attributes.
#include "jage/platform/file.hpp"

namespace jage::platform {

bool set_excluded_from_backup(std::string_view path, bool) { return !path.empty(); }
bool is_excluded_from_backup(std::string_view) { return false; }
bool bundle_has_storage_attributes() noexcept { return false; }
bool apply_bundle_storage_attributes(std::string_view, std::string_view, std::string_view) { return true; }

}  // namespace jage::platform
