#include "jage/assets/texture_table.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Type;
using core::json::Value;

std::atomic<std::uint64_t> g_table_reads{0};

bool parse_hex_key(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nibble(hex[2 * i]), lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return true;
}

// A key names a file below assets/ as fold_relative folds it; the folded form is the key.
bool safe_relative(std::string_view p, std::string& folded) {
    std::string error;
    return platform::fold_relative(p, folded, error);
}

bool valid_model_texture_slot(std::string_view slot) {
    for (std::string_view prefix : {"color:", "normal:", "occlusion:", "mr:", "map-occlusion:", "map-mr:"}) {
        if (slot.starts_with(prefix) && slot.size() > prefix.size()) return true;
    }
    return false;
}

bool valid_terrain_array_kind(std::string_view kind) {
    return kind == "splat" || kind == "normal" || kind == "mask" || kind == "control" || kind == "holes";
}

bool parse_terrain_array_format(std::string_view name, rhi::Format& out) {
    for (const rhi::Format f : {rhi::Format::RGBA8Srgb, rhi::Format::RGBA8Unorm, rhi::Format::R16Unorm, rhi::Format::RG16Unorm, rhi::Format::RGBA16Unorm, rhi::Format::RGBA16Float}) {
        if (name == rhi::format_name(f)) { out = f; return true; }
    }
    return false;
}

struct Slot {
    std::weak_ptr<const platform::MountedTree> tree;  // the mount it was read from: a remount at the root reads again
    TextureTableState state = TextureTableState::Absent;
    std::shared_ptr<const TextureTable> table;
    std::string error;
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;  // the tree's revision it was read at: a grown tree reads its parts
    std::shared_ptr<const TextureTable> read;  // what the files said, kept while a manifest lacks a row
    std::string lacked;  // the row the manifest handed in lacked: one that has it checks again
};

// The first row whose asset the manifest has no live entry of, as the reason and the path; empty when all have one.
std::string manifest_lacks(const TextureTable& table, const Manifest& manifest, std::string& path) {
    const auto absent = [&](const std::string& row) { const ManifestEntry* m = manifest.find_path(row); return m == nullptr || m->missing; };
    for (const auto& kv : table.textures) if (absent(kv.first)) { path = kv.first; return "names assets/" + kv.first + ", which the manifest has no texture of"; }
    for (const auto& kv : table.model_textures) if (absent(kv.first)) { path = kv.first; return "names model assets/" + kv.first + ", which the manifest lacks"; }
    for (const auto& kv : table.terrain_arrays) if (absent(kv.first)) { path = kv.first; return "names terrain material assets/" + kv.first + ", which the manifest lacks"; }
    return {};
}

// The view of a table read whole, checked against `manifest`; Broken is said once per verdict.
TextureTableView check_slot(Slot& slot, std::string_view table_path, const Manifest& manifest) {
    slot.lacked.clear();
    if (std::string why = manifest_lacks(*slot.read, manifest, slot.lacked); !why.empty()) {
        slot.state = TextureTableState::Broken;
        slot.table = nullptr;
        slot.error = std::string(table_path) + " " + why + ": the textures whose sources this build stripped do not bind";
        core::emit(core::Severity::Error, "assets", slot.error);
        return TextureTableView{slot.state, nullptr, slot.error, slot.generation};
    }
    slot.state = TextureTableState::Ready;
    slot.table = slot.read;
    slot.error.clear();
    return TextureTableView{slot.state, slot.table, {}, slot.generation};
}

// The rows of a part beside the table's; a path or model either already names is refused.
bool merge_texture_part(TextureTable& into, TextureTable&& part, std::string& why) {
    if (part.profile != into.profile) { why = "is for profile " + part.profile + ", not " + into.profile; return false; }
    for (auto& [path, e] : part.textures) if (!into.textures.emplace(path, std::move(e)).second) { why = "names assets/" + path + " a second time"; return false; }
    for (auto& [path, e] : part.model_textures) if (!into.model_textures.emplace(path, std::move(e)).second) { why = "names model assets/" + path + " a second time"; return false; }
    for (auto& [path, e] : part.terrain_arrays) if (!into.terrain_arrays.emplace(path, std::move(e)).second) { why = "names terrain material assets/" + path + " a second time"; return false; }
    return true;
}

std::atomic<std::uint64_t> g_generation{0};

}  // namespace

