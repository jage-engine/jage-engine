// Faults a test asks of an external RHI backend.
#pragma once

namespace jage::rhi::external_faults {

// Process-wide, the first creation on any thread takes it: the next graphics pipeline an external backend creates must be refused naming its reason after "failed: ".
void refuse_next_graphics_pipeline() noexcept;
// Consumed once inside the external backend's create_graphics_pipeline; true when the next creation is armed to refuse.
[[nodiscard]] bool take_refuse_next_graphics_pipeline() noexcept;

}  // namespace jage::rhi::external_faults
