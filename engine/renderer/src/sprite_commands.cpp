// source: own, manual 46 "Drawing sprites"

// `jage sprite info`: a texture's sprite table, or one sprite, as the import read it (manual 46).
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value sprite_json(assets::AssetId id, const assets::SpriteDef& d) {
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("name", Value(d.name));
    o.emplace_back("rect", Value(Array{Value(static_cast<std::int64_t>(d.rect.x)), Value(static_cast<std::int64_t>(d.rect.y)), Value(static_cast<std::int64_t>(d.rect.width)), Value(static_cast<std::int64_t>(d.rect.height))}));
    o.emplace_back("pivot", Value(Array{Value(static_cast<double>(d.pivot.x)), Value(static_cast<double>(d.pivot.y))}));
    o.emplace_back("border", Value(Array{Value(static_cast<std::int64_t>(d.border[0])), Value(static_cast<std::int64_t>(d.border[1])), Value(static_cast<std::int64_t>(d.border[2])), Value(static_cast<std::int64_t>(d.border[3]))}));
    return Value(std::move(o));
}

// The texture and, for one sprite, its name: a path, <path>#<name>, a texture id or a sprite id.
bool resolve(assets::Database& db, std::string_view asset, std::shared_ptr<const assets::AssetRecord>& record, std::string& name, std::string& error) {
    name.clear();
    if (const assets::AssetId id = asset.size() == 16 ? assets::AssetId::parse(asset) : assets::AssetId{}; id.valid()) {
        if ((record = db.find(id)) != nullptr) return true;
        if ((record = db.find_subasset_owner(id)) == nullptr) { error = "no texture or sprite has the id " + std::string(asset); return false; }
        const assets::AssetId resolved = db.resolve_id(id);
        for (const assets::SubAsset& s : record->subassets) if (s.id == resolved && s.name.starts_with("sprite:")) name = s.name.substr(7);
        if (name.empty()) { error = std::string(asset) + " is no sprite"; return false; }
        return true;
    }
    if ((record = db.find_path(asset)) != nullptr) return true;
    // a sprite name holds no '#': the last one ends the path
    const std::size_t hash = asset.rfind('#');
    if (hash == std::string_view::npos || (record = db.find_path(asset.substr(0, hash))) == nullptr) { error = "no asset at " + std::string(asset); return false; }
    name = std::string(asset.substr(hash + 1));
    return true;
}

