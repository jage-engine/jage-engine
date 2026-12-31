#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/crash.hpp"

// Reading a crash report: what `jage crash` and the editor's crash commands answer (manual 04, "Reading a report"). Nothing here renames or removes one.
namespace jage::platform {

// The folders that hold reports: the engine's for an empty name, else those of the finished game `product`, one per role folder. False with
// `error` when an MCP call asks for a game's, which lie where it does not reach; the engine's own it reads.
[[nodiscard]] bool crash_folders(std::string_view product, std::vector<std::string>& out, std::string& error);
// `which` is "last" or a report's file name in one of `folders`; false with `error` otherwise.
[[nodiscard]] bool find_crash_report(std::span<const std::string> folders, std::string_view which, std::string& path, std::string& error);
// read_crash_report for a path find_crash_report gave, never for one a caller typed.
[[nodiscard]] bool read_found_report(const std::string& path, CrashReport& out);

// One text per frame: "function + 0x1c", empty where nothing names it. Read from the running program, the files beside it and `symbols`,
// searched with their subfolders: Mach-O (dSYM), ELF (.dbg) and PDB files on every system, each only when its id is the module's.
[[nodiscard]] std::vector<std::string> name_crash_frames(const CrashReport& report, std::span<const std::string> symbols);

[[nodiscard]] core::json::Value crash_list_json(std::span<const std::string> folders);
[[nodiscard]] core::json::Value crash_report_json(std::string_view path, const CrashReport& report, std::span<const std::string> names);

}  // namespace jage::platform
