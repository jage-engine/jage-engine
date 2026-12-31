// Sprite sub-assets: the manifest keys of a texture in sprite mode, the table in its import's metadata, grid and alpha slicing and renames (manual 46).
#include "jage_texture_keys.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/profiler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>

JAGE_FP_STRICT_BEGIN

namespace jage::assets {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kPrefix = "sprite:";

bool whole(const Value& v, std::uint64_t max, std::uint64_t& out) {
    if (v.type() != Type::Int || v.as_int() < 0 || static_cast<std::uint64_t>(v.as_int()) > max) return false;
    out = static_cast<std::uint64_t>(v.as_int());
    return true;
}
bool finite_float(const Value& v, float& out) {
    if (!v.is_number()) return false;
    const double d = v.as_double();
    if (!std::isfinite(d) || std::fabs(d) > 1e30) return false;
    out = static_cast<float>(d);
    return std::isfinite(out);
}
bool pivot_coordinate(const Value& v, float& out) { return finite_float(v, out) && out >= -kMaxPivot && out <= kMaxPivot; }
bool read_rect(const Value* v, SpriteRect& out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != 4) return false;
    std::uint64_t n[4];
    for (std::size_t i = 0; i < 4; ++i) if (!whole(v->as_array()[i], 0xFFFFFFFFu, n[i])) return false;
    out = SpriteRect{static_cast<std::uint32_t>(n[0]), static_cast<std::uint32_t>(n[1]), static_cast<std::uint32_t>(n[2]), static_cast<std::uint32_t>(n[3])};
    return true;
}
bool read_pivot(const Value* v, Vec2& out) {
    if (v == nullptr) return true;
    if (v->type() != Type::Array || v->as_array().size() != 2) return false;
    return pivot_coordinate(v->as_array()[0], out.x) && pivot_coordinate(v->as_array()[1], out.y);
}
bool read_border(const Value* v, std::uint16_t (&out)[4]) {
    if (v == nullptr) return true;
    if (v->type() != Type::Array || v->as_array().size() != 4) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        std::uint64_t n = 0;
        if (!whole(v->as_array()[i], 0xFFFFu, n)) return false;
        out[i] = static_cast<std::uint16_t>(n);
    }
    return true;
}
Value rect_json(const SpriteRect& r) {
    return Value(Array{Value(static_cast<std::int64_t>(r.x)), Value(static_cast<std::int64_t>(r.y)), Value(static_cast<std::int64_t>(r.width)), Value(static_cast<std::int64_t>(r.height))});
}
Value pivot_json(const Vec2& p) { return Value(Array{Value(static_cast<double>(p.x)), Value(static_cast<double>(p.y))}); }
Value border_json(const std::uint16_t (&b)[4]) {
    return Value(Array{Value(static_cast<std::int64_t>(b[0])), Value(static_cast<std::int64_t>(b[1])), Value(static_cast<std::int64_t>(b[2])), Value(static_cast<std::int64_t>(b[3]))});
}
Value entry_json(const SpriteDef& d, bool with_name) {
    Object o;
    if (with_name) o.emplace_back("name", Value(d.name));
    o.emplace_back("rect", rect_json(d.rect));
    o.emplace_back("pivot", pivot_json(d.pivot));
    o.emplace_back("border", border_json(d.border));
    return Value(std::move(o));
}
// a sprite's rect inside the image and its border inside the rect
bool check_def(const SpriteDef& d, std::uint32_t width, std::uint32_t height, const std::string& at, std::string& error) {
    const SpriteRect& r = d.rect;
    if (r.width == 0 || r.height == 0 || r.x > width || r.y > height || r.width > width - r.x || r.height > height - r.y) {
        error = at + ".rect lies outside the " + std::to_string(width) + " x " + std::to_string(height) + " image";
        return false;
    }
    if (std::uint32_t{d.border[0]} + d.border[2] > r.width || std::uint32_t{d.border[1]} + d.border[3] > r.height) { error = at + ".border is wider than its rect"; return false; }
    return true;
}
bool parse_mode(const Value* v, SpriteMode& out) {
    if (v == nullptr) { out = SpriteMode::None; return true; }
    if (v->type() != Type::String) return false;
    const std::string& s = v->as_string();
    if (s == "none") out = SpriteMode::None;
    else if (s == "single") out = SpriteMode::Single;
    else if (s == "multiple") out = SpriteMode::Multiple;
    else return false;
    return true;
}
std::string name_rule() { return "must be 1 to " + std::to_string(kMaxSpriteName) + " bytes without '#', '/', '\\', ':' or control characters"; }
bool unique_names(const std::vector<SpriteDef>& sprites, std::string_view key, std::string& error) {
    std::vector<std::pair<std::string_view, std::size_t>> sorted;
    sorted.reserve(sprites.size());
    for (std::size_t i = 0; i < sprites.size(); ++i) {
        if (!sprite_name_ok(sprites[i].name)) { error = std::string(key) + "[" + std::to_string(i) + "].name " + name_rule(); return false; }
        sorted.emplace_back(sprites[i].name, i);
    }
    std::sort(sorted.begin(), sorted.end());
    for (std::size_t i = 1; i < sorted.size(); ++i)
        if (sorted[i].first == sorted[i - 1].first) { error = std::string(key) + "[" + std::to_string(sorted[i].second) + "].name " + std::string(sorted[i].first) + " is taken"; return false; }
    return true;
}
std::string too_many(std::string_view key, std::size_t count) { return std::string(key) + " holds " + std::to_string(count) + " sprites, more than " + std::to_string(kMaxSprites); }

}  // namespace

