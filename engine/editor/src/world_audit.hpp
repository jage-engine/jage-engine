#pragma once
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/types.hpp"

namespace jage::scene { class Project; class Document; }
namespace jage::navigation { struct TileSet; }

namespace jage::editor {

struct AuditFinding {
    std::string check, document, entity, message;
    schema::Vec3 position;
    [[nodiscard]] core::json::Value point() const;
    [[nodiscard]] std::string text() const;
};

struct WorldAudit {
    std::string name;
    std::vector<AuditFinding> findings;
    std::size_t lines = 0, samples = 0;
    [[nodiscard]] core::json::Value json() const;
};

bool audit_world(const scene::Project& project, const std::string& name, WorldAudit& report, std::string& error);
bool audit_navigation(const scene::Project& project, const std::string& name, const scene::Document& expanded,
                      navigation::TileSet& set, std::string& error);

}  // namespace jage::editor
