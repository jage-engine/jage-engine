// Sprite atlas documents and packing: sprite.atlas.create, sprite.atlas.include and sprite.pack (manual 46).
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "edit_step.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

// a list argument: one path or an array of paths
bool paths_arg(const CommandArgs& a, std::string_view key, std::vector<std::string>& out, std::string& error) {
    out.clear();
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (v->type() == Type::String) { out.push_back(v->as_string()); return true; }
    if (v->type() != Type::Array) { error = std::string(key) + ": a path or an array of paths below assets/"; return false; }
    for (const Value& p : v->as_array()) {
        if (p.type() != Type::String || p.as_string().empty()) { error = std::string(key) + ": a path or an array of paths below assets/"; return false; }
        out.push_back(p.as_string());
    }
    return true;
}
bool write_atlas(Session& s, std::string_view path, const assets::SpriteAtlasDocument& doc, std::optional<core::ContentHash> read_as, std::string& error) {
    EditStep step(s, "Edit " + std::string(platform::file_name(path)));
    if (!step.write("assets/" + std::string(path), assets::sprite_atlas_json(doc), read_as, error)) return false;
    return step.flush_files(error) && take_in(s, {std::string(path)}, error) && step.done(error);
}
bool read_atlas(Session& s, std::string_view path, assets::SpriteAtlasDocument& doc, std::optional<core::ContentHash>& read_as, std::string& error) {
    std::string full, text;
    if (!s.assets()->file(path, full, error)) return false;
    if (!read_guarded_file(s, "assets/" + std::string(path), text, read_as, error) || !read_as.has_value()) { error = "no atlas at " + std::string(path); return false; }
    if (!assets::parse_sprite_atlas(text, doc, error)) { error = std::string(path) + ": " + error; return false; }
    return true;
}
Value atlas_value(std::string_view path, const assets::SpriteAtlasDocument& doc) {
    Value v;
    core::json::ParseError pe;
    (void)core::json::parse(assets::sprite_atlas_json(doc), v, pe);
    Object o;
    o.emplace_back("path", Value(std::string(path)));
    o.emplace_back("atlas", std::move(v));
    return Value(std::move(o));
}

CommandResult sprite_atlas_create(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    const auto hold = s.asset_lock();
    const std::string path = a.str("path");
    if (!assets::is_sprite_atlas_path(path)) return CommandResult::fail("path must end in .spriteatlas.json");
    std::string full, error;
    if (!s.assets()->file(path, full, error)) return CommandResult::fail(error);
    if (platform::exists(full)) return CommandResult::fail(path + " exists already");
    assets::SpriteAtlasDocument doc;
    if (!paths_arg(a, "include", doc.include, error)) return CommandResult::fail(error);
    if (!write_atlas(s, path, doc, std::nullopt, error)) return CommandResult::fail(error);
    return CommandResult::success(atlas_value(path, doc));
}

CommandResult sprite_atlas_include(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    const auto hold = s.asset_lock();
    const std::string path = a.str("atlas");
    if (!assets::is_sprite_atlas_path(path)) return CommandResult::fail("atlas must end in .spriteatlas.json");
    assets::SpriteAtlasDocument doc;
    std::optional<core::ContentHash> read_as;
    std::string error;
    if (!read_atlas(s, path, doc, read_as, error)) return CommandResult::fail(error);
    std::vector<std::string> add, remove, exclude;
    if (!paths_arg(a, "add", add, error) || !paths_arg(a, "remove", remove, error) || !paths_arg(a, "exclude", exclude, error)) return CommandResult::fail(error);
    for (const std::string& p : add) if (std::ranges::find(doc.include, p) == doc.include.end()) doc.include.push_back(p);
    for (const std::string& p : remove) { std::erase(doc.include, p); std::erase(doc.exclude, p); }
    for (const std::string& p : exclude) if (std::ranges::find(doc.exclude, p) == doc.exclude.end()) doc.exclude.push_back(p);
    if (!write_atlas(s, path, doc, read_as, error)) return CommandResult::fail(error);
    return CommandResult::success(atlas_value(path, doc));
}

