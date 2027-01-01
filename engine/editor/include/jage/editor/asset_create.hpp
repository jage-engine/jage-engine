#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

// Creating assets, scenes, prefabs and scripts from the Project window, CLI and MCP (manual 14, "Project window").
namespace jage::scene {
class Document;
}
namespace jage::ui {
class Element;
}

namespace jage::editor {

enum class AssetCreateKind : std::uint8_t { Material, VolumeProfile, SoundGroup };

// The default base name, default folder below assets/ and file extension of each kind.
[[nodiscard]] std::string_view asset_create_default_name(AssetCreateKind kind) noexcept;
[[nodiscard]] std::string_view asset_create_default_folder(AssetCreateKind kind) noexcept;
[[nodiscard]] std::string_view asset_create_extension(AssetCreateKind kind) noexcept;

// Empty when `name` is valid as a new asset or document base name, else why not.
[[nodiscard]] std::string asset_create_name_error(std::string_view name);
// The path below assets/ that a create of `kind` named `name` writes in `folder`.
[[nodiscard]] std::string asset_create_path(AssetCreateKind kind, std::string_view folder, std::string_view name);
// Empty when a create of `kind` named `name` in `folder` can write now, else why not.
[[nodiscard]] std::string asset_create_error(Session& s, AssetCreateKind kind, std::string_view folder, std::string_view name);
// The first of base, base2, base3 ... not taken in `folder` below assets/.
[[nodiscard]] std::string free_asset_create_name(Session& s, AssetCreateKind kind, std::string_view folder);

// The inline name prompt in the Project window for Material, Volume Profile and Sound Group creation.
class NewAssetPrompt {
public:
    void open(Session& s, AssetCreateKind kind, std::string_view folder = {});
    void close() noexcept { open_ = false; }
    [[nodiscard]] bool active() const noexcept { return open_; }
    void build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created);
    [[nodiscard]] bool create(Session& s, const std::function<void(const std::string&)>& created);

private:
    AssetCreateKind kind_ = AssetCreateKind::Material;
    std::string folder_, name_, refused_;
    bool open_ = false;
};

// Populates a new scene document with the template Camera and directional Sun.
void populate_default_scene(scene::Document& doc);
// Populates a new scene document for a 2D project with an orthographic 2D Camera.
void populate_default_2d_scene(scene::Document& doc);

// Builds starter source text and extension for a cpp, cs or graph script.
[[nodiscard]] std::string build_script_source(std::string_view kind, std::string_view name, std::string& ext, std::string& error);

// script.new's `folder` as a path below source/ ("" for source/ itself); false with the reason for one that leaves it.
[[nodiscard]] bool script_folder(std::string_view given, std::string& below_source, std::string& error);

// asset.document.rename as a person gives it in the window: asked about what stays, the search and the files beside the frame. `then` hears the
// folder the document has now, below the project, empty when it kept its name.
void ask_and_rename_document(Session& s, const std::string& path, const std::string& name, std::function<void(Session&, const std::string& path)> then);

// asset.document.delete as a person gives it in the window: asked with the users, beside the frame. `then` hears of a delete that was made.
void ask_and_delete_documents(Session& s, const std::vector<std::string>& paths, std::function<void(Session&)> then);

// Checks whether a Project-window creation command is currently refused and why.
[[nodiscard]] std::string asset_create_refusal(const Session& s, std::string_view command);

}  // namespace jage::editor
