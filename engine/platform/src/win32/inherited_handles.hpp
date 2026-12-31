#pragma once
// The handles a holder hands to the children this process starts next, beside their standard handles (manual 04, "Process trees").

namespace jage::platform::detail {

void hand_to_children(void* handle, bool on) noexcept;

}  // namespace jage::platform::detail
