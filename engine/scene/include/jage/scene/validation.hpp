#pragma once
#include "jage/scene/document.hpp"

namespace jage::scene {

struct SourcedIssue {
    Issue issue;
    std::string source = "schema";
};

// The same schema check for a field's Inspector and for the whole document.
void validate_component(const Document& doc, const Entity* owner, const std::string& type, const core::json::Value& value,
                        std::vector<Issue>& issues);

}  // namespace jage::scene
