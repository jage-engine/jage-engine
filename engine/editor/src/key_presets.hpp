#pragma once
#include "key_editor.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {

struct KeyLibrary : CommandState {
    std::string personal_root, open, name, category, filter, message, managing;
    bool personal = false, favorites = false;
    core::json::Value project;
    std::uint64_t revision = 0;
};
KeyLibrary& key_library(Session& s);
bool decode_keys(const core::json::Value& input, vfx::graph::PortValue& out, std::string& error);
std::string linked_preset(Session& s, const core::json::Value& target);
KeyCommit build_key_library(Session& s, ui::Element& parent, const std::string& id,
                            const vfx::graph::PortValue& value, bool module,
                            const core::json::Value& target, KeyCommit commit);

}  // namespace jage::editor
