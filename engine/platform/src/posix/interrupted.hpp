#pragma once
#include <dirent.h>

namespace jage::platform::detail {

// The calls besides an open (open_file.hpp) that a signal may end: begun again on EINTR and on no other error; errno is the call's own.
[[nodiscard]] DIR* open_directory(const char* path) noexcept;
[[nodiscard]] DIR* open_directory(int folder) noexcept;  // fdopendir: the stream owns the descriptor from then on
// Null at the folder's end with errno 0, and where the listing broke off with the error: what was read until then is not the whole folder.
[[nodiscard]] const dirent* next_entry(DIR* stream) noexcept;
[[nodiscard]] bool flush_file(int fd) noexcept;

// Closes a file after its writes, `ok` their success, and answers whether it is written. close is never begun again: the descriptor is gone
// after EINTR too, and its number may be another file's. When the bytes were `flushed` before, EINTR takes nothing from the write.
[[nodiscard]] bool close_written(int fd, bool ok, bool flushed = true) noexcept;

}  // namespace jage::platform::detail
