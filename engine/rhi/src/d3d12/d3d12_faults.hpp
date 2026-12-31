// Faults a test asks of the D3D12 backend: a device that Windows removes under the running game, a description the runtime refuses.
#pragma once

#include <cstdint>

namespace jage::rhi::d3d12_faults {

// The `count`th submit from now, of any D3D12 device in the process, first removes its device (ID3D12Device5::RemoveDevice); 0 cancels.
// A device's creation reads JAGE_D3D12_REMOVE_AT_SUBMIT into the same count, for a whole process under test.
void remove_at_submit(std::uint64_t count) noexcept;
// The next graphics submit of any D3D12 device first waits on the GPU for a fence only release_held_queue signals (from the CPU):
// a queue busy for as long as a test wants, whatever the GPU's speed. The release also drops a hold no submit took yet.
void hold_next_graphics_submit() noexcept;
void release_held_queue() noexcept;
// Leave the next graphics submit without its fence signal.
void fail_next_signal() noexcept;
// Process-wide, the first creation on any thread takes it: the next graphics pipeline any D3D12 device creates gets a vertex stage of bytes that are no shader container: the runtime refuses it.
void refuse_next_graphics_pipeline() noexcept;
// Process-wide, as the pipeline's: the next root signature any D3D12 device creates is handed over cut to four bytes: the runtime refuses it.
// With `warn_first` the device's debug layer first stores a warning of the application's, which must stay a line of its own.
void refuse_next_root_signature(bool warn_first = false) noexcept;
// The next validating device sees no debug message queue.
void hide_next_debug_queue() noexcept;
// Process-wide: the next buffer destroy of any D3D12 device stores a warning of the application's in its debug layer, a message after the last submit.
void warn_at_next_destroy() noexcept;

}  // namespace jage::rhi::d3d12_faults
