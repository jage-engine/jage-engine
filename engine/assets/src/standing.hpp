#pragma once
// What the folders below a project's assets/ list, asked name by name (manual 10, "Letter case and Unicode form").
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/resolved_root.hpp"

namespace jage::assets {

// The names the folders below assets/ list, as a walk reads them; a folder is listed once, however many paths ask.
struct Standing {
    explicit Standing(const platform::ResolvedRoot& project) noexcept : root(project) {}
    // Every folder on the way lists exactly the next name; true as well where one of them cannot be read.
    [[nodiscard]] bool holds(std::string_view path);
    // holds() for one path among few: no folder is listed for a name the volume opens nothing for.
    [[nodiscard]] bool holds_one(std::string_view path);
    using File = std::pair<std::uint64_t, std::uint64_t>;  // its volume and its place there
    // The file the volume opens for the path, however its folders spell it; false for none and for a link.
    [[nodiscard]] bool answers(std::string_view path, File& file);
    // The path has a source of its own, however spelled: not the file that `other` opens.
    [[nodiscard]] bool apart(std::string_view path, std::string_view other);

private:
    struct Folder {
        bool there = true, read = false;
        std::string dir;
        std::vector<std::string> names;   // sorted
        std::vector<std::string> unseen;  // links whose target may not be looked at: what lies behind one is not gone
        [[nodiscard]] bool may_hold(std::string_view name) const;
    };
    [[nodiscard]] const Folder& folder(std::string_view path);
    const platform::ResolvedRoot& root;
    std::map<std::string, Folder, std::less<>> folders;
    std::map<std::string, std::string, std::less<>> places;  // where the volume finds a folder; empty: nowhere
};

// Equal for paths that differ in letter case or Unicode form only.
[[nodiscard]] std::uint64_t spelling(std::string_view path);

}  // namespace jage::assets
