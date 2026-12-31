// The sprite table of a built client (manual 46, "Builds"): its JSON form, its reader and the table of a mounted content tree.
#include "jage/assets/sprite_build.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <mutex>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kProfiles[] = {"desktop", "low", "mobile-astc", "mobile-etc2"};

bool parse_key(const Value* v, core::Sha256& out) {
    if (v == nullptr || v->type() != Type::String || v->as_string().size() != 64) return false;
    const std::string& hex = v->as_string();
    for (std::size_t i = 0; i < 32; ++i) {
        const auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
        const int hi = nibble(hex[2 * i]), lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return true;
}

// 16 lowercase hex digits, as AssetId::str writes them; `zero` allows the id 0
bool parse_id(const Value* v, AssetId& out, bool zero) {
    if (v == nullptr || v->type() != Type::String || v->as_string().size() != 16) return false;
    for (const char c : v->as_string()) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    out = AssetId::parse(v->as_string());
    return zero || out.valid();
}

bool parse_u16s(const Value* v, std::size_t count, std::uint16_t* out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != count) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const Value& e = v->as_array()[i];
        if (e.type() != Type::Int || e.as_int() < 0 || e.as_int() > 0xFFFF) return false;
        out[i] = static_cast<std::uint16_t>(e.as_int());
    }
    return true;
}

bool parse_float(const Value& v, double lo, double hi, float& out) {
    if (!v.is_number()) return false;
    const double d = v.as_double();
    if (!std::isfinite(d) || d < lo || d > hi) return false;
    out = static_cast<float>(d);
    return static_cast<double>(out) == d;
}

Value ints(std::initializer_list<std::uint32_t> values) {
    core::json::Array a;
    for (const std::uint32_t v : values) a.emplace_back(static_cast<std::int64_t>(v));
    return Value(std::move(a));
}

bool power_of_two(std::uint32_t v) noexcept { return v != 0 && (v & (v - 1)) == 0; }

}  // namespace

const SpriteBuildAtlas* SpriteBuildTable::atlas(AssetId id) const noexcept {
    const auto it = std::lower_bound(atlases.begin(), atlases.end(), id.value, [](const SpriteBuildAtlas& a, std::uint64_t v) { return a.id.value < v; });
    return it != atlases.end() && it->id == id ? &*it : nullptr;
}

const SpriteBuildSprite* SpriteBuildTable::sprite(AssetId id) const noexcept {
    const auto it = std::lower_bound(sprites.begin(), sprites.end(), id.value, [](const SpriteBuildSprite& s, std::uint64_t v) { return s.id.value < v; });
    if (it != sprites.end() && it->id == id) return &*it;
    const auto single = std::lower_bound(singles.begin(), singles.end(), id.value, [](const auto& p, std::uint64_t v) { return p.first < v; });
    return single != singles.end() && single->first == id.value && single->second < sprites.size() ? &sprites[single->second] : nullptr;
}

std::string sprite_build_table_json(const SpriteBuildTable& table) {
    core::json::Array atlases;
    for (const SpriteBuildAtlas& a : table.atlases) {
        core::json::Object o;
        o.emplace_back("id", Value(a.id.str()));
        o.emplace_back("key", Value(a.key.hex()));
        o.emplace_back("layer_count", Value(static_cast<std::int64_t>(a.layer_count)));
        o.emplace_back("layer_size", Value(static_cast<std::int64_t>(a.layer_size)));
        o.emplace_back("path", Value(a.path));
        o.emplace_back("profile", Value(table.profile));
        atlases.emplace_back(std::move(o));
    }
    core::json::Array sprites;
    for (const SpriteBuildSprite& s : table.sprites) {
        core::json::Object o;
        o.emplace_back("atlas", Value(s.atlas.str()));
        o.emplace_back("border", ints({s.border[0], s.border[1], s.border[2], s.border[3]}));
        o.emplace_back("id", Value(s.id.str()));
        o.emplace_back("layer", Value(static_cast<std::int64_t>(s.layer)));
        o.emplace_back("page", ints({s.page_width, s.page_height}));
        o.emplace_back("pivot", Value(core::json::Array{Value(static_cast<double>(s.pivot.x)), Value(static_cast<double>(s.pivot.y))}));
        o.emplace_back("pixels_per_unit", Value(static_cast<double>(s.pixels_per_unit)));
        o.emplace_back("rect", ints({s.x, s.y, s.width, s.height}));
        o.emplace_back("single", Value(s.single));
        o.emplace_back("size", ints({s.untrimmed_width, s.untrimmed_height}));
        o.emplace_back("texture", Value(s.texture.str()));
        if (s.has_texture_key) o.emplace_back("texture_key", Value(s.texture_key.hex()));
        o.emplace_back("trim", ints({s.trim_x, s.trim_y}));
        sprites.emplace_back(std::move(o));
    }
    core::json::Object o;
    o.emplace_back("atlases", Value(std::move(atlases)));
    o.emplace_back("format", Value(kSpriteBuildTableFormat));
    o.emplace_back("profile", Value(table.profile));
    o.emplace_back("sprites", Value(std::move(sprites)));
    return core::json::write(Value(std::move(o))) + "\n";
}