std::string_view sprite_mode_name(SpriteMode mode) noexcept {
    switch (mode) {
        case SpriteMode::Single: return "single";
        case SpriteMode::Multiple: return "multiple";
        default: return "none";
    }
}
SpriteMode sprite_mode_of(const Value* settings) noexcept {
    SpriteMode mode = SpriteMode::None;
    if (settings == nullptr || settings->type() != Type::Object || !parse_mode(settings->find(texture_keys::sprite_mode), mode)) return SpriteMode::None;
    return mode;
}
std::uint32_t sprite_key_version(const Value* settings) noexcept { return sprite_mode_of(settings) == SpriteMode::None ? 0u : kSpriteTableVersion; }
std::string sprite_subasset_name(std::string_view name) { return std::string(kPrefix) + std::string(name); }
bool sprite_name_ok(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxSpriteName) return false;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F || c == '#' || c == '/' || c == '\\' || c == ':') return false;
    }
    return true;
}

bool parse_sprite_import(const Value& settings, std::uint32_t width, std::uint32_t height, SpriteImport& out, std::string& error, std::string_view stem) {
    out = SpriteImport{};
    if (settings.type() != Type::Object) return true;
    if (!parse_mode(settings.find(texture_keys::sprite_mode), out.mode)) { error = "sprite_mode must be none, single or multiple"; return false; }
    if (out.mode == SpriteMode::None) return true;
    if (const Value* p = settings.find(texture_keys::pixels_per_unit)) {
        if (!finite_float(*p, out.pixels_per_unit) || out.pixels_per_unit < kMinPixelsPerUnit || out.pixels_per_unit > kMaxPixelsPerUnit) { error = "pixels_per_unit must be a number 0.01..10000"; return false; }
    }
    if (const Value* d = settings.find(texture_keys::alpha_dilate); d != nullptr && d->type() != Type::Bool) { error = "alpha_dilate must be true or false"; return false; }
    if (out.mode == SpriteMode::Single) {
        SpriteDef d;
        d.name = std::string(stem);
        d.rect = SpriteRect{0, 0, width, height};
        if (!read_pivot(settings.find(texture_keys::pivot), d.pivot)) { error = "pivot must be [x, y] of numbers -1000..1000"; return false; }
        if (!read_border(settings.find(texture_keys::border), d.border)) { error = "border must be [left, bottom, right, top] of whole numbers 0..65535"; return false; }
        if (!sprite_name_ok(d.name)) { error = "the sprite's name " + d.name + " (the file stem) " + name_rule(); return false; }
        if (!check_def(d, width, height, "sprite", error)) return false;
        out.sprites.push_back(std::move(d));
        return true;
    }
    const Value* list = settings.find(texture_keys::sprites);
    if (list == nullptr) return true;
    if (list->type() != Type::Array) { error = "sprites must be an array of {name, rect, pivot, border}"; return false; }
    if (list->as_array().size() > kMaxSprites) { error = too_many("sprites", list->as_array().size()); return false; }
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& e = list->as_array()[i];
        const std::string at = "sprites[" + std::to_string(i) + "]";
        if (e.type() != Type::Object) { error = at + " must be an object"; return false; }
        SpriteDef d;
        const Value* name = e.find("name");
        if (name == nullptr || name->type() != Type::String) { error = at + ".name must be a string"; return false; }
        d.name = name->as_string();
        if (!read_rect(e.find("rect"), d.rect)) { error = at + ".rect must be [x, y, width, height] of whole numbers"; return false; }
        if (!read_pivot(e.find("pivot"), d.pivot)) { error = at + ".pivot must be [x, y] of numbers -1000..1000"; return false; }
        if (!read_border(e.find("border"), d.border)) { error = at + ".border must be [left, bottom, right, top] of whole numbers 0..65535"; return false; }
        if (!check_def(d, width, height, at, error)) return false;
        out.sprites.push_back(std::move(d));
    }
    return unique_names(out.sprites, "sprites", error);
}