bool parse_texture_table(std::string_view text, TextureTable& out, std::string& error) {
    out = TextureTable{};
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = "is not JSON: " + pe.message; return false; }
    if (doc.type() != Type::Object) { error = "is not an object"; return false; }
    const Value* format = doc.find("format");
    if (format == nullptr || format->type() != Type::Int) { error = "has no integer member 'format'"; return false; }
    const std::int64_t table_format = format->as_int();
    if (table_format != 2 && table_format != kTextureTableFormat) { error = "is format " + std::to_string(table_format) + ", this player reads format 2 or " + std::to_string(kTextureTableFormat); return false; }
    const Value* profile = doc.find("profile");
    if (profile == nullptr || profile->type() != Type::String || profile->as_string().empty()) { error = "has no string member 'profile'"; return false; }
    out.profile = profile->as_string();
    const Value* textures = doc.find("textures");
    if (textures == nullptr || textures->type() != Type::Object) { error = "has no object member 'textures'"; return false; }
    for (const auto& [path, e] : textures->as_object()) {
        const std::string where = "textures '" + path + "'";
        std::string folded;
        if (!safe_relative(path, folded)) { error = where + " is not a path inside assets/"; return false; }
        if (e.type() != Type::Object) { error = where + " is not an object"; return false; }
        TextureTableEntry entry;
        const Value* source = e.find("source");
        if (source == nullptr || source->type() != Type::Bool) { error = where + " has no boolean member 'source'"; return false; }
        entry.source = source->as_bool();
        const Value* keys = e.find("keys");
        if (keys == nullptr || keys->type() != Type::Array || keys->as_array().empty()) { error = where + " has no array member 'keys' with a key"; return false; }
        for (const Value& k : keys->as_array()) {
            core::Sha256 key;
            if (k.type() != Type::String || !parse_hex_key(k.as_string(), key)) { error = where + " has a key that is not 64 hex digits"; return false; }
            entry.keys.push_back(key);
        }
        if (const Value* bp = e.find("by_path"); bp != nullptr) {
            if (bp->type() != Type::String || !parse_hex_key(bp->as_string(), entry.by_path)) { error = where + " has a 'by_path' that is not 64 hex digits"; return false; }
            if (std::find(entry.keys.begin(), entry.keys.end(), entry.by_path) == entry.keys.end()) { error = where + " has a 'by_path' its keys do not list"; return false; }
            entry.has_by_path = true;
        }
        if (table_format == 2 && !entry.source && !entry.has_by_path) { error = where + " has source false without 'by_path'"; return false; }
        if (!out.textures.emplace(std::move(folded), std::move(entry)).second) { error = where + " is listed twice"; return false; }
    }
    const Value* models = doc.find("model_textures");
    if (models == nullptr || models->type() != Type::Object) { error = "has no object member 'model_textures'"; return false; }
    for (const auto& [mpath, mobj] : models->as_object()) {
        const std::string where = "model_textures '" + mpath + "'";
        std::string folded;
        if (!safe_relative(mpath, folded)) { error = where + " is not a path inside assets/"; return false; }
        if (mobj.type() != Type::Object) { error = where + " is not an object"; return false; }
        std::map<std::string, core::Sha256, std::less<>> slots;
        for (const auto& [slot, kval] : mobj.as_object()) {
            if (!valid_model_texture_slot(slot)) { error = where + " has an invalid role key '" + slot + "'"; return false; }
            core::Sha256 key;
            if (kval.type() != Type::String || !parse_hex_key(kval.as_string(), key)) { error = where + " '" + slot + "' is not 64 hex digits"; return false; }
            if (!slots.emplace(slot, key).second) { error = where + " '" + slot + "' is listed twice"; return false; }
        }
        if (!out.model_textures.emplace(std::move(folded), std::move(slots)).second) { error = where + " is listed twice"; return false; }
    }
    if (const Value* tarrays = doc.find("terrain_arrays"); tarrays != nullptr) {
        if (tarrays->type() != Type::Object) { error = "has non-object member 'terrain_arrays'"; return false; }
        for (const auto& [mpath, mobj] : tarrays->as_object()) {
            const std::string where = "terrain_arrays '" + mpath + "'";
            std::string folded;
            if (!safe_relative(mpath, folded)) { error = where + " is not a path inside assets/"; return false; }
            if (mobj.type() != Type::Object) { error = where + " is not an object"; return false; }
            std::map<std::string, TerrainArrayEntry, std::less<>> kinds;
            for (const auto& [kind, kobj] : mobj.as_object()) {
                const std::string kwhere = where + " '" + kind + "'";
                if (!valid_terrain_array_kind(kind)) { error = kwhere + " has an invalid array kind"; return false; }
                if (kobj.type() != Type::Object) { error = kwhere + " is not an object"; return false; }
                TerrainArrayEntry entry;
                const Value* w = kobj.find("width");
                const Value* h = kobj.find("height");
                if (w == nullptr || w->type() != Type::Int || w->as_int() <= 0 || w->as_int() > 16384 || h == nullptr || h->type() != Type::Int || h->as_int() <= 0 || h->as_int() > 16384) {
                    error = kwhere + " has invalid width or height";
                    return false;
                }
                entry.width = static_cast<std::uint32_t>(w->as_int());
                entry.height = static_cast<std::uint32_t>(h->as_int());
                const Value* fmt = kobj.find("format");
                if (fmt == nullptr || fmt->type() != Type::String || !parse_terrain_array_format(fmt->as_string(), entry.format)) {
                    error = kwhere + " has an invalid format";
                    return false;
                }
                const Value* keys = kobj.find("keys");
                if (keys == nullptr || keys->type() != Type::Array || keys->as_array().empty()) {
                    error = kwhere + " has no array member 'keys' with a key";
                    return false;
                }
                for (const Value& kv : keys->as_array()) {
                    core::Sha256 key;
                    if (kv.type() != Type::String || !parse_hex_key(kv.as_string(), key)) { error = kwhere + " has a key that is not 64 hex digits"; return false; }
                    entry.keys.push_back(key);
                }
                if (!kinds.emplace(kind, std::move(entry)).second) { error = kwhere + " is listed twice"; return false; }
            }
            if (!out.terrain_arrays.emplace(std::move(folded), std::move(kinds)).second) { error = where + " is listed twice"; return false; }
        }
    }
    return true;
}

