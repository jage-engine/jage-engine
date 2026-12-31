// Faults a test asks of the UI's images: a decode that does not finish, or one that takes long.
#pragma once

#include <cstdint>

namespace jage::scripting::bindings::ui_faults {

// While on, every image decode started stays pending; turned off, a held decode runs at the next resolve of its image.
void hold_image_decodes(bool on) noexcept;
[[nodiscard]] bool image_decodes_held() noexcept;
// Every image decode sleeps `ms` before it reads its file; 0 cancels.
void delay_image_decodes(std::uint32_t ms) noexcept;
[[nodiscard]] std::uint32_t image_decode_delay() noexcept;

}  // namespace jage::scripting::bindings::ui_faults
