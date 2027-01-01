#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::platform {

// The per-user entries an installed program gets from its system (manual 04, "System integration"): no elevation, each change recorded and undone.
struct IntegrationRoots {
    std::string applications;  // Windows the Start menu's Programs folder; Linux $XDG_DATA_HOME/applications; unused on macOS
    std::string icons;         // Linux $XDG_DATA_HOME/icons
    std::string home;          // POSIX $HOME: the shell start files of the PATH entry
    std::string user_bin;      // Linux $HOME/.local/bin
    std::string config;        // POSIX $XDG_CONFIG_HOME, else $HOME/.config: fish's conf.d
    std::string search_path;   // POSIX the process's PATH
    std::string login_shell;   // POSIX the user's login shell from the user database
    std::string registry_hive; // Windows: empty for HKEY_CURRENT_USER, else a hive file loaded as an application hive in its place
    bool register_with_system = true;  // false: no Launch Services call, no update-desktop-database, no Windows broadcast
};
// The roots of the user this process runs as (manual 04, "System integration").
[[nodiscard]] IntegrationRoots default_integration_roots();

struct ApplicationEntry {
    std::string id;       // reverse-DNS, e.g. "io.jage.tool": the Linux desktop file and icon names
    std::string name;     // what the user sees: "<name>.lnk" on Windows, Name= on Linux
    std::string comment;  // Windows the shortcut's description, Linux Comment=
    std::string target;   // macOS the person's own copy of the .app bundle; Windows and Linux the executable
    std::vector<std::string> arguments;     // Windows and Linux
    std::string icon;                       // Windows an .ico or .exe (empty: the target's); Linux a square PNG of a hicolor size; macOS the bundle's own
    std::vector<std::string> opened_types;  // Linux MIME types, which add %F to Exec; macOS the bundle declares its own; Windows none
    std::vector<std::string> categories = {"Development"};  // Linux Categories=
    std::string beside;        // Linux, in the place of `target`: the executable's file name in the folder of the entry itself, which then works wherever it lies
    std::string window_class;  // Linux StartupWMClass=: the class of the program's windows, window_class_name of its file name
};
// The WM_CLASS of a Linux program's windows: its file name, each byte outside printable ASCII as %XX. WM_CLASS is Latin-1 and StartupWMClass ASCII.
[[nodiscard]] std::string window_class_name(std::string_view program);

// Windows "Installed apps" row below Software\Microsoft\Windows\CurrentVersion\Uninstall\<id>; elsewhere no such list exists.
struct UninstallEntry {
    std::string id;
    std::string display_name, display_version, publisher;
    std::string display_icon, install_location;              // paths, stored with backslashes
    std::string program;                                     // the uninstaller; quoted into both command lines
    std::vector<std::string> uninstall_arguments;            // UninstallString: "<program>" and these, quoted as CommandLineToArgvW reads them
    std::vector<std::string> quiet_uninstall_arguments;      // QuietUninstallString the same way, written when not empty
    std::uint32_t estimated_size_kib = 0;
};

// A folder for the user's command search path.
struct UserPath {
    std::string directory;              // absolute; the folder PATH gains (Windows, macOS)
    std::vector<std::string> programs;  // Linux: names in `directory` that get a link in `user_bin`
};

