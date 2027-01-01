#pragma once
#include <array>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/graph.hpp"

// Shader graph tooling shared by the CLI, the editor commands and the renderer (manual chapter 21).
namespace jage::shadergraph {

// Writes the generated source to `<shader cache>/shadergraph/<hash>.slang` (content addressed); returns the path.
[[nodiscard]] bool write_generated(const GeneratedShader& shader, std::string& path, std::string& error);

// Warnings off for generated files: 30081 (implicit float/bool conversion), 15205 (#if on an undefined define).
inline constexpr std::array<std::string_view, 2> kGeneratedDisabledWarnings = {"30081", "15205"};
[[nodiscard]] inline std::vector<std::string> generated_disabled_warnings() { return {kGeneratedDisabledWarnings.begin(), kGeneratedDisabledWarnings.end()}; }

// The entry points of a generated graph shader for `domain`.
struct EntryPoint { std::string_view name; bool vertex; bool no_light = false; };  // no_light: drawn with JAGE_NO_LIGHT=1
[[nodiscard]] std::span<const EntryPoint> entry_points(ShaderDomain domain = ShaderDomain::Mesh) noexcept;
// The Debug entries of a generated graph shader for `domain`: the forward entry with the debug views, which only a frame with one draws.
[[nodiscard]] std::span<const EntryPoint> debug_entry_points(ShaderDomain domain = ShaderDomain::Mesh) noexcept;
// Capture entry points compiled only by impostor GPU capture (never shipped in shader packs).
[[nodiscard]] std::span<const EntryPoint> capture_entry_points(ShaderDomain domain = ShaderDomain::Mesh) noexcept;

// Compiles every entry point and every Debug entry for a target, profile and domain; `report` names each result. False on the first failure.
[[nodiscard]] bool compile_generated(const std::string& path, std::string_view target, std::string_view profile, std::string& report, std::string& error, ShaderDomain domain = ShaderDomain::Mesh);

// Resolvers over a folder of graphs and a shared index of asset guids to paths: "guid:<g>" and paths relative to `root`; null is an empty index.
// `read` takes every path they resolve.
[[nodiscard]] SubGraphResolver folder_subgraph_resolver(std::string root, std::shared_ptr<const std::map<std::string, std::string>> guids, std::shared_ptr<std::set<std::string>> read = {});
[[nodiscard]] IncludeResolver folder_include_resolver(std::string root, std::shared_ptr<const std::map<std::string, std::string>> guids, std::shared_ptr<std::set<std::string>> read = {});

// ---- editing: each returns false with a named reason and leaves the graph unchanged ----
[[nodiscard]] bool add_node(Graph& g, std::string_view kind, float x, float y, const core::json::Value& settings, std::string& id, std::string& error);
[[nodiscard]] bool remove_node(Graph& g, std::string_view id, std::string& error);
[[nodiscard]] bool connect(Graph& g, std::string_view from_node, int from_port, std::string_view to_node, int to_port, std::string& error);
[[nodiscard]] bool disconnect(Graph& g, std::string_view to_node, int to_port, std::string& error);
[[nodiscard]] bool set_input(Graph& g, std::string_view node, int port, const core::json::Value& value, std::string& error);
[[nodiscard]] bool set_setting(Graph& g, std::string_view node, std::string_view key, const core::json::Value& value, std::string& error);
[[nodiscard]] bool move_node(Graph& g, std::string_view node, float x, float y, std::string& error);
[[nodiscard]] bool move_nodes(Graph& g, std::span<const std::string> nodes, float dx, float dy, std::string& error);
[[nodiscard]] bool set_group(Graph& g, std::span<const std::string> nodes, std::string_view group, std::string& error);
// A fragment is a graph of its own: the nodes, the edges among them and the properties and keywords they read. Master stack blocks stay out.
[[nodiscard]] bool copy_nodes(const Graph& g, std::span<const std::string> nodes, core::json::Value& fragment, std::string& error);
// Adds a fragment's nodes under new ids. A property or keyword the graph has under the same reference is used, one it lacks is added.
[[nodiscard]] bool paste(Graph& g, const core::json::Value& fragment, float dx, float dy, std::vector<std::string>& ids, std::string& error);
[[nodiscard]] bool set_target(Graph& g, std::string_view field, const core::json::Value& value, std::string& error);
[[nodiscard]] bool add_property(Graph& g, std::string_view type, std::string_view name, std::string_view reference, std::string& id, std::string& error);
[[nodiscard]] bool remove_property(Graph& g, std::string_view id_or_reference, std::string& error);
[[nodiscard]] bool set_property(Graph& g, std::string_view id_or_reference, std::string_view field, const core::json::Value& value, std::string& error);
[[nodiscard]] bool add_keyword(Graph& g, std::string_view kind, std::string_view name, std::string_view reference, std::string& id, std::string& error);
[[nodiscard]] bool add_block(Graph& g, std::string_view descriptor, std::string& id, std::string& error);
// A new graph with Lit's default master stack, or Unlit's (BaseColor only).
[[nodiscard]] Graph new_graph(std::string_view name, TargetMaterial material);

// The graph as the editor and the CLI show it: resolved ports and types, edges, target and generation result.
[[nodiscard]] core::json::Value describe(const Graph& g, const GenerateOptions& options);
// The node library as JSON (kind, title, category, ports, settings).
[[nodiscard]] core::json::Value library_json();

}  // namespace jage::shadergraph
