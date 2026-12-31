#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/graph_run.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::shaders { class BackgroundBatch; }
namespace jage::assets { class Database; }
namespace jage::renderer { class Renderer; }
namespace jage::scene { class Document; }

// The VFX graph's runtime (manual 49, "The runtime"): the assets a ParticleGraph names, its exposed properties, its events and reads.
namespace jage::vfx {

// Only during the editor camera's extraction. A null preview restores the scene's own graph systems.
void set_graph_preview(renderer::Renderer& renderer, System* preview);
std::unique_ptr<shaders::BackgroundBatch> warm_graph_preview(renderer::Renderer& renderer, const std::vector<std::shared_ptr<const graph::GpuProgram>>& programs);

// A graph asset bound under its id: the document, its compiled program and the asset ids its references name.
struct BoundGraph {
    graph::Graph graph;
    graph::Program program;
    core::ContentHash key;                       // the program's derivation key
    bool ok = false;                             // compiled without an error or an unsupported kind
    std::string error;                           // the first such issue when not
    std::vector<std::uint64_t> asset_ids;        // per program.assets entry: the asset it names, 0 when unresolved
    std::vector<std::pair<std::string, std::uint64_t>> references;  // the paths the document names and their asset ids
    std::vector<std::shared_ptr<const graph::GpuProgram>> gpu;  // per system: its GPU form, null where it has none
};
// A reference of the graph (a path inside its folder) and the asset id it names; 16-hex references name themselves.
using GraphReference = std::pair<std::string, std::uint64_t>;
// Binds a graph under an asset id; the same document bound again keeps the binding its readers hold. One that does not compile
// stays bound with ok false, and the runtime plays nothing of it.
std::shared_ptr<const BoundGraph> bind_graph(std::uint64_t id, const graph::Graph& g, std::span<const GraphReference> references = {}, const graph::SubgraphResolver* subgraphs = nullptr);
[[nodiscard]] std::shared_ptr<const BoundGraph> bound_graph(std::uint64_t id);
void unbind_graph(std::uint64_t id);  // forgets the binding; effects that play it keep theirs until their next frame
// Binds a graph asset no renderer bound, for the strict stop count (the script services register one, as for particle assets).
using GraphResolver = bool (*)(std::uint64_t id, std::string& error);
void set_graph_resolver(GraphResolver resolver) noexcept;
[[nodiscard]] GraphResolver graph_resolver() noexcept;
// The bound graph, or the resolver's; null with the reason in `error`.
[[nodiscard]] std::shared_ptr<const BoundGraph> resolve_graph(std::uint64_t id, std::string* error = nullptr);
// Reads one graph asset from a database, its sub-graphs and the paths it names from the graph's folder, and binds it with the meshes
// and point caches it names (bind_sample_asset).
bool bind_database_graph(assets::Database& db, std::uint64_t id, std::string& error);
// The graph is bound as bind_database_graph last read it, and its files and the assets they name are the ones of then: no file is opened.
[[nodiscard]] bool graph_unchanged(assets::Database& db, std::uint64_t id);

// The assets of the documents a renderer binds: a ParticleGraph's texture, mesh and point cache overrides (16-hex ids, all 64 bits),
// and the textures a bound graph names with the overrides of its effects, by the graph's property types.
struct GraphTextureOverride {
    std::uint64_t graph = 0;
    std::string property;
    std::uint64_t texture = 0;  // the override's asset: a texture, a mesh or a point cache
};
[[nodiscard]] std::vector<GraphTextureOverride> document_texture_overrides(const scene::Document& doc);
// The asset a graph's reference names: a 16-hex id itself, a path the id its binding resolved; 0 for none.
[[nodiscard]] std::uint64_t graph_reference_id(const BoundGraph& b, std::string_view reference) noexcept;
[[nodiscard]] std::vector<std::uint64_t> graph_textures(const BoundGraph& b, std::uint64_t graph, std::span<const GraphTextureOverride> overrides = {});
[[nodiscard]] std::vector<std::uint64_t> graph_linear_textures(const BoundGraph& b);
// The meshes and point caches a bound graph names (literal values, property defaults) with the overrides of its effects.
[[nodiscard]] std::vector<std::uint64_t> graph_sample_assets(const BoundGraph& b, std::uint64_t graph, std::span<const GraphTextureOverride> overrides = {});
// Binds a texture asset by id for the renderer's particle source when a script set a texture no scene named (C#: SetTexture); the
// script services register one that reads their database and owns it as a scene asset, released once no entity names it.
using GraphTextureBinder = bool (*)(renderer::Renderer& renderer, std::uint64_t texture, std::string& error);
void set_graph_texture_binder(GraphTextureBinder binder) noexcept;
[[nodiscard]] GraphTextureBinder graph_texture_binder() noexcept;

// Exposed properties: ParticleGraph.overrides, hashed, set from simulation code (C#: ParticleGraph.SetFloat ...) and the Inspector.
// A property by id or name; false with the reason when the entity has no bound graph, no such exposed property or another type.
bool set_graph_property(ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::span<const double> value, std::string* error = nullptr);
bool set_graph_asset(ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::uint64_t asset, std::string* error = nullptr);
bool set_graph_curve(ecs::World& w, ecs::Entity e, std::string_view id_or_name, const ParticleCurve& curve, std::string* error = nullptr);
bool set_graph_gradient(ecs::World& w, ecs::Entity e, std::string_view id_or_name, const ParticleGradientKeys& gradient, std::string* error = nullptr);
// Removes the entity's override: the property reads the graph's default again. False when there was none.
bool clear_graph_property(ecs::World& w, ecs::Entity e, std::string_view id_or_name);
// What the entity's effect reads for a numeric property: its override, else the graph's default.
[[nodiscard]] bool graph_property(const ecs::World& w, ecs::Entity e, std::string_view id_or_name, std::vector<double>& out);
[[nodiscard]] bool has_graph_property(const ecs::World& w, ecs::Entity e, std::string_view id_or_name);

// A CPU event's attribute: a standard or custom attribute name and its numbers (position, velocity, color, spawnCount, ...).
struct GraphEventAttribute {
    std::string name;
    std::vector<double> value;
};
// A CPU event to the entity's effect for the next frame (C#: ParticleGraph.SendEvent). False without a ParticleGraph, for the names
// OnPlay and OnStop (Play and Stop send them) and past 256 queued events (counted in Stats::graph_events_dropped).
bool send_graph_event(ecs::World& w, ecs::Entity e, std::string_view name, std::span<const GraphEventAttribute> attributes = {});
// An Output Event context reached in the last frame: scripts of the Presentation group read them.
struct GraphOutputEvent {
    ecs::Entity entity;
    std::string name;
    std::uint32_t count = 0;
    std::vector<GraphEventAttribute> attributes;
};
// The CPU form's records of one output of one system in the last frame, for the renderer's particle source (manual 49, "The runtime").
struct GraphCpuDraw {
    ecs::Entity entity;
    std::uint32_t system = 0, output = 0;
    const graph::OutputRecords* records = nullptr;  // valid until the next System::update
    std::string_view alignment;                     // the output's expansion alignment, or "axes"
    scene::Mat4 local_to_world{};
    GraphOutputDraw look;                           // as the GPU form's GraphGpuUpdate::outputs
};
[[nodiscard]] const std::vector<GraphCpuDraw>& graph_cpu_draws(const System& sys) noexcept;
[[nodiscard]] const std::vector<GraphOutputEvent>& graph_output_events(const System& sys) noexcept;
// Presentation reads of the last frame (refused in simulation code): live particles of one system, of every system.
[[nodiscard]] std::uint32_t graph_alive(const ecs::World& w, ecs::Entity e, std::uint32_t system) noexcept;
[[nodiscard]] std::uint32_t graph_alive(const ecs::World& w, ecs::Entity e) noexcept;

}  // namespace jage::vfx

JAGE_FP_STRICT_END
