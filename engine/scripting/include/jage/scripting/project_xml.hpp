#pragma once
// MSBuild XML reader and upward directory-file discovery shared by code_build and the client builder.
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::scripting {

struct ProjectXmlEvent {
    enum class Kind : std::uint8_t { Start, End, Text } kind = Kind::Text;
    std::string name;
    std::vector<std::pair<std::string, std::string>> attributes;
    std::string text;
    bool self_closing = false;

    [[nodiscard]] const std::string* attribute(std::string_view key) const noexcept;
    [[nodiscard]] const std::string* attribute_ci(std::string_view key) const noexcept;
};

[[nodiscard]] bool read_project_xml(const std::string& text, std::vector<ProjectXmlEvent>& out, std::string& why);
// Nearest Directory.Build.props, Directory.Build.targets, Directory.Packages.props and Directory.Build.rsp above `dir`.
[[nodiscard]] std::vector<std::string> msbuild_files_above(std::string_view dir);

}  // namespace jage::scripting
