#pragma once
#include <string>
#include <string_view>

namespace jage::core {

// The platform's file calls for core's own commands, which sit below it (manual 02, "file_access.hpp"); without a platform both refuse.
struct FileAccess {
    bool (*read)(std::string_view path, std::string& out) = nullptr;
    bool (*write)(std::string_view path, std::string_view bytes) = nullptr;
};
void set_file_access(FileAccess access) noexcept;
[[nodiscard]] bool read_file_text(std::string_view path, std::string& out);
[[nodiscard]] bool write_file_text(std::string_view path, std::string_view bytes);

}  // namespace jage::core