std::string texture_table_json(const TextureTable& table) {
    core::json::Object textures;
    for (const auto& [path, e] : table.textures) {
        std::vector<std::string> hex;
        for (const core::Sha256& k : e.keys) hex.push_back(k.hex());
        std::sort(hex.begin(), hex.end());
        hex.erase(std::unique(hex.begin(), hex.end()), hex.end());
        core::json::Array keys;
        for (std::string& h : hex) keys.emplace_back(std::move(h));
        core::json::Object o;
        if (e.has_by_path) o.emplace_back("by_path", Value(e.by_path.hex()));
        o.emplace_back("keys", Value(std::move(keys)));
        o.emplace_back("source", Value(e.source));
        textures.emplace_back(path, Value(std::move(o)));
    }
    core::json::Object models;
    for (const auto& [mpath, slots] : table.model_textures) {
        core::json::Object so;
        for (const auto& [slot, key] : slots) so.emplace_back(slot, Value(key.hex()));
        models.emplace_back(mpath, Value(std::move(so)));
    }
    core::json::Object o;
    bool omits_by_path = false;
    for (const auto& [_, e] : table.textures) if (!e.source && !e.has_by_path) { omits_by_path = true; break; }
    o.emplace_back("format", Value(omits_by_path ? kTextureTableFormat : 2));
    o.emplace_back("model_textures", Value(std::move(models)));
    o.emplace_back("profile", Value(table.profile));
    if (!table.terrain_arrays.empty()) {
        core::json::Object tarrays;
        for (const auto& [mpath, kinds] : table.terrain_arrays) {
            core::json::Object ko;
            for (const auto& [kind, entry] : kinds) {
                core::json::Array keys;
                for (const core::Sha256& k : entry.keys) keys.emplace_back(k.hex());
                core::json::Object eo;
                eo.emplace_back("format", Value(std::string(rhi::format_name(entry.format))));
                eo.emplace_back("height", Value(static_cast<std::int64_t>(entry.height)));
                eo.emplace_back("keys", Value(std::move(keys)));
                eo.emplace_back("width", Value(static_cast<std::int64_t>(entry.width)));
                ko.emplace_back(kind, Value(std::move(eo)));
            }
            tarrays.emplace_back(mpath, Value(std::move(ko)));
        }
        o.emplace_back("terrain_arrays", Value(std::move(tarrays)));
    }
    o.emplace_back("textures", Value(std::move(textures)));
    return core::json::write(Value(std::move(o)));
}

namespace {
std::mutex& active_table_mutex() {
    static std::mutex m;
    return m;
}
std::string& active_table_path() {
    static auto* path = new std::string(kTextureTablePath);
    return *path;
}
}  // namespace

void set_active_texture_table(std::string_view relative_path) {
    const std::lock_guard lock(active_table_mutex());
    active_table_path() = relative_path.empty() ? std::string(kTextureTablePath) : std::string(relative_path);
}

std::string active_texture_table() {
    const std::lock_guard lock(active_table_mutex());
    return active_table_path();
}

bool read_texture_packs(const core::json::Value& settings, TexturePacks& out, std::string& error) {
    out = TexturePacks{};
    const core::json::Value* player = settings.find("player");
    const core::json::Value* list = player != nullptr ? player->find("android_textures") : nullptr;
    if (list == nullptr) return true;
    std::string shown = core::json::write(*list);
    while (!shown.empty() && shown.back() == '\n') shown.pop_back();
    const std::string refused = "player.android_textures is " + shown + ": a list of distinct \"astc\" and \"etc2\", at least one";
    if (list->type() != core::json::Type::Array || list->as_array().empty()) { error = refused; return false; }
    out.formats.clear();
    for (const core::json::Value& v : list->as_array()) {
        if (v.type() != core::json::Type::String || texture_format_profile(v.as_string()).empty() ||
            std::find(out.formats.begin(), out.formats.end(), v.as_string()) != out.formats.end()) { error = refused; return false; }
        out.formats.push_back(v.as_string());
    }
    return true;
}