namespace {
// a Single texture's id stands for its one sprite: one row per texture, and no other sprite's id
bool index_singles(SpriteBuildTable& out, std::string& error) {
    out.singles.clear();
    for (std::uint32_t i = 0; i < out.sprites.size(); ++i) if (out.sprites[i].single) out.singles.emplace_back(out.sprites[i].texture.value, i);
    std::ranges::sort(out.singles);
    for (std::size_t i = 0; i < out.singles.size(); ++i) {
        const AssetId texture{out.singles[i].first};
        if (i > 0 && out.singles[i - 1].first == texture.value) { error = "texture " + texture.str() + " has two Single sprites"; return false; }
        const auto row = std::lower_bound(out.sprites.begin(), out.sprites.end(), texture.value, [](const SpriteBuildSprite& x, std::uint64_t v) { return x.id.value < v; });
        if (row != out.sprites.end() && row->id == texture) { error = "Single texture " + texture.str() + " has the id of sprite " + row->id.str(); return false; }
    }
    return true;
}

// The atlases and sprites of a part beside the table's, each list kept in ascending id; an id both hold is refused.
bool merge_sprite_part(SpriteBuildTable& into, SpriteBuildTable&& part, std::string& error) {
    if (part.profile != into.profile) { error = "is for profile " + part.profile + ", not " + into.profile; return false; }
    const auto by_id = [](const auto& a, const auto& b) { return a.id.value < b.id.value; };
    into.atlases.insert(into.atlases.end(), std::make_move_iterator(part.atlases.begin()), std::make_move_iterator(part.atlases.end()));
    into.sprites.insert(into.sprites.end(), std::make_move_iterator(part.sprites.begin()), std::make_move_iterator(part.sprites.end()));
    std::ranges::sort(into.atlases, by_id);
    std::ranges::sort(into.sprites, by_id);
    for (std::size_t i = 1; i < into.atlases.size(); ++i) if (into.atlases[i].id == into.atlases[i - 1].id) { error = "holds atlas " + into.atlases[i].id.str() + " a second time"; return false; }
    for (std::size_t i = 1; i < into.sprites.size(); ++i) if (into.sprites[i].id == into.sprites[i - 1].id) { error = "holds sprite " + into.sprites[i].id.str() + " a second time"; return false; }
    return index_singles(into, error);
}
}  // namespace

