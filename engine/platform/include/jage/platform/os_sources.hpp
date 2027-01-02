#pragma once
// What the files, threads and processes of an external platform with REPLACES_OS_SOURCES share with the engine's common code (manual 01, "External platforms").
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"

namespace jage::platform::detail {

// The engine's, asked before a thread or a program starts: false with one Error for a start that states nothing, which is then refused.
[[nodiscard]] bool thread_stated(ThreadKind kind) noexcept;
[[nodiscard]] bool program_stated(ProgramClass program_class, std::string_view program);

// The platform's: one new folder that only its owner may enter, its parent there already; `taken`: something lies at the name, which stays as it is.
[[nodiscard]] bool create_private_directory(std::string_view path, bool& taken);
// The platform's: the bytes of a pipe or a device to its end; empty for a path that is neither.
[[nodiscard]] std::optional<bool> read_stream(std::string_view path, std::vector<std::uint8_t>& out);
// The platform's: puts this thread's error of the system back at the end of its scope, past a clean-up or a message.
class KeepSystemError {
public:
    KeepSystemError() noexcept;
    ~KeepSystemError();
    KeepSystemError(const KeepSystemError&) = delete;
    KeepSystemError& operator=(const KeepSystemError&) = delete;

private:
    unsigned long error_;
};

}  // namespace jage::platform::detail
