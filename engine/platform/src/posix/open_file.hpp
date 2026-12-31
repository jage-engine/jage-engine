#pragma once
#include <fcntl.h>
#include <sys/types.h>

#include <cerrno>

namespace jage::platform::detail {

// openat, begun again when a signal interrupts it (EINTR) and for no other error; errno is the call's own.
// It calls nothing else, so a child after a fork may use it.
[[nodiscard]] inline int open_file_at(int folder, const char* path, int flags, ::mode_t mode = 0) noexcept {
    int fd = -1;
    do fd = ::openat(folder, path, flags, mode); while (fd < 0 && errno == EINTR);
    return fd;
}
[[nodiscard]] inline int open_file(const char* path, int flags, ::mode_t mode = 0) noexcept { return open_file_at(AT_FDCWD, path, flags, mode); }

}  // namespace jage::platform::detail
