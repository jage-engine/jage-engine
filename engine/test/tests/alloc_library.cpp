// A shared library that allocates through the process's operator new, as a graphics driver or a validation layer does.
#include <cstddef>

extern "C" __attribute__((visibility("default"))) void* jage_alloc_library_block(std::size_t n) {
    char* block = new char[n];
    block[0] = 1;  // not a tail call, so the library's frame is the caller
    return block;
}
extern "C" __attribute__((visibility("default"))) void jage_alloc_library_release(void* p) { delete[] static_cast<char*>(p); }
