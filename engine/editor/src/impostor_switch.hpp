#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"

namespace jage::assets { struct AssetRecord; struct Model; }
namespace jage::ui { class Element; }

// One impostor for a whole tree: the switch on a model, a folder of models, a prefab or an entity, and its preview (manual 10 and 15).
namespace jage::editor {

// What the switch or the preview is about: `path` a model or a folder of models below assets/, or a prefab; empty: `entity` of the active document.
struct ImpostorPlace {
    std::string path;
    scene::LocalId entity;
};
// One undo step; its files change beside the frame of a window, and `later` gives a caller that waits the answer.
[[nodiscard]] CommandResult switch_impostors(Session& s, const ImpostorPlace& place, bool on, std::optional<float> screen_fraction);
// Whether the model's import settings ask for one impostor for the whole tree.
[[nodiscard]] bool wants_whole_impostor(assets::Database& db, const assets::AssetRecord& model);
// Gives a model's tree its impostor before it enters a document; false: why it has none.
[[nodiscard]] bool give_whole_impostor(const assets::AssetRecord& record, const assets::Model& model, core::json::Value& tree, std::string& why);

// The previews of this session by place: the picture and its figures, drawn by a child process of a window, else in this one.
struct ImpostorPreviews final : CommandState {
    struct One {
        bool running = false;
        std::uint64_t stamp = 0, revision = 0;  // what it was drawn from; moves with each picture
        std::string error, file;
        assets::Image picture;
        core::json::Value report;
    };
    std::map<std::string, One, std::less<>> by_place;
    std::string busy;                                   // the place whose preview is drawn
    std::optional<std::function<void(Session&)>> next;  // the newest one asked for beside it
    std::uint64_t project = 0, revisions = 0;
};
[[nodiscard]] ImpostorPreviews& impostor_previews(Session& s);
[[nodiscard]] std::string impostor_place_key(Session& s, const ImpostorPlace& place);
// Whether meshes draw from `root` down, and whether one impostor stands for them already.
[[nodiscard]] bool offers_impostor_switch(const scene::Document& doc, scene::LocalId root, bool& on);
// The switch as an inspector shows it, with the preview, what both cost and what stays beside the impostor.
void build_impostor_switch(Session& s, ui::Element& parent, const ImpostorPlace& place, bool on);

}  // namespace jage::editor
