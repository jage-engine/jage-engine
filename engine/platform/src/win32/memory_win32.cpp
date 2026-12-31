#include "jage/platform/memory.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace jage::platform {

void* reserve_address_space(std::size_t bytes) noexcept { return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS); }

bool commit_pages(void* at, std::size_t bytes) noexcept { return ::VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr; }

void release_address_space(void* base, std::size_t) noexcept { (void)::VirtualFree(base, 0, MEM_RELEASE); }

void release_free_heap() noexcept {}  // the process heap decommits its free blocks itself

}  // namespace jage::platform
