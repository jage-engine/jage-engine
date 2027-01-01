#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/element.hpp"

// Texture sets of a project: the files that belong together, the one material made of them and the object that wears it (manual 14, "Texture sets on objects").
namespace jage::editor {

class Session;

// A mesh part as a set finds it: the name of its material in the model, and how many metres of its surface one unit of u and of v spans.
struct MeshPart {
    std::string material;
    double metres_u = 0, metres_v = 0;  // the median over its triangles; 0: it has no texture coordinates
    std::uint32_t tile = 1001;          // the UV tile its coordinates lie in
};
// `to_world`: the object's place, whose scale counts.
[[nodiscard]] std::vector<MeshPart> mesh_parts(const assets::Model& model, const assets::MeshData& mesh, const scene::Mat4& to_world);

// An object of the open scene that takes materials, as it was when the step began.
struct TextureSetObject {
    scene::LocalId id;
    std::string name;
    std::string component;                 // MeshRenderer, or CsgCombine for a greybox
    std::vector<std::string> materials;    // what its parts wear now, ids
    std::shared_ptr<const assets::AssetRecord> model;  // null: no mesh that says more
    assets::AssetId mesh;
    scene::Mat4 to_world;
    std::vector<MeshPart> parts;           // read by plan_texture_sets
};
// The object itself, or the ones below it when it has no surface of its own; empty with `why`.
[[nodiscard]] std::vector<TextureSetObject> texture_set_objects(Session& s, scene::LocalId id, std::string& why);

struct TextureSetRequest {
    struct Brought {
        std::string from;                      // where its bytes are now
        std::optional<core::ContentHash> over;  // the content it replaces
        std::string was;                       // the path it would have without the number a taken name gave it
    };
    std::vector<std::string> paths;          // pictures and set files, below assets/
    std::map<std::string, Brought> brought;  // those of them that come with this step
    std::vector<TextureSetObject> objects;
    std::optional<std::size_t> part;         // the part a single set goes on when no name fits
    std::vector<std::string> take;           // files that hold the map they and another one claim
    std::string tool;                        // the program a new set names
    assets::NormalGreen green = assets::NormalGreen::Unknown;    // the answer for a tool whose normal maps do not say it
    std::map<std::string, assets::NormalGreen> known_green;      // the answers the project keeps, by tool
    bool single = false;                     // one picture alone is a set as well
    std::function<bool(assets::TextureSet&, std::string& error)> edit;  // changes a set before its material follows
};
// An object that wears a set, and the material whose repeats fit its surface.
struct TextureSetWorn {
    std::size_t object = 0;          // of TextureSetRequest::objects
    std::vector<std::size_t> parts;  // of that object
    std::string material;            // below assets/
    assets::AssetId material_id;
    std::array<double, 2> repeats{1, 1};
};
struct TextureSetMade {
    std::string path, name, tool, material;  // the set file and its material below assets/; no material: it waits for an answer
    assets::AssetId material_id;
    std::vector<std::string> notes;
    core::json::Array questions;             // {kind: claim|green, text, map, files, tool}
    std::vector<TextureSetWorn> worn;        // `material` and `repeats` are the first's
    std::array<double, 2> repeats{1, 1};
};
struct TextureSetStep {
    std::vector<TextureSetMade> sets;
    std::vector<std::string> left;               // pictures no set took
    std::vector<std::string> answered;           // the tools the request's answer about green was used for
    std::vector<assets::ManifestEntry> entries;  // of the files the step makes
    struct Settings { assets::AssetId id; std::string path; core::json::Value before, after; };
    std::vector<Settings> settings;              // of pictures the project has already
};
// Adds the set files and materials of `request` to `plan`. Any thread; nothing is written.
[[nodiscard]] bool plan_texture_sets(Session& s, TextureSetRequest request, FilePlan& plan, TextureSetStep& out, std::string& error);
// The import settings of `step` as a part of its plan; null without any.
[[nodiscard]] std::shared_ptr<FileParticipant> texture_set_settings(Session& s, const TextureSetStep& step);
// What puts the materials of `step` on the objects they found; nothing when there is none.
[[nodiscard]] std::optional<scene::Command> texture_set_command(const scene::Document& now, const TextureSetStep& step, const std::vector<TextureSetObject>& objects);
[[nodiscard]] core::json::Array texture_set_answer(const TextureSetStep& step, const std::vector<TextureSetObject>& objects);

// The project's answers about green, and the request that carries them.
[[nodiscard]] std::map<std::string, assets::NormalGreen> known_greens(const Session& s);
[[nodiscard]] bool keep_green(Session& s, const std::string& tool, assets::NormalGreen green, std::string& error);

// What of a payload makes a texture set on an object: pictures or set files of the project (assets/...) or from outside, or a tool's file beside whose name its set stands; empty when it holds anything else.
[[nodiscard]] std::vector<std::string> texture_set_drop(Session& s, const ui::DragData& data);
// A program that JAGE makes write its maps: what is started there, and the table for its export window.
struct TextureTool {
    std::string_view id, title;
    std::string_view file;                        // the name the script is saved under; empty: it is run in a shell
    std::string (*script)(const std::string& folder);  // `folder`: where the maps go, an absolute path
    std::string (*table)();                       // Markdown
};
[[nodiscard]] std::string texture_table();  // the same table in plain words, for every other program
[[nodiscard]] std::span<const TextureTool> texture_tools() noexcept;
[[nodiscard]] const TextureTool* find_texture_tool(std::string_view id) noexcept;
[[nodiscard]] std::string texture_tool_ids();                                   // with commas between them
[[nodiscard]] std::size_t texture_tool_of(std::string_view program) noexcept;  // the tool a set's `tool` names; 0 when it names none

// The fields of the set at `path`; `changed` runs when one was written.
void build_texture_set_fields(Session& s, ui::Element& parent, const std::string& path, const std::function<void()>& changed);
// The window's way to textureset.import: a name that is taken, rivals of one map and an unknown direction of green are asked in a box.
void ask_and_bring_in(Session& s, core::json::Value args);
// The same for a drop of `files` (texture_set_drop) on an object; what comes from outside goes into the folder the Project window shows.
void bring_in_on(Session& s, const std::vector<std::string>& files, scene::LocalId on, std::size_t part);
// The questions of an import that is over; `args`: on and part of the object the sets were meant for.
void ask_texture_sets(Session& s, const core::json::Value& answer, core::json::Value args);

}  // namespace jage::editor
