#include "jage/platform/memory.hpp"

// External platforms that replace the OS sources and bring no reservation: callers use the heap.
namespace jage::platform {

void* reserve_address_space(std::size_t) noexcept { return nullptr; }
bool commit_pages(void*, std::size_t) noexcept { return false; }
void release_address_space(void*, std::size_t) noexcept {}
void release_free_heap() noexcept {}

}  // namespace jage::platform
