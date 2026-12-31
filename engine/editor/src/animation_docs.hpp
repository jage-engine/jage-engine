#pragma once
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

// Animation documents (graph, clip, avatar, pose database) read and written by the commands anim.*, each write with its undo step
// (animation_panels.cpp).
namespace jage::editor::anim_docs {
using core::json::Value;

inline Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    core::json::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}
inline Value num(double v) { return Value(v); }

// a file below assets/ as assets_path checks it; empty when refused
[[nodiscard]] std::string file_of(Session& s, const std::string& path);
[[nodiscard]] bool below_assets(Session& s, const std::string& path, std::string_view ext);
[[nodiscard]] bool read_doc(Session& s, const std::string& path, Value& v, std::string& error, std::string* raw = nullptr, std::optional<core::ContentHash>* read_as = nullptr);
[[nodiscard]] CommandResult write_doc(Session& s, const std::string& path, const Value& doc, const std::string& before, std::optional<core::ContentHash> read_as, Value result);

[[nodiscard]] bool is_asset_id(std::string_view t);  // 16 hex digits
// the record of the asset a path below the assets folder names, or null with the error
[[nodiscard]] std::shared_ptr<const assets::AssetRecord> record_at(Session& s, std::string_view what, const std::string& path, std::string& error);
// the asset id a graph stores for a clip: an id as given, a .clip.json's own id, or the id of a model's take (`ref` the model, `take` the clip in it)
[[nodiscard]] bool clip_id_of(Session& s, const std::string& ref, const std::string& take, std::string& id, std::string& error);
// what the parts of a modifier on a figure do now and why one rests; 0: the parts of its graph's states
[[nodiscard]] Value modifier_parts(const ecs::World& world, ecs::Entity figure, std::uint64_t modifier);
// the asset id a layer stores for an avatar mask: empty (every bone), an id as given, or the id of an .avatarmask.json
[[nodiscard]] bool mask_id_of(Session& s, const std::string& ref, std::string& id, std::string& error);

}  // namespace jage::editor::anim_docs
