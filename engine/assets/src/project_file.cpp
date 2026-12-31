// The check of a file below a project's assets/ and of its manifest, apart from the database and its importers.
#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::assets {

bool project_file(const platform::ResolvedRoot& project, std::string_view relative, std::string& full, std::string& error, platform::PathRefusal* why) {
    std::string folded;
    platform::PathRefusal refusal = platform::PathRefusal::None;
    if (!platform::fold_relative(relative, folded, error, platform::FolderItself::Refused, refusal)) {
        error = "asset " + error;
        if (why != nullptr) *why = refusal;
        return false;
    }
    if (platform::is_absolute(relative, platform::PathForm::Windows)) {
        error = "asset path " + platform::detail::quoted(relative) + " starts with a drive or a backslash, which Windows reads as a place outside the project";
        if (why != nullptr) *why = platform::PathRefusal::Climbs;
        return false;
    }
    return project.inside("assets/" + folded, full, error, platform::FolderItself::Refused, why);
}

bool manifest_file(const platform::ResolvedRoot& project, std::string& full, std::string& error) {
    return project.inside("assets.manifest.json", full, error);
}

std::vector<std::string> part_files(std::string_view root, std::string_view relative) {
    std::vector<std::string> out{platform::join(root, relative)};
    for (const std::string& pack : platform::sealed_parts(root)) out.push_back(platform::join(platform::join(platform::join(root, "sealed"), pack), relative));
    return out;
}

bool add_manifest_parts(std::string_view root, Manifest& manifest, std::vector<std::string>& taken, std::string& error) {
    bool all = true;
    for (const std::string& pack : platform::sealed_parts(root)) {
        if (std::ranges::find(taken, pack) != taken.end()) continue;
        taken.push_back(pack);
        const std::string file = platform::join(platform::join(platform::join(root, "sealed"), pack), "assets.manifest.json");
        std::string refused;
        if (platform::exists(file) && !manifest.add_part(file, refused) && all) { error = refused; all = false; }
    }
    return all;
}


bool write_project_file(const platform::ResolvedRoot& project, std::string_view relative, std::span<const std::uint8_t> data, std::string& error, platform::PathRefusal* why, bool make_folders) {
    std::string full;
    if (!project_file(project, relative, full, error, why)) return false;
    std::string folded;
    platform::PathRefusal refusal = platform::PathRefusal::None;
    if (!platform::fold_relative(relative, folded, error, platform::FolderItself::Refused, refusal)) return false;
    return project.write_file("assets/" + folded, data, full, error, make_folders, why);
}

bool write_manifest_file(const platform::ResolvedRoot& project, std::string_view text, std::string& error) {
    std::string full;
    return project.write_file("assets.manifest.json", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), full, error);
}

}  // namespace jage::assets
