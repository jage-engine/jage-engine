#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "jage/core/json.hpp"

namespace jage::build {

struct EditorPackage {
    std::string name, version, path, error;
    std::vector<std::uint8_t> bytes;
};
struct EditorRequirement {
    std::string name, version, below, purpose, installed, problem;
    [[nodiscard]] std::string install() const;
};
struct EditorPackages {
    std::vector<EditorPackage> packages;
    std::vector<EditorRequirement> required;
    std::string error;
    [[nodiscard]] std::string missing() const;
};
struct EditorPackageChange {
    std::string name, version, assembly, feed, archive, access;
};

[[nodiscard]] EditorPackages editor_packages(const core::json::Value& settings, bool all = true);
[[nodiscard]] EditorPackage editor_package(const std::string& name, const std::string& version);
[[nodiscard]] bool pack_editor_package(const EditorPackageChange& change, std::string& file, std::string& error);
[[nodiscard]] bool install_editor_package(const EditorPackageChange& change, std::string& error);
[[nodiscard]] bool remove_editor_package(const std::string& name, std::string& error);

}  // namespace jage::build
