#pragma once
#include "jage/editor/panels.hpp"
#include "jage/vfx/graph.hpp"

namespace jage::editor {

using KeyCommit = std::function<void(const vfx::graph::PortValue&)>;
// A graph override uses the module's key limits and the graph's linear colours.
inline bool linear_gradient(bool module, const core::json::Value& target) { return !module || target.find("property") != nullptr; }
void build_key_preview(ui::Element& parent, const std::string& id, const vfx::graph::PortValue& value, bool linear = true);
void build_key_editor(ui::Element& parent, const std::string& id, const vfx::graph::PortValue& value,
                      bool module, KeyCommit commit, Session* session = nullptr, core::json::Value target = {});
bool build_key_field(ui::Element& parent, const schema::Type& type, const FieldRef& f, const FieldCommit& commit,
                     Session* session = nullptr, const std::string& entity = {});

}  // namespace jage::editor