void write_sprite_import(const SpriteImport& in, Object& metadata) {
    std::erase_if(metadata, [](const auto& kv) { return kv.first == "sprites"; });
    if (in.mode == SpriteMode::None) return;
    Array entries;
    for (const SpriteDef& d : in.sprites) entries.push_back(entry_json(d, true));
    metadata.emplace_back("sprites", Value(Object{{"version", Value(static_cast<std::int64_t>(kSpriteTableVersion))},
                                                  {"mode", Value(std::string(sprite_mode_name(in.mode)))},
                                                  {"pixels_per_unit", Value(static_cast<double>(in.pixels_per_unit))},
                                                  {"entries", Value(std::move(entries))}}));
}

bool read_sprite_table(const Value& metadata, SpriteImport& out, std::string& error) {
    out = SpriteImport{};
    const Value* t = metadata.type() == Type::Object ? metadata.find("sprites") : nullptr;
    if (t == nullptr || t->type() != Type::Object) { error = "no sprite table"; return false; }
    std::uint64_t version = 0;
    if (const Value* v = t->find("version"); v == nullptr || !whole(*v, 0xFFFFFFFFu, version) || version != kSpriteTableVersion) { error = "sprite table version is not " + std::to_string(kSpriteTableVersion); return false; }
    if (!parse_mode(t->find("mode"), out.mode) || out.mode == SpriteMode::None) { error = "sprite table mode must be single or multiple"; return false; }
    const Value* ppu = t->find("pixels_per_unit");
    if (ppu == nullptr || !finite_float(*ppu, out.pixels_per_unit) || out.pixels_per_unit < kMinPixelsPerUnit || out.pixels_per_unit > kMaxPixelsPerUnit) { error = "sprite table pixels_per_unit must be 0.01..10000"; return false; }
    const Value* entries = t->find("entries");
    if (entries == nullptr || entries->type() != Type::Array) { error = "sprite table entries must be an array"; return false; }
    if (entries->as_array().size() > kMaxSprites) { error = too_many("sprite table entries", entries->as_array().size()); return false; }
    for (std::size_t i = 0; i < entries->as_array().size(); ++i) {
        const Value& e = entries->as_array()[i];
        const std::string at = "entries[" + std::to_string(i) + "]";
        SpriteDef d;
        const Value* name = e.type() == Type::Object ? e.find("name") : nullptr;
        if (name == nullptr || name->type() != Type::String) { error = at + ".name must be a string"; return false; }
        d.name = name->as_string();
        if (!read_rect(e.find("rect"), d.rect) || d.rect.width == 0 || d.rect.height == 0) { error = at + ".rect must be [x, y, width, height] with a size"; return false; }
        if (e.find("pivot") == nullptr || !read_pivot(e.find("pivot"), d.pivot) || e.find("border") == nullptr || !read_border(e.find("border"), d.border)) { error = at + " needs pivot and border"; return false; }
        if (std::uint32_t{d.border[0]} + d.border[2] > d.rect.width || std::uint32_t{d.border[1]} + d.border[3] > d.rect.height) { error = at + ".border is wider than its rect"; return false; }
        out.sprites.push_back(std::move(d));
    }
    if (out.mode == SpriteMode::Single && out.sprites.size() != 1) { error = "a single sprite table holds one entry"; return false; }
    return unique_names(out.sprites, "entries", error);
}

