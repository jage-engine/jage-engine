#pragma once
#include <cstddef>
#include <initializer_list>
#include <string_view>

// The current engine of a home (manual 01, "Engine packages"): <home>/current/selected names it, read by jage and by the launcher alike; no library needed.
namespace jage::build {

inline constexpr std::string_view kEngineCurrent = "current";         // <home>/current: the selection `jage engine use` writes and the launcher bin/jage
inline constexpr std::string_view kEngineSelection = "selected";      // in <home>/current: one line, "<commit>/engine"
inline constexpr std::string_view kEngineLauncher = "jage-launcher";  // beside an engine's jage; <home>/current/bin/jage is its copy
inline constexpr std::size_t kEngineSelectionLimit = 256;             // the most bytes a selection is read with

// A commit folder's name below the home, for install, use and the launcher alike: a-z, 0-9, '-' and '_', 64 at most, none of the home's own entries.
[[nodiscard]] constexpr bool engine_commit_name(std::string_view commit) noexcept {
    if (commit.empty() || commit.size() > 64) return false;
    for (const std::string_view own : {"current", "keys", "unknown", "bin", "locks", "downloads", "hub"})
        if (commit == own) return false;
    for (const char c : commit)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}

// The commit a selection's text names: "<commit>/engine" with one line end at most and an engine_commit_name; empty when the text is no selection.
[[nodiscard]] constexpr std::string_view engine_selection_commit(std::string_view text) noexcept {
    if (text.ends_with("\r\n")) text.remove_suffix(2);
    else if (text.ends_with("\n")) text.remove_suffix(1);
    constexpr std::string_view suffix = "/engine";
    if (!text.ends_with(suffix)) return {};
    const std::string_view commit = text.substr(0, text.size() - suffix.size());
    return engine_commit_name(commit) ? commit : std::string_view{};
}

}  // namespace jage::build