CommandResult sprite_pack(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    const auto hold = s.asset_lock();
    const std::string path = a.str("atlas"), profile = a.str("profile", "desktop");
    if (profile != "desktop" && profile != "low" && profile != "mobile-astc" && profile != "mobile-etc2") return CommandResult::fail("profile must be desktop, low, mobile-astc or mobile-etc2");
    assets::SpriteAtlasBlob blob;
    std::string error, warning;
    if (!assets::derive_sprite_atlas(*s.assets(), path, profile, blob, error, &warning)) return CommandResult::fail(error);
    std::vector<std::uint64_t> per_layer(blob.layer_count, 0), used(blob.layer_count, 0);
    for (const assets::SpriteAtlasEntry& e : blob.entries) { ++per_layer[e.layer]; used[e.layer] += std::uint64_t{e.width} * e.height; }
    Array layers;
    std::uint64_t total = 0;
    for (std::uint32_t l = 0; l < blob.layer_count; ++l) {
        total += used[l];
        layers.emplace_back(Object{{"sprites", Value(static_cast<std::int64_t>(per_layer[l]))},
                                   {"fill", Value(static_cast<double>(used[l]) / (static_cast<double>(blob.layer_size) * blob.layer_size))}});
    }
    Object o;
    o.emplace_back("atlas", Value(path));
    o.emplace_back("profile", Value(profile));
    o.emplace_back("sprites", Value(static_cast<std::int64_t>(blob.entries.size())));
    o.emplace_back("layer_size", Value(static_cast<std::int64_t>(blob.layer_size)));
    o.emplace_back("layer_count", Value(static_cast<std::int64_t>(blob.layer_count)));
    o.emplace_back("mip_levels", Value(static_cast<std::int64_t>(blob.mip_levels)));
    o.emplace_back("fill", Value(static_cast<double>(total) / (static_cast<double>(blob.layer_size) * blob.layer_size * blob.layer_count)));
    o.emplace_back("filter", Value(std::string(assets::texture_filter_name(blob.filter))));
    o.emplace_back("compression", Value(std::string(assets::texture_compression_name(blob.compression))));
    o.emplace_back("format", Value(std::string(rhi::format_name(blob.layers.empty() ? rhi::Format::RGBA8Srgb : blob.layers.front().format))));
    o.emplace_back("layers", Value(std::move(layers)));
    if (!warning.empty()) o.emplace_back("warning", Value(warning));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kSpriteAtlasCreate[] = {
    {"path", "string", "the new document's path below assets/, ending in .spriteatlas.json", true},
    {"include", "any", "a path or an array of paths below assets/: texture files or folders whose sprite-mode textures join", false}};
constexpr CommandParam kSpriteAtlasInclude[] = {
    {"atlas", "string", "the atlas document's path below assets/", true},
    {"add", "any", "paths to add to include", false},
    {"remove", "any", "paths to remove from include and exclude", false},
    {"exclude", "any", "paths to add to exclude", false}};
constexpr CommandParam kSpritePack[] = {
    {"atlas", "string", "the atlas document's path below assets/", true},
    {"profile", "string", "desktop (default), low, mobile-astc or mobile-etc2; every profile is checked", false}};
}  // namespace

void link_sprite_atlas_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("sprite.atlas.create", "New Sprite Atlas", "Asset", "", "writes a new .spriteatlas.json document with the given include list and the default keys", kSpriteAtlasCreate, &sprite_atlas_create, true, false, true, None);
JAGE_EDITOR_COMMAND("sprite.atlas.include", "Edit Sprite Atlas Members", "Asset", "", "adds or removes include paths and adds exclude paths of a sprite atlas document", kSpriteAtlasInclude, &sprite_atlas_include, true, false, true, None);
JAGE_EDITOR_COMMAND("sprite.pack", "Pack Sprite Atlas", "Asset", "", "packs an atlas for a profile through the derivation cache after checking every profile: layers, sprites per layer, fill share, the resolved filter, compression and format", kSpritePack, &sprite_pack, true, false, false, None);