AssetId find_sprite(const Database& db, std::string_view spec) {
    AssetId id;
    SpriteInfo info;
    if (spec.size() == 16 && (id = AssetId::parse(spec)).valid()) return read_sprite(db, id, info) ? id : AssetId{};
    if (const auto whole = db.find_path(spec); whole != nullptr) return read_sprite(db, whole->id, info) ? whole->id : AssetId{};
    const std::size_t hash = spec.rfind('#');
    if (hash == std::string_view::npos) return {};
    const auto texture = db.find_path(spec.substr(0, hash));
    if (texture == nullptr) return {};
    id = AssetId::sub(texture->id, sprite_subasset_name(spec.substr(hash + 1)));
    return read_sprite(db, id, info) ? info.id : AssetId{};
}

bool read_sprite(const Database& db, AssetId sprite, SpriteInfo& out) {
    out = SpriteInfo{};
    std::shared_ptr<const AssetRecord> r = db.find_subasset_owner(sprite);
    std::string name;
    if (r != nullptr) {
        const AssetId resolved = db.resolve_id(sprite);
        for (const SubAsset& s : r->subassets) if (s.id == resolved) name = s.name;
        if (!name.starts_with(kPrefix)) return false;
        name.erase(0, kPrefix.size());
        out.id = resolved;
    } else {
        r = db.find(sprite);
        if (r == nullptr) return false;
    }
    SpriteImport table;
    std::string error;
    if (!r->imported || r->kind != Kind::Texture || !read_sprite_table(r->metadata, table, error)) return false;
    const SpriteDef* def = nullptr;
    if (name.empty()) {
        if (table.mode != SpriteMode::Single) return false;
        def = &table.sprites.front();
        out.id = AssetId::sub(r->id, sprite_subasset_name(def->name));
    } else {
        for (const SpriteDef& d : table.sprites) if (d.name == name) def = &d;
        if (def == nullptr) return false;
    }
    std::uint64_t w = 0, h = 0;
    const Value* mw = r->metadata.find("width");
    const Value* mh = r->metadata.find("height");
    if (mw == nullptr || mh == nullptr || !whole(*mw, 0xFFFFFFFFu, w) || !whole(*mh, 0xFFFFFFFFu, h)) return false;
    const SpriteRect& rect = def->rect;
    if (rect.x > w || rect.y > h || rect.width > w - rect.x || rect.height > h - rect.y) return false;
    out.texture = r->id;
    out.def = *def;
    out.pixels_per_unit = table.pixels_per_unit;
    out.texture_width = static_cast<std::uint32_t>(w);
    out.texture_height = static_cast<std::uint32_t>(h);
    return true;
}