std::string_view texture_format_profile(std::string_view format) noexcept {
    return format == "astc" ? std::string_view("mobile-astc") : format == "etc2" ? std::string_view("mobile-etc2") : std::string_view();
}

std::string texture_format_table_path(const TexturePacks& packs, std::string_view format) {
    if (!packs.formats.empty() && packs.formats.front() == format) return std::string(kTextureTablePath);
    return "cache/textures/derived-" + std::string(format) + ".json";
}

std::string texture_format_pack(std::string_view format) { return "jage.textures-" + std::string(format); }

rhi::Format texture_format_probe(std::string_view format) noexcept { return format == "etc2" ? rhi::Format::Etc2Rgb8Srgb : rhi::Format::ASTC6x6Srgb; }

TextureTableView project_texture_table(std::string_view project_root, const Manifest& manifest) {
    static std::mutex mutex;
    static auto* slots = new std::map<std::string, Slot, std::less<>>();
    const std::string table_path = active_texture_table();
    const std::string root = std::string(project_root) + '\n' + table_path;
    const std::string file = platform::join(std::string(project_root), table_path);
    const platform::detail::MountHit hit = platform::detail::mounted(file);
    if (!hit) return TextureTableView{};
    const std::lock_guard lock(mutex);
    const std::uint64_t revision = hit.tree->revision();
    if (const auto it = slots->find(root); it != slots->end() && it->second.tree.lock() == hit.tree && it->second.revision == revision) {
        Slot& kept = it->second;
        // a manifest refreshed after the read was checked has the row the earlier one lacked
        if (const ManifestEntry* m = kept.lacked.empty() ? nullptr : manifest.find_path(kept.lacked); m != nullptr && !m->missing) {
            kept.generation = g_generation.fetch_add(1, std::memory_order_relaxed) + 1;
            return check_slot(kept, table_path, manifest);
        }
        return TextureTableView{kept.state, kept.table, kept.error, kept.generation};
    }
    Slot& slot = (*slots)[root];
    slot = Slot{};
    slot.tree = hit.tree;
    slot.revision = revision;
    slot.generation = g_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    std::vector<std::string> files;
    for (std::string& f : part_files(project_root, table_path)) if (platform::exists(f)) files.push_back(std::move(f));
    if (files.empty()) return TextureTableView{TextureTableState::Absent, nullptr, {}, slot.generation};
    g_table_reads.fetch_add(1, std::memory_order_relaxed);
    auto table = std::make_shared<TextureTable>();
    std::string why, named = table_path;
    for (std::size_t i = 0; why.empty() && i < files.size(); ++i) {
        std::string text;
        TextureTable part;
        named = files[i] == file ? table_path : files[i].substr(std::min(files[i].size(), project_root.size() + 1));
        if (!platform::read_text(files[i], text)) why = "does not read";
        else if (!parse_texture_table(text, i == 0 ? *table : part, why)) { if (why.empty()) why = "does not parse"; }
        else if (i > 0) (void)merge_texture_part(*table, std::move(part), why);
    }
    if (!why.empty()) {
        slot.state = TextureTableState::Broken;
        slot.error = named + " " + why + ": the textures whose sources this build stripped do not bind";
        core::emit(core::Severity::Error, "assets", slot.error);
        return TextureTableView{slot.state, nullptr, slot.error, slot.generation};
    }
    slot.read = std::move(table);
    return check_slot(slot, table_path, manifest);
}

std::uint64_t texture_table_reads() noexcept { return g_table_reads.load(std::memory_order_relaxed); }

bool texture_source_stripped(std::string_view project_root, const Manifest& manifest, std::string_view asset_path, std::string& message) {
    const TextureTableView view = project_texture_table(project_root, manifest);
    if (view.state == TextureTableState::Absent) return false;
    if (view.state == TextureTableState::Broken) {
        if (platform::exists(platform::join(platform::join(std::string(project_root), "assets"), asset_path))) return false;
        message = "assets/" + std::string(asset_path) + ": " + view.error;
        return true;
    }
    const auto it = view.table->textures.find(asset_path);
    if (it == view.table->textures.end() || it->second.source) return false;
    message = "assets/" + std::string(asset_path) + ": its source image was not shipped because only materials or a sprite atlas read it; set keep_source in its asset settings to ship it";
    return true;
}

}  // namespace jage::assets
