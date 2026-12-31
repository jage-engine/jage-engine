#pragma once
// The build's own device haptics backend (manual 04, "Device haptics"): one file per platform defines these.
#include <memory>
#include <string_view>

#include "jage/platform/haptics_backend.hpp"

namespace jage::platform::haptics::detail {

std::unique_ptr<SystemBackend> make_builtin_backend();
[[nodiscard]] std::string_view builtin_missing_reason() noexcept;  // why there is none; empty when there is one

}  // namespace jage::platform::haptics::detail
