#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/region.hpp"

namespace jage::editor {

// The world whose terrain a command edits: the open streamed world whichever of its documents is active, else the active document.
struct TerrainSubject {
    OpenDocument* world = nullptr;
    std::string directory;
    std::shared_ptr<const platform::ResolvedRoot> root;
    [[nodiscard]] const scene::Document& doc() const { return *world->doc; }
};
[[nodiscard]] bool terrain_layer_tables(const scene::Project& project, std::vector<std::string>& out, std::string& error);
[[nodiscard]] bool terrain_subject(Session& session, TerrainSubject& out, std::string& error);
// Writes the edit as one undo step; `commands` join it on the active document.
[[nodiscard]] CommandResult apply_terrain_edit(Session& session, const TerrainSubject& at, terrain::StrokeEdit edit, std::vector<scene::Command> commands = {}, core::json::Object extra = {});
[[nodiscard]] bool parse_terrain_region(const core::json::Value& v, terrain::Polygon& out, std::string& error);  // {outline, holes?, falloff_in?, falloff_out?}
[[nodiscard]] bool parse_terrain_rect(const core::json::Value& v, terrain::Region& out, std::string& error);      // {x, z, width, depth}
// What a chunk's document has to do in a wide edit; `read`: the document as a job read it, for one that is not open.
struct ChunkEdit {
    std::string document;
    scene::Command command;
    std::unique_ptr<scene::Document> read;
    std::vector<scene::Issue> issues;
};
// An edit of many chunks: its files, written beside the frame while nothing else edits, then the documents, one undo step that turns beside the
// frame too. `ground` is what terrain.apply compares with later; `done` hears at the end what stopped it: all is as before then.
void apply_wide_edit(Session& session, const TerrainSubject& at, std::string title, terrain::StrokeEdit edit, terrain::GroundBaseline ground, std::vector<ChunkEdit> chunks,
                     std::function<void(Session&, const std::string& error)> done);
[[nodiscard]] const terrain::GroundBaseline& ground_baseline(Session& session JAGE_LIFETIMEBOUND, const TerrainSubject& at);
// The terrain palette changed: the layers the corridors keep of the ground below them follow in `edit` (`remap` by the old index; `removed`
// the index that goes, or -1), and the commands that name a renamed layer again in a document's corridors.
[[nodiscard]] bool remap_corridors(const TerrainSubject& at, std::span<const std::uint32_t> remap, int removed, terrain::StrokeEdit& edit, std::string& error);
[[nodiscard]] std::vector<scene::Command> rename_corridor_layer(const scene::Document& doc, std::string_view from, std::string_view to);
// The same in a streamed world's other open documents, in the undo step begun at `began`; the Console says how many corridors are in no open one.
void rename_corridor_layer_elsewhere(Session& s, const TerrainSubject& at, std::string_view from, std::string_view to, const Session::EditMark& began);
// Entities going that hold a spline corridor's ground (manual 36, "Corridor ground"): the ground comes back and `commands` run, one step;
// `handled` false when none of them holds any (the caller applies its commands), a failure changes nothing.
[[nodiscard]] CommandResult remove_with_corridors(Session& session, const std::vector<scene::LocalId>& ids, bool subtree, std::vector<scene::Command> commands, bool& handled);
// The original ground under the world's corridors at world (x, z) pairs, bilinear between samples: `has` false where none changed it.
[[nodiscard]] bool corridor_originals(Session& session, std::span<const double> xz, std::vector<double>& y, std::vector<std::uint8_t>& has);
// The chunks whose terrain differs from the session's last save, with their changed layers.
[[nodiscard]] core::json::Value terrain_changes(const OpenDocument& document);
// The objects whose ground moved in this session, looked for on a background job and shown as long work; whoever holds it reads the rest once `finished`.
struct MovedCheck {
    std::atomic<std::uint64_t> looked{0}, of{0};
    std::atomic<bool> finished{false}, cancel{false};
    std::string error;
    std::vector<terrain::GroundObject> objects;
};
[[nodiscard]] std::shared_ptr<MovedCheck> check_moved_objects(Session& session, std::string& error);  // null with the reason

}  // namespace jage::editor
