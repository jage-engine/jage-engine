#pragma once
// The build's own gallery and share sheet backend (manual 04, "Gallery and share sheet"): one file per platform defines these.
#include <memory>
#include <string_view>

#include "jage/platform/share_backend.hpp"

namespace jage::platform::share::detail {

std::unique_ptr<SystemBackend> make_builtin_backend();
[[nodiscard]] std::string_view builtin_missing_reason() noexcept;  // why there is none; empty when there is one

}  // namespace jage::platform::share::detail
