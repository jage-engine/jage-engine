#include "jage/core/file_access.hpp"

namespace jage::core {
namespace {
constinit FileAccess g_access;
}  // namespace

void set_file_access(FileAccess access) noexcept { g_access = access; }
bool read_file_text(std::string_view path, std::string& out) { return g_access.read != nullptr && g_access.read(path, out); }
bool write_file_text(std::string_view path, std::string_view bytes) { return g_access.write != nullptr && g_access.write(path, bytes); }

}  // namespace jage::core
