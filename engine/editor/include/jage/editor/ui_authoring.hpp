#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/session.hpp"

// Creating and editing scene UI documents in the editor (manual 14, "Creating UI"): the starter files, the live document of an
// entity of the active scene, its issues; the commands ui.* use them, the Hierarchy, Project tab and Inspector call the commands.
namespace jage::editor {

// What a create writes: a UI document (markup and stylesheet), a stylesheet, or a panel settings file.
enum class UiFileKind : std::uint8_t { Document, Stylesheet, Panel };

// The default name of a kind: Hud, Styles, Panel.
[[nodiscard]] std::string_view ui_default_name(UiFileKind kind) noexcept;
// Empty when `name` is a name a create takes (ASCII letters, digits, '_' and '-', at most 64: it names the entity and the files),
// else why not, the refused character whole.
[[nodiscard]] std::string ui_name_error(std::string_view name);
// Empty when `folder` is a relative folder below assets a create writes into (any part but empty, ".", "..", control characters and
// names Windows cannot hold), else why not.
[[nodiscard]] std::string ui_folder_error(std::string_view folder);
// The files a create of `kind` named `name` writes in `folder` below assets.
[[nodiscard]] std::vector<std::string> ui_file_paths(UiFileKind kind, std::string_view folder, std::string_view name);
// Empty when a create of `kind` named `name` in `folder` can write now: name, folder, each file checked below the project's resolved
// root (a link that leaves the project is refused), no file there yet, and for a document an open scene and no play; else why not.
[[nodiscard]] std::string ui_create_error(Session& s, UiFileKind kind, std::string_view folder, std::string_view name);
// The first of base, base2, base3 ... none of whose files exists in `folder` below the session's assets.
[[nodiscard]] std::string free_ui_name(Session& s, UiFileKind kind, std::string_view folder);
// The starter text of a file a create writes, `name` filled in.
[[nodiscard]] std::string ui_starter(UiFileKind kind, std::string_view path, std::string_view name);

// The entity of the active scene whose UiDocument uses the file at `path` below assets, the selected one first; not valid, with the reason, when
// none does. Reads no file: sheets a markup or a theme names are looked up in the live documents, and `unsure` says that one does not stand yet.
[[nodiscard]] scene::LocalId ui_document_using(Session& s, std::string_view path, std::string& why, bool& unsure);
// The live document of an entity of the active scene: the play world's in play, else the edit mirror's; 0 when none stands.
[[nodiscard]] std::uint64_t ui_document_of(Session& s, scene::LocalId id);
// A document's issues as "<path>:<line>: <message>", the path below assets of the file the issue is in.
[[nodiscard]] std::vector<std::string> ui_document_issues(std::uint64_t document);

}  // namespace jage::editor
