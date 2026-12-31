#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/packages.hpp"

// Git sources of project packages (manual 45, "Git sources"); tool code of jage::export_feed, which no player links.
namespace jage::build {

// <user cache>/JAGE/packages/git: the folder of the mirrors, which a user may delete whole.
[[nodiscard]] std::string package_git_mirror_folder();
// <user cache>/JAGE/packages/git/<SHA-256 of the URL>: the URL's bare mirror.
[[nodiscard]] std::string package_git_mirror(std::string_view url);
// Called with the URL before each fetch from a git source; false stops the command with the error it set.
using GitFetchStep = std::function<bool(std::string_view url, std::string& error)>;
// `rev` (empty or HEAD: the source's HEAD) fetched, its subfolder into the store unless `dry_run`, its lock row; `name` empty takes the descriptor's.
[[nodiscard]] bool fetch_git_package(std::string_view name, std::string_view url, std::string_view rev, std::string_view subfolder, bool dry_run, assets::LockedPackage& out,
                                     std::string& error, const GitFetchStep& step = {});
// A locked git package into the store from the mirror, fetched only when it lacks the commit; `missing` says why it could not be had.
[[nodiscard]] bool restore_git_package(const assets::LockedPackage& locked, bool offline, std::string& missing, std::string& error, const GitFetchStep& step = {});
// A git store entry's files against the lock's tree and its descriptor against the lock's name and version.
[[nodiscard]] bool verify_git_entry(std::string_view folder, const assets::LockedPackage& locked, std::vector<std::string>& mismatches, std::string& error);

}  // namespace jage::build
