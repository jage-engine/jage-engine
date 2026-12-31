#pragma once
#include <cstddef>

namespace jage::platform {

// Reserving costs no commit charge and committed pages read as zero; nullptr where unsupported (use the heap).
[[nodiscard]] void* reserve_address_space(std::size_t bytes) noexcept;
[[nodiscard]] bool commit_pages(void* at, std::size_t bytes) noexcept;
void release_address_space(void* base, std::size_t bytes) noexcept;
// Hands the heap's freed pages back to the system, on glibc and Android. Nothing on Windows and on macOS, whose allocator has no such call (manual 04, "Large blocks").
void release_free_heap() noexcept;

}  // namespace jage::platform
