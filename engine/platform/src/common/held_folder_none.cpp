#include "jage/platform/file.hpp"

namespace jage::platform {

// a console's file layer holds no links: the folder is held by its path and an entry is removed by its own
HeldFolder::~HeldFolder() { close(); }

void HeldFolder::close() noexcept {
    handle_ = -1;
    path_.clear();
}

bool HeldFolder::open(std::string_view path, std::string& error) {
    close();
    if (!is_directory(path)) { error = "the folder " + detail::quoted(path) + " cannot be opened"; return false; }
    path_ = std::string(path);
    handle_ = 0;
    return true;
}

bool HeldFolder::same(std::string_view path) const { return handle_ != -1 && is_directory(path); }

bool HeldFolder::remove_below(std::string_view relative, std::string& error, bool folder) const {
    const std::string path = join(path_, relative);
    std::vector<FileInfo> entries;
    const bool removed = handle_ != -1 && (folder ? list_directory(path, entries) && entries.empty() && remove_directory(path) : remove_file(path));
    if (!removed) error = "cannot remove " + path + (folder ? ": no empty folder" : ": no file");
    return removed;
}

bool HeldFolder::write_below(std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool executable) const {
    const std::string path = join(path_, relative);
    detail::write_pause(path);
    const bool written = handle_ != -1 && create_directories(std::string(parent_path(path))) && write_file(path, data) && (!executable || set_executable(path));
    if (!written) error = "cannot write " + path;
    return written;
}

bool HeldFolder::create_below(std::string_view relative, std::span<const std::uint8_t> data, bool& there, std::string& error) const {
    const std::string path = join(path_, relative);
    there = false;
    detail::write_pause(path);
    const bool made = handle_ != -1 && create_directories(std::string(parent_path(path))) && create_exclusive(path, data, &there);
    if (!made) error = "cannot create " + path + (there ? ": something is at its name" : "");
    return made;
}

bool HeldFolder::copy_below(std::string_view from, std::string_view relative, bool& there, bool* cloned, std::string& error) const {
    const std::string path = join(path_, relative);
    detail::write_pause(path);
    const bool copied = handle_ != -1 && create_directories(std::string(parent_path(path))) && copy_file(from, path, cloned);
    there = !copied && exists(path);
    if (!copied) error = "cannot copy " + std::string(from) + " to " + path;
    return copied;
}

bool HeldFolder::make_below(std::string_view relative, std::string& error) const {
    const std::string path = join(path_, relative);
    const bool made = handle_ != -1 && create_directories(path);
    if (!made) error = "cannot create " + path;
    return made;
}

bool HeldFolder::mark_executable_below(std::string_view relative, std::string& error) const {
    const std::string path = join(path_, relative);
    const bool marked = handle_ != -1 && set_executable(path);
    if (!marked) error = "cannot mark " + path + " executable";
    return marked;
}

bool HeldFolder::remove_tree_below(std::string_view relative, std::string& error) const {
    const std::string path = join(path_, relative);
    detail::remove_pause(path);
    const bool removed = handle_ != -1 && (!exists(path) || (is_directory(path) ? remove_directory(path) : remove_file(path)));
    if (!removed) error = "cannot remove " + path;
    return removed;
}


}  // namespace jage::platform