bool slice_sprite_grid(const Image& image, std::string_view stem, const SpriteGrid& g, std::vector<SpriteDef>& out, std::string& error) {
    out.clear();
    if (g.cell_width == 0 || g.cell_height == 0) { error = "cell must be [width, height] of at least 1 texel"; return false; }
    if (std::uint64_t{g.offset_x} + g.cell_width > image.width || std::uint64_t{g.offset_y} + g.cell_height > image.height) { error = "no cell fits the " + std::to_string(image.width) + " x " + std::to_string(image.height) + " image"; return false; }
    const std::uint64_t columns = (std::uint64_t{image.width} - g.offset_x - g.cell_width) / (std::uint64_t{g.cell_width} + g.spacing_x) + 1;
    const std::uint64_t rows = (std::uint64_t{image.height} - g.offset_y - g.cell_height) / (std::uint64_t{g.cell_height} + g.spacing_y) + 1;
    if (columns * rows > kMaxSprites) { error = "the grid has " + std::to_string(columns * rows) + " cells, more than " + std::to_string(kMaxSprites) + " sprites"; return false; }
    const bool alpha = image.format == PixelFormat::RGBA8 && image.pixels.size() == static_cast<std::size_t>(image.width) * image.height * 4;
    const auto empty = [&](std::uint32_t left, std::uint32_t top) {
        if (!alpha) return false;
        for (std::uint32_t y = top; y < top + g.cell_height; ++y)
            for (std::uint32_t x = left; x < left + g.cell_width; ++x)
                if (image.pixels[(static_cast<std::size_t>(y) * image.width + x) * 4 + 3] != 0) return false;
        return true;
    };
    std::uint32_t n = 0;
    for (std::uint64_t top = g.offset_y; top + g.cell_height <= image.height; top += std::uint64_t{g.cell_height} + g.spacing_y) {
        for (std::uint64_t left = g.offset_x; left + g.cell_width <= image.width; left += std::uint64_t{g.cell_width} + g.spacing_x) {
            const std::string name = std::string(stem) + "_" + std::to_string(n++);
            if (g.skip_empty && empty(static_cast<std::uint32_t>(left), static_cast<std::uint32_t>(top))) continue;
            SpriteDef d;
            d.name = name;
            d.rect = SpriteRect{static_cast<std::uint32_t>(left), static_cast<std::uint32_t>(image.height - top - g.cell_height), g.cell_width, g.cell_height};
            d.pivot = g.pivot;
            if (!sprite_name_ok(d.name)) { error = "the cell name " + d.name + " " + name_rule(); return false; }
            out.push_back(std::move(d));
        }
    }
    return true;
}

namespace {
struct AlphaSpan {
    std::uint32_t left, right;  // inclusive
    std::size_t group;
};

struct AlphaRegion {
    std::uint32_t left, right, top, bottom, first;
    std::size_t parent;
};

bool alpha_at(const Image& image, std::size_t index, std::uint8_t threshold) {
    const auto* pixel = image.pixels.data() + index * image.bytes_per_pixel();
    if (image.format == PixelFormat::RGBA8) return pixel[3] >= threshold;
    if (image.format == PixelFormat::RGBA16) {
        std::uint16_t alpha;
        std::memcpy(&alpha, pixel + 6, sizeof(alpha));
        return alpha >= threshold * 257u;
    }
    float alpha;
    std::memcpy(&alpha, pixel + 12, sizeof(alpha));
    return std::isfinite(alpha) && alpha >= static_cast<float>(threshold) / 255.0f;
}

std::size_t root_of(std::vector<AlphaRegion>& groups, std::size_t i) {
    while (groups[i].parent != i) {
        groups[i].parent = groups[groups[i].parent].parent;
        i = groups[i].parent;
    }
    return i;
}

// Join sorted spans from adjacent rows. Only the current frontier remains live between rows.
bool alpha_regions(const Image& image, const SpriteAlpha& options, std::vector<AlphaRegion>& finished) {
    std::vector<AlphaSpan> previous, current;
    std::vector<AlphaRegion> groups, next;
    const std::uint32_t margin = options.diagonals ? 1u : 0u;
    for (std::uint32_t y = 0; y < image.height; ++y) {
        current.clear();
        std::size_t start = 0;
        const auto visible = [&](std::uint32_t x) {
            return alpha_at(image, static_cast<std::size_t>(y) * image.width + x, options.threshold);
        };
        for (std::uint32_t x = 0; x < image.width;) {
            if (!visible(x)) { ++x; continue; }
            const std::uint32_t left = x++;
            while (x < image.width && visible(x)) ++x;
            const std::uint32_t right = x - 1;
            const std::size_t id = groups.size();
            groups.push_back({left, right, y, y, y * image.width + left, id});
            current.push_back({left, right, id});
            while (start < previous.size() && previous[start].right + margin < left) ++start;
            for (std::size_t i = start; i < previous.size() && previous[i].left <= right + margin; ++i) {
                const std::size_t other = root_of(groups, previous[i].group);
                if (other == id) continue;
                AlphaRegion& part = groups[other];
                part.parent = id;
                AlphaRegion& whole = groups[id];
                whole.first = std::min(whole.first, part.first);
                whole.top = std::min(whole.top, part.top);
                whole.left = std::min(whole.left, part.left);
                whole.right = std::max(whole.right, part.right);
            }
        }
        for (auto& span : current) span.group = root_of(groups, span.group);
        next.clear();
        for (std::size_t i = 0; i < groups.size(); ++i) {
            AlphaRegion& region = groups[i];
            if (region.parent != i) continue;
            if (region.bottom < y) {
                if (finished.size() == kMaxSprites) return false;
                finished.push_back(region);
            } else {
                region.parent = next.size();
                next.push_back(region);
            }
        }
        for (auto& span : current) span.group = groups[span.group].parent;
        groups.swap(next);
        previous.swap(current);
    }
    if (finished.size() + groups.size() > kMaxSprites) return false;
    finished.insert(finished.end(), groups.begin(), groups.end());
    return true;
}
}  // namespace

