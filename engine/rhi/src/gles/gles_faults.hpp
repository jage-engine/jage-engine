// Faults a test asks of the OpenGL ES backend.
#pragma once

namespace jage::rhi::gles_faults {

// Pause the next graphics submit before replay until release_held_queue.
void hold_next_graphics_submit() noexcept;
void release_held_queue() noexcept;

}  // namespace jage::rhi::gles_faults
