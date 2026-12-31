#pragma once
#include "jage/editor/graph.hpp"
#include "jage/editor/graph_canvas.hpp"
#include "jage/vfx/graph_library.hpp"

namespace jage::assets { class Database; }
namespace jage::editor::vfx_panel {

[[nodiscard]] vfx::graph::SubgraphResolver resolver(assets::Database& db, const std::string& path);

[[nodiscard]] std::vector<graph::Choice> choices(std::string_view context);
[[nodiscard]] graph::Document project(const vfx::graph::Graph& effect, const std::vector<vfx::graph::Issue>& issues,
                                      const vfx::graph::SubgraphResolver* subgraphs = nullptr);
using Edit = std::function<void(core::json::Value)>;
[[nodiscard]] graph::Actions actions(Edit edit, std::function<void()> changed);

}  // namespace jage::editor::vfx_panel