bool slice_sprite_alpha(const Image& image, std::string_view stem, const SpriteAlpha& options, std::vector<SpriteDef>& out, std::string& error) {
    JAGE_PROFILE_ZONE("sprite.slice.alpha", "assets");
    out.clear();
    if (image.width == 0 || image.height == 0 || image.width > kMaxImageSide || image.height > kMaxImageSide ||
        (image.format != PixelFormat::RGBA8 && image.format != PixelFormat::RGBA16 && image.format != PixelFormat::RGBA32F) ||
        image.pixels.size() != image.row_bytes() * image.height) {
        error = "alpha slicing requires a complete RGBA image";
        return false;
    }
    if (options.threshold == 0) { error = "threshold must be 1..255"; return false; }
    for (float v : {options.pivot.x, options.pivot.y}) {
        if (!std::isfinite(v) || std::fabs(v) > kMaxPivot) { error = "pivot coordinates must be in -1000..1000"; return false; }
    }
    std::vector<AlphaRegion> regions;
    if (!alpha_regions(image, options, regions)) { error = "alpha slicing found more than " + std::to_string(kMaxSprites) + " sprites"; return false; }
    if (regions.empty()) { error = "no texel reaches the alpha threshold"; return false; }
    const std::string prefix = std::string(stem) + "_";
    if (!sprite_name_ok(prefix + std::to_string(regions.size() - 1))) { error = "the region name " + name_rule(); return false; }
    std::sort(regions.begin(), regions.end(), [](const AlphaRegion& a, const AlphaRegion& b) { return a.first < b.first; });
    out.reserve(regions.size());
    for (const auto& r : regions) {
        SpriteDef d;
        d.name = prefix + std::to_string(out.size());
        d.rect = {r.left, image.height - r.bottom - 1, r.right - r.left + 1, r.bottom - r.top + 1};
        d.pivot = options.pivot;
        out.push_back(std::move(d));
    }
    return true;
}

void write_sprite_settings(SpriteMode mode, const std::vector<SpriteDef>& sprites, Value& settings) {
    if (settings.type() != Type::Object) settings = Value(Object{});
    settings.set("sprite_mode", Value(std::string(sprite_mode_name(mode))));
    if (mode != SpriteMode::Multiple) return;
    Array list;
    for (const SpriteDef& d : sprites) list.push_back(entry_json(d, true));
    settings.set("sprites", Value(std::move(list)));
}

bool rename_sprite_in_settings(Value& settings, std::string_view from, std::string_view to, std::string& error) {
    if (sprite_mode_of(&settings) != SpriteMode::Multiple) { error = "the texture is no multiple sprite sheet (sprite_mode multiple)"; return false; }
    if (!sprite_name_ok(to)) { error = "to " + name_rule(); return false; }
    Value* list = nullptr;
    for (auto& [k, v] : settings.as_object()) if (k == "sprites") list = &v;
    if (list == nullptr || list->type() != Type::Array) { error = "the sheet has no sprites"; return false; }
    Value* entry = nullptr;
    for (Value& e : list->as_array()) {
        const Value* n = e.find("name");
        if (n == nullptr || n->type() != Type::String) continue;
        if (n->as_string() == to) { error = "the sheet has a sprite " + std::string(to) + " already"; return false; }
        if (n->as_string() == from) entry = &e;
    }
    if (entry == nullptr) { error = "the sheet has no sprite " + std::string(from); return false; }
    entry->set("name", Value(std::string(to)));
    return true;
}

}  // namespace jage::assets

JAGE_FP_STRICT_END