bool parse_sprite_build_table(std::string_view text, SpriteBuildTable& out, std::string& error) {
    out = SpriteBuildTable{};
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = "is not JSON: " + pe.message; return false; }
    if (doc.type() != Type::Object) { error = "is not an object"; return false; }
    const Value* format = doc.find("format");
    if (format == nullptr || format->type() != Type::Int) { error = "has no integer member 'format'"; return false; }
    if (format->as_int() != kSpriteBuildTableFormat) { error = "is format " + std::to_string(format->as_int()) + ", this player reads format " + std::to_string(kSpriteBuildTableFormat); return false; }
    const Value* profile = doc.find("profile");
    if (profile == nullptr || profile->type() != Type::String || std::ranges::find(kProfiles, std::string_view(profile->as_string())) == std::end(kProfiles)) { error = "has no 'profile' of desktop, low, mobile-astc or mobile-etc2"; return false; }
    out.profile = profile->as_string();
    const Value* atlases = doc.find("atlases");
    const Value* sprites = doc.find("sprites");
    if (atlases == nullptr || atlases->type() != Type::Array || atlases->as_array().size() > kMaxSpriteBuildAtlases) { error = "has no array 'atlases' of at most " + std::to_string(kMaxSpriteBuildAtlases); return false; }
    if (sprites == nullptr || sprites->type() != Type::Array || sprites->as_array().size() > kMaxSpriteBuildSprites) { error = "has no array 'sprites' of at most " + std::to_string(kMaxSpriteBuildSprites); return false; }
    for (const Value& v : atlases->as_array()) {
        const std::string where = "atlas " + std::to_string(out.atlases.size());
        if (v.type() != Type::Object) { error = where + " is not an object"; return false; }
        SpriteBuildAtlas a;
        if (!parse_id(v.find("id"), a.id, false)) { error = where + " has no 'id' of 16 hex digits"; return false; }
        if (!out.atlases.empty() && out.atlases.back().id.value >= a.id.value) { error = where + " (" + a.id.str() + ") is not in ascending order of id"; return false; }
        const Value* path = v.find("path");
        std::string folded, why;
        if (path == nullptr || path->type() != Type::String || !platform::fold_relative(path->as_string(), folded, why) || folded != path->as_string() || !is_sprite_atlas_path(folded) ||
            folded.find('\\') != std::string::npos || folded.find(':') != std::string::npos) { error = where + " has no 'path' of a .spriteatlas.json below assets/"; return false; }
        a.path = folded;
        const Value* ap = v.find("profile");
        if (ap == nullptr || ap->type() != Type::String || ap->as_string() != out.profile) { error = where + " has no 'profile' " + out.profile; return false; }
        const Value* size = v.find("layer_size");
        const Value* count = v.find("layer_count");
        if (size == nullptr || size->type() != Type::Int || size->as_int() < 1 || size->as_int() > kSpriteAtlasDesktopCap || !power_of_two(static_cast<std::uint32_t>(size->as_int()))) { error = where + " has no 'layer_size' that is a power of two up to 8192"; return false; }
        if (count == nullptr || count->type() != Type::Int || count->as_int() < 1 || count->as_int() > kMaxSpriteAtlasLayers) { error = where + " has no 'layer_count' from 1 to 256"; return false; }
        a.layer_size = static_cast<std::uint32_t>(size->as_int());
        a.layer_count = static_cast<std::uint32_t>(count->as_int());
        if (!parse_key(v.find("key"), a.key)) { error = where + " has a 'key' that is not 64 hex digits"; return false; }
        out.atlases.push_back(std::move(a));
    }
    for (const Value& v : sprites->as_array()) {
        const std::string where = "sprite " + std::to_string(out.sprites.size());
        if (v.type() != Type::Object) { error = where + " is not an object"; return false; }
        SpriteBuildSprite s;
        if (!parse_id(v.find("id"), s.id, false)) { error = where + " has no 'id' of 16 hex digits"; return false; }
        if (!out.sprites.empty() && out.sprites.back().id.value >= s.id.value) { error = where + " (" + s.id.str() + ") is not in ascending order of id"; return false; }
        if (!parse_id(v.find("atlas"), s.atlas, true) || !parse_id(v.find("texture"), s.texture, false)) { error = where + " has no 'atlas' and 'texture' of 16 hex digits"; return false; }
        const Value* single = v.find("single");
        if (single == nullptr || single->type() != Type::Bool) { error = where + " has no boolean 'single'"; return false; }
        s.single = single->as_bool();
        const Value* layer = v.find("layer");
        if (layer == nullptr || layer->type() != Type::Int || layer->as_int() < 0 || layer->as_int() >= static_cast<std::int64_t>(kMaxSpriteAtlasLayers)) { error = where + " has no 'layer' from 0 to 255"; return false; }
        s.layer = static_cast<std::uint16_t>(layer->as_int());
        std::uint16_t rect[4], trim[2], size[2], page[2];
        if (!parse_u16s(v.find("rect"), 4, rect) || !parse_u16s(v.find("trim"), 2, trim) || !parse_u16s(v.find("size"), 2, size) || !parse_u16s(v.find("page"), 2, page) || !parse_u16s(v.find("border"), 4, s.border)) {
            error = where + " has no 'rect', 'trim', 'size', 'page' and 'border' of integers from 0 to 65535"; return false;
        }
        s.x = rect[0]; s.y = rect[1]; s.width = rect[2]; s.height = rect[3];
        s.trim_x = trim[0]; s.trim_y = trim[1]; s.untrimmed_width = size[0]; s.untrimmed_height = size[1];
        s.page_width = page[0]; s.page_height = page[1];
        if (s.width == 0 || s.height == 0 || std::uint32_t{s.x} + s.width > s.page_width || std::uint32_t{s.y} + s.height > s.page_height) { error = where + " has a 'rect' that is empty or leaves its page"; return false; }
        if (std::uint32_t{s.trim_x} + s.width > s.untrimmed_width || std::uint32_t{s.trim_y} + s.height > s.untrimmed_height) { error = where + " has a 'trim' that leaves its untrimmed 'size'"; return false; }
        if (std::uint32_t{s.border[0]} + s.border[2] > s.untrimmed_width || std::uint32_t{s.border[1]} + s.border[3] > s.untrimmed_height) { error = where + " has a 'border' wider than its 'size'"; return false; }
        const Value* pivot = v.find("pivot");
        if (pivot == nullptr || pivot->type() != Type::Array || pivot->as_array().size() != 2 || !parse_float(pivot->as_array()[0], -1000, 1000, s.pivot.x) || !parse_float(pivot->as_array()[1], -1000, 1000, s.pivot.y)) {
            error = where + " has no 'pivot' of two numbers from -1000 to 1000"; return false;
        }
        const Value* ppu = v.find("pixels_per_unit");
        if (ppu == nullptr || !parse_float(*ppu, 0, 10000, s.pixels_per_unit) || !(s.pixels_per_unit > 0)) { error = where + " has no 'pixels_per_unit' above 0 and at most 10000"; return false; }
        if (s.atlas.valid()) {
            const SpriteBuildAtlas* a = out.atlas(s.atlas);
            if (a == nullptr) { error = where + " names atlas " + s.atlas.str() + ", which the table lacks"; return false; }
            if (s.layer >= a->layer_count || s.page_width != a->layer_size || s.page_height != a->layer_size) { error = where + " lies outside the layers of atlas " + a->path; return false; }
            if (v.find("texture_key") != nullptr) { error = where + " is an atlas member with a 'texture_key'"; return false; }
        } else {
            if (s.layer != 0 || s.trim_x != 0 || s.trim_y != 0 || s.width != s.untrimmed_width || s.height != s.untrimmed_height) { error = where + " is a loose sprite with a layer or a trim"; return false; }
            if (const Value* key = v.find("texture_key"); key != nullptr) {
                if (!parse_key(key, s.texture_key)) { error = where + " has a 'texture_key' that is not 64 hex digits"; return false; }
                s.has_texture_key = true;
            }
        }
        out.sprites.push_back(std::move(s));
    }
    return index_singles(out, error);
}

