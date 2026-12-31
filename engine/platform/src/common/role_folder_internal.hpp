#pragma once

#include <string>
#include <string_view>

namespace jage::platform {

// Drops the claimed role folder and its lock: the next claim looks again, after a new application name.
void release_role_claim();
// One Warning per value of JAGE_USER_DATA_DIR that names no absolute folder.
void warn_relative_user_data_root(std::string_view value);
// Makes `folder`, the user's of `app`; the engine's own also under a confinement.
void make_user_folder(const std::string& folder, std::string_view app);
inline std::string reopened_text(const std::string& folder) { return folder + " was closed to this user, its owner, and is open again"; }
// The product's folder in the user data and in the user cache, made, or below game_data_root_override() for anything but the engine itself.
std::string product_data_directory(std::string_view product);
std::string product_cache_directory(std::string_view product);

namespace detail {
bool marked_game_folder(const std::string& folder);  // it holds a role folder with its lock or the mark of a finished move
bool holds_no_file(const std::string& folder);       // it is empty or holds empty folders only
bool reaches_game_folders() noexcept;                // no confinement holds this thread, or one of a play
}  // namespace detail

}  // namespace jage::platform
