#include "jage/platform/file.hpp"

namespace jage::platform {

bool detail::list_names(std::string_view path, std::vector<FileInfo>& out) { return list_directory(path, out); }

// a console's listing decides which links it shows
bool list_directory_all(std::string_view path, std::vector<FileInfo>& out) { return list_directory(path, out); }
// a change time left at 0 keeps the comparison by size and modification time
bool stat_with_change_time(std::string_view path, FileInfo& out) { return stat(path, out); }

}  // namespace jage::platform