int sprite_info(std::string_view project, std::string_view asset, bool json) {
    if (!platform::exists(platform::join(project, "project.json"))) { std::printf("%s is not a JAGE project (no project.json)\n", std::string(project).c_str()); return 1; }
    assets::Database db(project);
    if (!db.open()) { std::printf("cannot open the project at %s\n", std::string(project).c_str()); return 1; }
    db.set_listing(assets::Listing::Refuse);
    db.scan();
    std::shared_ptr<const assets::AssetRecord> r;
    std::string name, error;
    if (!resolve(db, asset, r, name, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (r->kind != assets::Kind::Texture) { std::printf("%s is no texture\n", r->path.c_str()); return 1; }
    if (!r->imported) { std::printf("%s did not import: %s\n", r->path.c_str(), r->error.c_str()); return 1; }
    assets::SpriteImport table;
    if (r->metadata.find("sprites") == nullptr) { std::printf("%s has no sprites (sprite_mode none)\n", r->path.c_str()); return 1; }
    if (!assets::read_sprite_table(r->metadata, table, error)) { std::printf("%s: malformed sprite table: %s\n", r->path.c_str(), error.c_str()); return 1; }
    std::vector<const assets::SpriteDef*> shown;
    for (const assets::SpriteDef& d : table.sprites) if (name.empty() || d.name == name) shown.push_back(&d);
    if (shown.empty()) { std::printf("%s has no sprite %s\n", r->path.c_str(), name.c_str()); return 1; }
    const Value* width = r->metadata.find("width");
    const Value* height = r->metadata.find("height");
    const std::int64_t w = width != nullptr ? width->as_int() : 0, h = height != nullptr ? height->as_int() : 0;
    if (json) {
        Array list;
        for (const assets::SpriteDef* d : shown) list.push_back(sprite_json(assets::AssetId::sub(r->id, assets::sprite_subasset_name(d->name)), *d));
        Object o;
        o.emplace_back("path", Value(r->path));
        o.emplace_back("texture", Value(r->id.str()));
        o.emplace_back("mode", Value(std::string(assets::sprite_mode_name(table.mode))));
        o.emplace_back("pixels_per_unit", Value(static_cast<double>(table.pixels_per_unit)));
        o.emplace_back("width", Value(w));
        o.emplace_back("height", Value(h));
        o.emplace_back("sprites", Value(std::move(list)));
        std::printf("%s\n", core::json::write(Value(std::move(o))).c_str());
        return 0;
    }
    std::printf("%s %s: sprite_mode %s, %g pixels per unit, %lld x %lld texels, %zu sprites\n", r->path.c_str(), r->id.str().c_str(), std::string(assets::sprite_mode_name(table.mode)).c_str(),
                static_cast<double>(table.pixels_per_unit), static_cast<long long>(w), static_cast<long long>(h), table.sprites.size());
    for (const assets::SpriteDef* d : shown)
        std::printf("  %s %s rect %u %u %u %u pivot %g %g border %u %u %u %u\n", assets::AssetId::sub(r->id, assets::sprite_subasset_name(d->name)).str().c_str(), d->name.c_str(), d->rect.x, d->rect.y,
                    d->rect.width, d->rect.height, static_cast<double>(d->pivot.x), static_cast<double>(d->pivot.y), unsigned{d->border[0]}, unsigned{d->border[1]}, unsigned{d->border[2]}, unsigned{d->border[3]});
    return 0;
}

// The atlas of a profile, its layers' top levels as PNG and its entries as JSON when --out names a folder.
int sprite_pack(std::string_view project, std::string_view atlas, std::string_view profile, std::string_view out) {
    if (!platform::exists(platform::join(project, "project.json"))) { std::printf("%s is not a JAGE project (no project.json)\n", std::string(project).c_str()); return 1; }
    if (profile != "desktop" && profile != "low" && profile != "mobile-astc" && profile != "mobile-etc2") { std::printf("--profile must be desktop, low, mobile-astc or mobile-etc2\n"); return 2; }
    assets::Database db(project);
    if (!db.open()) { std::printf("cannot open the project at %s\n", std::string(project).c_str()); return 1; }
    db.set_listing(assets::Listing::Refuse);
    db.scan();
    assets::SpriteAtlasBlob blob;
    std::string error, warning;
    if (!assets::derive_sprite_atlas(db, atlas, profile, blob, error, &warning)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("%s: profile %s, %zu sprites in %u layers of %u, %u levels, filter %s, compression %s, %s\n", std::string(atlas).c_str(), std::string(profile).c_str(), blob.entries.size(), blob.layer_count, blob.layer_size,
                blob.mip_levels, std::string(assets::texture_filter_name(blob.filter)).c_str(), std::string(assets::texture_compression_name(blob.compression)).c_str(),
                std::string(rhi::format_name(blob.layers.empty() ? rhi::Format::RGBA8Srgb : blob.layers.front().format)).c_str());
    if (!warning.empty()) std::printf("  %s\n", warning.c_str());
    if (out.empty()) return 0;
    if (!platform::create_directories(out)) { std::printf("cannot create %s\n", std::string(out).c_str()); return 1; }
    for (std::uint32_t l = 0; l < blob.layer_count; ++l) {
        assets::Image top;
        const assets::TextureMip& m = blob.layers[l].mips.front();
        if (!assets::decode_texture(blob.layers[l].format, m.width, m.height, m.bytes, top, error)) { std::printf("layer %u: %s\n", l, error.c_str()); return 1; }
        if (!platform::write_file(platform::join(out, "layer_" + std::to_string(l) + ".png"), assets::encode_png(top))) { std::printf("cannot write into %s\n", std::string(out).c_str()); return 1; }
    }
    Array entries;
    for (const assets::SpriteAtlasEntry& e : blob.entries)
        entries.emplace_back(Object{{"id", Value(e.sprite.str())}, {"layer", Value(static_cast<std::int64_t>(e.layer))},
                                    {"rect", Value(Array{Value(static_cast<std::int64_t>(e.x)), Value(static_cast<std::int64_t>(e.y)), Value(static_cast<std::int64_t>(e.width)), Value(static_cast<std::int64_t>(e.height))})},
                                    {"trim", Value(Array{Value(static_cast<std::int64_t>(e.trim_x)), Value(static_cast<std::int64_t>(e.trim_y))})},
                                    {"untrimmed", Value(Array{Value(static_cast<std::int64_t>(e.untrimmed_width)), Value(static_cast<std::int64_t>(e.untrimmed_height))})},
                                    {"border", Value(Array{Value(static_cast<std::int64_t>(e.border[0])), Value(static_cast<std::int64_t>(e.border[1])), Value(static_cast<std::int64_t>(e.border[2])), Value(static_cast<std::int64_t>(e.border[3]))})},
                                    {"pivot", Value(Array{Value(static_cast<double>(e.pivot.x)), Value(static_cast<double>(e.pivot.y))})},
                                    {"pixels_per_unit", Value(static_cast<double>(e.pixels_per_unit))}});
    const std::string text = core::json::write(Value(Object{{"profile", Value(blob.profile.empty() ? std::string(profile) : blob.profile)}, {"layer_size", Value(static_cast<std::int64_t>(blob.layer_size))}, {"layer_count", Value(static_cast<std::int64_t>(blob.layer_count))}, {"entries", Value(std::move(entries))}}));
    const std::vector<std::uint8_t> bytes = assets::serialize_sprite_atlas(blob);
    if (!platform::write_text(platform::join(out, "entries.json"), text) || !platform::write_file(platform::join(out, "atlas.jagespa"), bytes)) { std::printf("cannot write into %s\n", std::string(out).c_str()); return 1; }
    std::printf("  wrote %u layers, entries.json and atlas.jagespa (%zu bytes) into %s\n", blob.layer_count, bytes.size(), std::string(out).c_str());
    return 0;
}

int cmd_sprite(std::span<const std::string_view> args) {
    std::vector<std::string_view> positional;
    bool json = false;
    std::string_view profile = "desktop", out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--profile" && i + 1 < args.size()) profile = args[++i];
        else if (args[i] == "--out" && i + 1 < args.size()) out = args[++i];
        else positional.push_back(args[i]);
    }
    const bool info = positional.size() == 3 && positional[0] == "info", pack = positional.size() == 3 && positional[0] == "pack";
    if (!info && !pack) { std::printf("usage: jage sprite info <project> <asset> [--json] | pack <project> <atlas> [--profile p] [--out <dir>]\n"); return 2; }
    const bool started = jobs::started();
    if (!started) jobs::start();
    const int code = info ? sprite_info(positional[1], positional[2], json) : sprite_pack(positional[1], positional[2], profile, out);
    if (!started) jobs::stop();
    return code;
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("sprite", "renderer", "a texture's sprite sub-assets as its import read them (info), or a sprite atlas packed for a profile with its layers as PNG and its entries as JSON (pack)", "info <project> <asset path, <path>#<name> or id> [--json] | pack <project> <atlas> [--profile desktop|low|mobile-astc|mobile-etc2] [--out <dir>]", &jage::renderer::cmd_sprite, None,
             {.values = "profile", .paths = "out", .flags = "json"});
