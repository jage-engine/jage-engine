#pragma once
#include <string>
#include <string_view>

#include "jage/platform/application.hpp"

namespace jage::platform::android {

// <files>/<folder>, made once from the folder the player last wrote in; empty when it cannot be, with the Error emitted or in `error`.
[[nodiscard]] std::string persistent_directory(std::string_view files, std::string_view product, std::string* error = nullptr, std::string_view folder = kPersistentFolder);
// persistent_data_path's directory, cached per process; false without a package files directory, empty on failure with one Error per root.
[[nodiscard]] bool package_persistent_directory(std::string_view system_files, std::string_view product, std::string& path);
// A files directory used instead of the system's, for host tests; empty restores the system's.
void set_files_directory_override(std::string files);
void set_persistent_folder(std::string_view name);  // empty: kPersistentFolder
void forget_persistent_directory();

}  // namespace jage::platform::android
