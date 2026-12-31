#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/integration.hpp"

namespace jage::platform::detail {

inline constexpr std::string_view kUninstallKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\";
inline constexpr std::string_view kEnvironmentKey = "Environment";
inline constexpr std::string_view kPathValue = "Path";
inline constexpr std::string_view kUninstallValues[] = {"DisplayName", "UninstallString", "NoModify", "NoRepair", "DisplayVersion", "Publisher",
                                                        "DisplayIcon", "InstallLocation", "QuietUninstallString", "EstimatedSize"};

// The record's save hook; false with `error` set when it refused.
[[nodiscard]] bool save_record(IntegrationRecord& record, std::string& error);
// One warning through core::emit.
void warn(std::string_view message);
// Two spellings of one path by the system's rule: ASCII case folded on Windows and Apple.
[[nodiscard]] bool same_path_text(std::string_view a, std::string_view b) noexcept;
// The same file or folder: same_path_text, or the same name in folders that resolve alike.
[[nodiscard]] bool same_place(std::string_view a, std::string_view b);
[[nodiscard]] std::ptrdiff_t find_entry(const IntegrationRecord& record, IntegrationGroup group, IntegrationChange change, std::string_view path, std::string_view name = {});
[[nodiscard]] std::string hex(std::string_view bytes);
[[nodiscard]] bool unhex(std::string_view text, std::string& out);
// Writes `bytes` at `path` as a change of `group`, recorded before it is made; `ours_at_path` counts what lies there as an earlier install's.
[[nodiscard]] bool place_file(IntegrationGroup group, std::string_view path, std::string_view bytes, IntegrationRecord& record, std::vector<std::string>& kept,
                              std::string& error, bool ours_at_path = false);
// A link at `path` to `target` as a change of `group`, with the same rules.
[[nodiscard]] bool place_link(IntegrationGroup group, std::string_view path, std::string_view target, IntegrationRecord& record, std::vector<std::string>& kept,
                              std::string& error);
// Whether a recorded entry names a change this integration makes below `roots`; `why` names the entry otherwise.
[[nodiscard]] bool entry_allowed(const IntegrationRoots& roots, const IntegrationEntry& e, std::string& why);
// Undoes the group's changes not in `kept`, newest first; the registry kinds through undo_registry_entries.
[[nodiscard]] bool undo_group(const IntegrationRoots& roots, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record, std::string& error);
// Windows: the group's registry changes not in `kept` ("<key>\n<name>" or "<key>\n<name>\n<item>"), newest first; elsewhere they stay and are named.
[[nodiscard]] bool undo_registry_entries(const IntegrationRoots& roots, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record,
                                         std::string& error);
// Removes a folder only when it is empty; `not_empty` tells that case from a failure.
[[nodiscard]] bool remove_empty_directory(std::string_view path, bool& not_empty);
// POSIX permission bits; false and nothing changed where the system has none.
[[nodiscard]] bool file_mode(std::string_view path, std::uint32_t& mode);
[[nodiscard]] bool set_file_mode(std::string_view path, std::uint32_t mode);
// The user database's home folder and login shell (POSIX); empty elsewhere.
void user_database(std::string& home, std::string& shell);
// Linux after a change of the desktop entry: the icon theme's folder touched, update-desktop-database when types are involved.
void xdg_refresh(const IntegrationRoots& roots, bool types);

}  // namespace jage::platform::detail