std::string sprite_format_table_path(const TexturePacks& packs, std::string_view format) {
    if (!packs.formats.empty() && packs.formats.front() == format) return std::string(kSpriteBuildTablePath);
    return "cache/sprites/atlases-" + std::string(format) + ".json";
}

std::string sprite_table_of_texture_table(std::string_view texture_table) {
    constexpr std::string_view prefix = "cache/textures/derived-", suffix = ".json";
    if (texture_table.size() <= prefix.size() + suffix.size() || !texture_table.starts_with(prefix) || !texture_table.ends_with(suffix)) return std::string(kSpriteBuildTablePath);
    return "cache/sprites/atlases-" + std::string(texture_table.substr(prefix.size(), texture_table.size() - prefix.size() - suffix.size())) + ".json";
}

SpriteBuildTableView project_sprite_table(std::string_view project_root) {
    struct Slot { std::weak_ptr<const platform::MountedTree> tree; std::uint64_t revision = 0; SpriteBuildTableView view; };
    static std::mutex mutex;
    static auto* slots = new std::map<std::string, Slot, std::less<>>();
    const std::string table_path = sprite_table_of_texture_table(active_texture_table());
    const std::string root = std::string(project_root) + '\n' + table_path;
    const std::string file = platform::join(std::string(project_root), table_path);
    const platform::detail::MountHit hit = platform::detail::mounted(file);
    if (!hit) return SpriteBuildTableView{};
    const std::lock_guard lock(mutex);
    const std::uint64_t revision = hit.tree->revision();
    if (const auto it = slots->find(root); it != slots->end() && it->second.tree.lock() == hit.tree && it->second.revision == revision) return it->second.view;
    Slot& slot = (*slots)[root];
    slot = Slot{};
    slot.tree = hit.tree;
    slot.revision = revision;
    std::vector<std::string> files;
    for (std::string& f : part_files(project_root, table_path)) if (platform::exists(f)) files.push_back(std::move(f));
    if (files.empty()) return slot.view;
    std::string why, named;
    auto table = std::make_shared<SpriteBuildTable>();
    for (std::size_t i = 0; why.empty() && i < files.size(); ++i) {
        std::string text;
        SpriteBuildTable part;
        named = files[i] == file ? table_path : files[i].substr(std::min(files[i].size(), project_root.size() + 1));
        if (!platform::read_text(files[i], text)) why = "does not read";
        else if (parse_sprite_build_table(text, i == 0 ? *table : part, why) && i > 0) (void)merge_sprite_part(*table, std::move(part), why);
    }
    if (why.empty()) slot.view = SpriteBuildTableView{SpriteBuildTableState::Read, std::move(table), {}};
    else slot.view = SpriteBuildTableView{SpriteBuildTableState::Refused, nullptr, named + " " + why};
    return slot.view;
}

}  // namespace jage::assets
