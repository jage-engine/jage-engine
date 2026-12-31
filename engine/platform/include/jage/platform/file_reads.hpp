#pragma once
// What a thread read of files.
#include <cstdint>

namespace jage::platform {

struct FileReads { std::uint64_t files = 0, bytes = 0; };
// Whole files and parts of them read on this thread since it began, those of a mounted tree too; mapped bytes are nobody's.
[[nodiscard]] FileReads thread_file_reads() noexcept;

namespace detail { void count_file_read(std::uint64_t bytes) noexcept; }

}  // namespace jage::platform