enum class IntegrationGroup : std::uint8_t { Application, Uninstall, Path };
enum class IntegrationChange : std::uint8_t { Directory, File, Link, Block, RegistryKey, RegistryValue, RegistryListItem };
// One change on disk or in the registry with what it wrote; the members a kind carries are listed in manual 04, "The record".
struct IntegrationEntry {
    IntegrationGroup group = IntegrationGroup::Application;
    IntegrationChange change = IntegrationChange::File;
    std::string path;            // absolute and normalized; registry kinds: the key below the root
    bool pending = false;        // recorded before its change and not yet confirmed
    std::string sha256;          // File: the bytes written, hex
    std::string target;          // Link: the link's text as written
    bool displaced = false;      // File, Link: a foreign entry lies at "<path>.jage-previous"
    bool created = false;        // Block, RegistryKey, RegistryListItem: made by the call
    bool newline = false;        // Block: the separating newline before it was added
    std::string name;            // RegistryValue, RegistryListItem: the value's name
    std::int64_t type = -1;      // RegistryValue: the type written
    std::string data;            // RegistryValue: the bytes written, hex
    std::int64_t previous_type = -1;  // RegistryValue: the earlier value's type, -1 for none
    std::string previous_data;        // RegistryValue: the earlier value's bytes, hex
    std::string item;            // RegistryListItem: the element appended
};
// What integration wrote, in order; the caller keeps it in its state file and hands it to remove.
struct IntegrationRecord {
    std::vector<IntegrationEntry> entries;
    // Called after an entry is added or changed and before the change it describes; false ends the call with nothing more changed.
    bool (*save)(const IntegrationRecord& record, void* user) = nullptr;
    void* save_user = nullptr;
};
[[nodiscard]] std::string integration_record_json(const IntegrationRecord& record);  // {"format": "jage-integration", "version": 1, "entries": [...]}
// Refuses another format or version, an unknown group or change, and an entry without a member its kind needs.
[[nodiscard]] bool parse_integration_record(std::string_view json, IntegrationRecord& out, std::string& error);

// Idempotent: a second call with the same entry changes nothing, one with another entry replaces the group's earlier changes.
// A foreign file or link at an entry's path is moved to "<path>.jage-previous" and put back by remove; a folder is never moved.
[[nodiscard]] bool add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord& record, std::string& error);
// Undoes the group's recorded changes newest first, each only while it is still what was written; what failed stays in the record and is named in `error`.
[[nodiscard]] bool remove_application_entry(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error);
[[nodiscard]] bool add_uninstall_entry(const IntegrationRoots& roots, const UninstallEntry& entry, IntegrationRecord& record, std::string& error);  // true and no change off Windows
[[nodiscard]] bool remove_uninstall_entry(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error);
[[nodiscard]] bool add_user_path(const IntegrationRoots& roots, const UserPath& path, IntegrationRecord& record, std::string& error);
[[nodiscard]] bool remove_user_path(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error);

namespace detail {
// The roots from an environment lookup, so a test needs no change of the process's variables.
[[nodiscard]] IntegrationRoots integration_roots_from(bool (*lookup)(std::string_view name, std::string& value, void* user), void* user);
// The freedesktop entry Linux writes, on every host for its tests; `icon_name` empty writes no Icon=.
[[nodiscard]] bool desktop_entry_text(const ApplicationEntry& entry, std::string_view icon_name, std::string& out, std::string& error);
// The Linux implementation over plain files, callable on every host so its tests run everywhere.
[[nodiscard]] bool xdg_add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord& record, std::string& error);
// A PNG's width and height from its header.
[[nodiscard]] bool png_size(std::string_view path, std::uint32_t& width, std::uint32_t& height);
// The block the PATH entry writes into a shell start file for `directory`.
[[nodiscard]] std::string path_block_text(std::string_view directory);
// Where a foreign entry at `path` is kept: "<path>.jage-previous".
[[nodiscard]] std::string side_path(std::string_view path);
enum class ShellStyle : std::uint8_t { MacOS, Linux };
// The macOS and Linux PATH entries over plain files, callable on every host.
[[nodiscard]] bool shell_add_user_path(const IntegrationRoots& roots, const UserPath& path, ShellStyle style, IntegrationRecord& record, std::string& error);
#if defined(_WIN32)
struct ShortcutFields {
    std::string target, arguments, working_directory, icon, description;
};
// The fields a shortcut file names.
[[nodiscard]] bool read_shortcut(std::string_view path, ShortcutFields& out, std::string& error);
#endif
}  // namespace detail

}  // namespace jage::platform
