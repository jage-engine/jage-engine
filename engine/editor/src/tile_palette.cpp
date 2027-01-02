// Tile Palette state, interactive 2D painting tools, async non-stalling big fill and tile.* commands.
#include "tile_palette.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/project_tilesets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "scene_2d_overlay.hpp"

namespace jage::editor {

const char* tile_tool_name(TileTool tool) noexcept {
    switch (tool) {
        case TileTool::Select: return "Select";
        case TileTool::Move: return "Move";
        case TileTool::Brush: return "Brush";
        case TileTool::Rect: return "Rectangle";
        case TileTool::Line: return "Line";
        case TileTool::Fill: return "Fill";
        case TileTool::Eraser: return "Eraser";
        case TileTool::Picker: return "Picker";
    }
    return "Brush";
}

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace ph = jage::physics;
namespace sc = jage::scene;

constexpr std::string_view kTileSetEnding = ".tileset.json";
constexpr std::uint64_t kTileSetIdNamespace = 0x74696c6573657431ull;

std::string hex_id(std::uint64_t id) {
    if (id == 0) return {};
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

int floor_div16(int v) noexcept { return v >= 0 ? v / ph::kTileSide : -((-v + ph::kTileSide - 1) / ph::kTileSide); }
int mod16(int v) noexcept { const int m = v % ph::kTileSide; return m < 0 ? m + ph::kTileSide : m; }

std::unordered_set<std::uint64_t> collect_taken_stables(const sc::Document& doc) {
    std::unordered_set<std::uint64_t> taken;
    const std::vector<sc::LocalId> all = doc.all();
    taken.reserve(all.size() + 16);
    for (const sc::LocalId id : all) {
        if (const sc::Entity* e = doc.find(id); e != nullptr && e->stable != 0) taken.insert(e->stable);
    }
    return taken;
}

std::uint64_t det_stable_id_fast(std::unordered_set<std::uint64_t>& taken, std::uint64_t h) {
    std::uint64_t candidate = h | sc::kFirstStableRef;
    if (candidate < sc::kFirstStableRef) candidate += sc::kFirstStableRef;
    while (taken.contains(candidate)) candidate = core::hash_combine(candidate, 0x9e3779b97f4a7c15ull) | sc::kFirstStableRef;
    taken.insert(candidate);
    return candidate;
}

std::uint64_t det_stable_id(const sc::Document& doc, std::uint64_t h) {
    auto taken = collect_taken_stables(doc);
    return det_stable_id_fast(taken, h);
}

struct StampData {
    std::uint32_t w = 1, h = 1;
    std::vector<std::uint16_t> cells{0};
    [[nodiscard]] std::uint16_t at(int dx, int dy) const noexcept {
        if (w == 0 || h == 0 || cells.empty()) return 0;
        const int sx = ((dx % static_cast<int>(w)) + static_cast<int>(w)) % static_cast<int>(w);
        const int sy = ((dy % static_cast<int>(h)) + static_cast<int>(h)) % static_cast<int>(h);
        return cells[static_cast<std::size_t>(sy) * w + static_cast<std::size_t>(sx)];
    }
};

struct ChunkMap {
    struct Entry {
        sc::LocalId entity{};
        ph::TileBlockCells cells{};
        bool dirty = false;
        bool is_new = false;
    };
    std::map<std::pair<int, int>, Entry> chunks;

    [[nodiscard]] std::uint16_t get(int x, int y) const {
        const auto it = chunks.find({floor_div16(x), floor_div16(y)});
        if (it == chunks.end()) return 0;
        return it->second.cells[static_cast<std::size_t>(mod16(y) * ph::kTileSide + mod16(x))];
    }
    bool set(int x, int y, std::uint16_t val) {
        const std::pair<int, int> key{floor_div16(x), floor_div16(y)};
        auto it = chunks.find(key);
        if (it == chunks.end()) {
            if (val == 0) return false;
            auto [ins, ok] = chunks.try_emplace(key);
            ins->second.is_new = true;
            ins->second.dirty = true;
            it = ins;
        }
        const std::size_t idx = static_cast<std::size_t>(mod16(y) * ph::kTileSide + mod16(x));
        if (it->second.cells[idx] == val) return false;
        it->second.cells[idx] = val;
        it->second.dirty = true;
        return true;
    }
    [[nodiscard]] bool used_bounds(int& min_x, int& min_y, int& max_x, int& max_y) const {
        bool any = false;
        for (const auto& [coord, ent] : chunks) {
            for (int ly = 0; ly < ph::kTileSide; ++ly) {
                for (int lx = 0; lx < ph::kTileSide; ++lx) {
                    if (ent.cells[static_cast<std::size_t>(ly * ph::kTileSide + lx)] == 0) continue;
                    const int wx = coord.first * ph::kTileSide + lx;
                    const int wy = coord.second * ph::kTileSide + ly;
                    if (!any) { min_x = max_x = wx; min_y = max_y = wy; any = true; }
                    else {
                        min_x = std::min(min_x, wx); max_x = std::max(max_x, wx);
                        min_y = std::min(min_y, wy); max_y = std::max(max_y, wy);
                    }
                }
            }
        }
        return any;
    }
};

// Deterministic sorted assets.manifest.json text matching assets::Manifest::save byte for byte.
std::string write_sorted_manifest_json(const assets::Manifest& copy) {
    std::vector<const assets::ManifestEntry*> sorted;
    sorted.reserve(copy.entries().size());
    for (const assets::ManifestEntry& e : copy.entries()) sorted.push_back(&e);
    std::sort(sorted.begin(), sorted.end(), [](const assets::ManifestEntry* a, const assets::ManifestEntry* b) {
        return a->path < b->path || (a->path == b->path && a->id.value < b->id.value);
    });
    Array entries;
    entries.reserve(sorted.size());
    for (const assets::ManifestEntry* e : sorted) entries.push_back(assets::Manifest::to_json(*e));
    Object root{
        {"version", Value(1)},
        {"default_licence", Value(std::string(copy.default_licence().empty() ? std::string_view("proprietary") : copy.default_licence()))},
        {"entries", Value(std::move(entries))},
    };
    return core::json::write(Value(std::move(root))) + "\n";
}

std::string sanitize_stem(std::string_view raw) {
    std::string out;
    for (const char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') out.push_back(c);
        else if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else if (c == ' ') out.push_back('-');
    }
    while (!out.empty() && (out.front() == '-' || out.front() == '_')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '-' || out.back() == '_')) out.pop_back();
    return out.empty() ? std::string("tileset") : out;
}

std::string free_tileset_rel(Session& s, std::string_view stem_raw) {
    const std::string stem = sanitize_stem(stem_raw);
    for (int n = 1; n <= 9999; ++n) {
        const std::string cand = "assets/tilesets/" + stem + (n == 1 ? std::string() : ("-" + std::to_string(n))) + std::string(kTileSetEnding);
        std::string full, err;
        if (project_path(s, "path", cand, full, err) && !platform::exists(full)) return cand;
    }
    return "assets/tilesets/" + stem + std::string(kTileSetEnding);
}

struct LegacyLayerPlan {
    bool has_legacy_chunks = false;
    bool needs_tileset_write = false;
    bool needs_layer_attach = false;
    std::map<char, std::uint16_t> sym_to_packed;
    std::string tileset_rel;
    std::uint64_t tileset_id = 0;
    std::shared_ptr<const ph::TileSetData> before_ts;
    std::shared_ptr<ph::TileSetData> after_ts;
};

std::uint64_t resolve_tileset_id(Session& s, const std::string& arg);

bool prepare_legacy_layer(Session& s, sc::LocalId layer_id, LegacyLayerPlan& out, std::string& error) {
    out = {};
    if (!s.active() || !s.active()->doc) { error = "no active scene"; return false; }
    const sc::Document& doc = *s.active()->doc;
    const sc::Entity* lay = doc.find(layer_id);
    if (lay == nullptr) { error = "tile layer not found"; return false; }
    const auto tlit = lay->components.find("TileLayer2D");
    if (tlit == lay->components.end()) { error = "entity is not a TileLayer2D"; return false; }

    std::set<char> used_symbols;
    for (const sc::LocalId cid : lay->children) {
        const sc::Entity* ce = doc.find(cid);
        if (ce == nullptr) continue;
        const auto cit = ce->components.find("TileChunk2D");
        if (cit == ce->components.end()) continue;
        const Value& cv = cit->second;
        const Value* rows_v = cv.find("rows");
        const bool has_rows = rows_v != nullptr && rows_v->type() == Type::Array && !rows_v->as_array().empty();
        if (has_rows) continue;
        const Value* cells_v = cv.find("cells");
        if (cells_v != nullptr && cells_v->type() == Type::String && cells_v->as_string().size() == 256) {
            out.has_legacy_chunks = true;
            for (const char ch : cells_v->as_string()) if (ch != '.') used_symbols.insert(ch);
        }
    }
    if (!out.has_legacy_chunks) return true;

    struct RuleRec { std::uint64_t sprite = 0; bool solid = false; std::uint8_t turn = 0; int mask = 999; };
    std::map<char, RuleRec> rules;
    sc::LocalId rule_owner = layer_id;
    if (const Value* leg = tlit->second.find("tileset"); leg != nullptr && leg->type() == Type::String && !leg->as_string().empty()) {
        if (const sc::LocalId rid = sc::LocalId::parse(leg->as_string()); rid.valid() && doc.find(rid) != nullptr) rule_owner = rid;
    }
    if (const sc::Entity* owner = doc.find(rule_owner)) {
        for (const sc::LocalId rid : owner->children) {
            const sc::Entity* re = doc.find(rid);
            if (re == nullptr) continue;
            const auto rit = re->components.find("TileRule2D");
            if (rit == re->components.end()) continue;
            const Value& rv = rit->second;
            const Value* sv = rv.find("symbol");
            if (sv == nullptr || sv->type() != Type::String || sv->as_string().size() != 1) continue;
            const char sym = sv->as_string()[0];
            if (sym == '.') continue;
            const int mask = rv.find("mask") && rv.find("mask")->is_number() ? static_cast<int>(rv.find("mask")->as_int()) : 256;
            auto it = rules.find(sym);
            const bool better = it == rules.end() || (mask == 256 && it->second.mask != 256) || (it->second.mask != 256 && mask < it->second.mask);
            if (!better) continue;
            RuleRec rec;
            rec.mask = mask;
            if (const Value* sp = rv.find("sprite"); sp != nullptr && sp->type() == Type::String && sp->as_string().size() == 16) {
                if (const assets::AssetId aid = assets::AssetId::parse(sp->as_string()); aid.valid()) rec.sprite = aid.value;
            }
            rec.solid = rv.find("solid") && rv.find("solid")->type() == Type::Bool && rv.find("solid")->as_bool();
            rec.turn = rv.find("turn") && rv.find("turn")->is_number() ? static_cast<std::uint8_t>(rv.find("turn")->as_int() & 7) : 0;
            rules[sym] = rec;
        }
    }

    // Load existing tile_set on the layer if present.
    ph::TileSetData next;
    next.name = lay->name.empty() ? std::string("layer") : lay->name;
    next.columns = 8;
    if (const Value* ts_v = tlit->second.find("tile_set"); ts_v != nullptr && ts_v->type() == Type::String && !ts_v->as_string().empty()) {
        out.tileset_id = resolve_tileset_id(s, ts_v->as_string());
        if (out.tileset_id != 0) {
            out.before_ts = ph::tileset_data(out.tileset_id);
            if (s.assets() != nullptr) {
                if (const auto rec = s.assets()->find(assets::AssetId{out.tileset_id})) out.tileset_rel = "assets/" + rec->path;
            }
            if (out.before_ts) next = *out.before_ts;
        }
    } else {
        out.needs_layer_attach = true;
        out.needs_tileset_write = true;
        out.tileset_rel = free_tileset_rel(s, lay->name);
    }

    std::uint16_t max_id = 0;
    for (const ph::TileDef& td : next.tiles) max_id = std::max(max_id, td.id);
    std::set<std::uint16_t> claimed_ids;

    // Ensure every defined rule and every symbol used in legacy chunks maps to a distinct tile id.
    std::set<char> all_syms = used_symbols;
    for (const auto& [sym, _] : rules) all_syms.insert(sym);
    for (const char sym : all_syms) {
        const auto rit = rules.find(sym);
        const std::string sym_name(1, sym);
        std::uint16_t matched_id = 0;
        for (const ph::TileDef& td : next.tiles) {
            if (claimed_ids.contains(td.id)) continue;
            if (td.name == sym_name) { matched_id = td.id; break; }
            if (rit != rules.end() && rit->second.sprite != 0 && td.sprite == rit->second.sprite && td.solid == rit->second.solid) {
                matched_id = td.id;
                break;
            }
        }
        if (matched_id == 0) {
            if (rit == rules.end()) {
                error = "legacy tile chunk uses symbol '" + sym_name + "' with no TileRule2D or matching tile";
                return false;
            }
            if (max_id >= ph::kMaxTileId) { error = "tile set exceeds maximum 8,191 tiles"; return false; }
            matched_id = static_cast<std::uint16_t>(max_id + 1);
            max_id = matched_id;
            ph::TileDef td;
            td.id = matched_id;
            td.name = sym_name;
            td.sprite = rit->second.sprite;
            td.solid = rit->second.solid;
            td.shape.kind = td.solid ? ph::TileShapeKind::Full : ph::TileShapeKind::None;
            td.shape.preset = td.solid ? "full" : "none";
            td.order = static_cast<std::int32_t>(next.tiles.size());
            next.tiles.push_back(std::move(td));
            out.needs_tileset_write = true;
        }
        claimed_ids.insert(matched_id);
        const std::uint8_t turn = rit != rules.end() ? rit->second.turn : 0;
        out.sym_to_packed[sym] = ph::pack_tile_cell(matched_id, turn);
    }

    if (out.needs_tileset_write) {
        std::sort(next.tiles.begin(), next.tiles.end(), [](const ph::TileDef& a, const ph::TileDef& b) { return a.id < b.id; });
        const std::string written = ph::write_tileset_json(next);
        out.after_ts = std::make_shared<ph::TileSetData>();
        if (!ph::parse_tileset(written, *out.after_ts, error)) return false;
        if (const sc::Project* proj = s.project()) ph::resolve_tileset_prefabs(*proj, *out.after_ts);
    } else if (out.before_ts) {
        out.after_ts = std::make_shared<ph::TileSetData>(*out.before_ts);
    }
    return true;
}

// Loads TileChunk2D children of `layer_id` into `out` (optionally limited to `only_chunks`); refuses damaged or duplicate chunks.
bool read_layer_chunks(const sc::Document& doc, sc::LocalId layer_id, ChunkMap& out, std::string& error,
                       const LegacyLayerPlan* legacy = nullptr,
                       const std::set<std::pair<int, int>>* only_chunks = nullptr) {
    const sc::Entity* lay = doc.find(layer_id);
    if (lay == nullptr || !lay->components.contains("TileLayer2D")) { error = "entity is not a TileLayer2D"; return false; }
    for (const sc::LocalId cid : lay->children) {
        const sc::Entity* ce = doc.find(cid);
        if (ce == nullptr) continue;
        const auto it = ce->components.find("TileChunk2D");
        if (it == ce->components.end()) continue;
        const Value& cv = it->second;
        const int cx = cv.find("x") && cv.find("x")->is_number() ? static_cast<int>(cv.find("x")->as_int()) : 0;
        const int cy = cv.find("y") && cv.find("y")->is_number() ? static_cast<int>(cv.find("y")->as_int()) : 0;
        if (only_chunks != nullptr && !only_chunks->contains({cx, cy})) continue;
        if (out.chunks.contains({cx, cy})) {
            error = "duplicate TileChunk2D at (" + std::to_string(cx) + ", " + std::to_string(cy) + ") on " + ce->name + " (" + cid.str() + ")";
            return false;
        }
        ChunkMap::Entry& ent = out.chunks[{cx, cy}];
        ent.entity = cid;
        ent.cells.fill(0);
        const Value* rows_v = cv.find("rows");
        const Value* cells_v = cv.find("cells");
        const bool has_rows_arr = rows_v != nullptr && rows_v->type() == Type::Array && !rows_v->as_array().empty();
        const bool has_cells_str = cells_v != nullptr && cells_v->type() == Type::String && !cells_v->as_string().empty();
        if (rows_v != nullptr && rows_v->type() != Type::Array) {
            error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): rows must be an array";
            return false;
        }
        if (cells_v != nullptr && cells_v->type() != Type::String) {
            error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): cells must be a string";
            return false;
        }
        if (has_rows_arr) {
            if (rows_v->as_array().size() != static_cast<std::size_t>(ph::kTileSide)) {
                error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): needs 16 tile rows, found " + std::to_string(rows_v->as_array().size());
                return false;
            }
            for (int y = 0; y < ph::kTileSide; ++y) {
                const Value& rv = rows_v->as_array()[static_cast<std::size_t>(y)];
                if (rv.type() != Type::String) {
                    error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): row " + std::to_string(y) + " is not a string";
                    return false;
                }
                std::string derr;
                if (!ph::decode_tile_row(rv.as_string(), std::span<std::uint16_t, ph::kTileSide>(ent.cells.data() + static_cast<std::size_t>(y * ph::kTileSide), ph::kTileSide), derr)) {
                    error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + ") row " + std::to_string(y) + ": " + derr;
                    return false;
                }
            }
        } else if (has_cells_str) {
            const std::string& cs = cells_v->as_string();
            if (cs.size() != 256) {
                error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): legacy cells needs 256 characters, found " + std::to_string(cs.size());
                return false;
            }
            for (std::size_t i = 0; i < 256; ++i) {
                const char ch = cs[i];
                if (ch == '.') { ent.cells[i] = 0; continue; }
                if (legacy == nullptr) {
                    error = "legacy TileChunk2D " + ce->name + " (" + cid.str() + ") needs symbol mapping";
                    return false;
                }
                const auto sit = legacy->sym_to_packed.find(ch);
                if (sit == legacy->sym_to_packed.end()) {
                    error = "legacy TileChunk2D " + ce->name + " (" + cid.str() + "): unmapped symbol '" + std::string(1, ch) + "'";
                    return false;
                }
                ent.cells[i] = sit->second;
            }
        } else {
            error = "damaged TileChunk2D " + ce->name + " (" + cid.str() + "): has neither 16 rows nor 256 cells";
            return false;
        }
    }
    return true;
}

Value make_chunk_component(int cx, int cy, const ph::TileBlockCells& cells) {
    Array rows_arr;
    rows_arr.reserve(ph::kTileSide);
    for (int y = 0; y < ph::kTileSide; ++y) {
        const std::string line = ph::encode_tile_row(std::span<const std::uint16_t, ph::kTileSide>(cells.data() + static_cast<std::size_t>(y * ph::kTileSide), ph::kTileSide));
        rows_arr.emplace_back(line);
    }
    return Value(Object{
        {"$v", Value(2)},
        {"x", Value(static_cast<std::int64_t>(cx))},
        {"y", Value(static_cast<std::int64_t>(cy))},
        {"cells", Value(std::string())},
        {"rows", Value(std::move(rows_arr))},
    });
}

bool chunk_is_empty(const ph::TileBlockCells& cells) noexcept {
    return std::all_of(cells.begin(), cells.end(), [](std::uint16_t c) { return c == 0; });
}

struct CommitStats {
    std::uint32_t chunks_created = 0;
    std::uint32_t chunks_removed = 0;
    std::uint32_t chunks_touched = 0;
};

// Participant that keeps physics::bind_tileset in sync with FileTransaction forward and undo.
struct TileSetBinding {
    std::uint64_t id = 0;
    std::shared_ptr<const ph::TileSetData> before, after;
};
class TileSetParticipant final : public FileParticipant {
public:
    explicit TileSetParticipant(std::shared_ptr<TileSetBinding> b) : b_(std::move(b)) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool forward, OnChange, std::string&) override {
        if (b_->id == 0) return true;
        if (const auto& d = forward ? b_->after : b_->before) ph::bind_tileset(b_->id, d);
        else ph::unbind_tileset(b_->id);
        return true;
    }
private:
    std::shared_ptr<TileSetBinding> b_;
};

// Applies every dirty chunk in `map` onto `layer_id` in one batched undo step, including any legacy tileset migration or first-stroke attachment.
bool commit_chunk_map(Session& s, sc::LocalId layer_id, const ChunkMap& map, bool prune_empty, CommitStats& stats, std::string& error,
                      LegacyLayerPlan* legacy = nullptr, std::uint64_t attach_ts_id = 0) {
    if (!s.active() || !s.active()->doc) { error = "no active scene"; return false; }
    const sc::Document& doc = *s.active()->doc;
    const sc::Entity* lay = doc.find(layer_id);
    if (lay == nullptr) { error = "tile layer not found"; return false; }

    // Deterministic order: sorted by (cy, cx).
    std::vector<std::pair<std::pair<int, int>, const ChunkMap::Entry*>> dirty;
    for (const auto& [coord, ent] : map.chunks) {
        if (ent.dirty) dirty.emplace_back(coord, &ent);
    }
    std::sort(dirty.begin(), dirty.end(), [](const auto& a, const auto& b) {
        return a.first.second != b.first.second ? a.first.second < b.first.second : a.first.first < b.first.first;
    });
    if (dirty.empty() && attach_ts_id == 0) return true;

    const std::size_t mark = s.undo_mark();
    std::uint64_t attached_ts_id = attach_ts_id;
    if (legacy != nullptr && legacy->needs_tileset_write && legacy->after_ts && s.has_project() && s.assets() != nullptr) {
        std::string full;
        if (!project_path(s, "tileset", legacy->tileset_rel, full, error)) return false;
        const std::string written = ph::write_tileset_json(*legacy->after_ts);
        std::optional<core::ContentHash> read_as;
        if (std::string prev_txt; platform::exists(full) && platform::read_text(full, prev_txt)) read_as = core::content_hash(prev_txt);
        const std::string under_assets = legacy->tileset_rel.substr(7);
        const auto man_snap = s.assets()->manifest_snapshot();
        assets::AssetId chosen_id{legacy->tileset_id};
        bool add_manifest = false;
        if (!chosen_id.valid() && man_snap) {
            if (const assets::ManifestEntry* me = man_snap->find_path(under_assets); me != nullptr) chosen_id = me->id;
            else {
                chosen_id = assets::AssetId::sub(assets::AssetId{kTileSetIdNamespace}, under_assets);
                if (man_snap->find(chosen_id) != nullptr) chosen_id = assets::AssetId::random();
                add_manifest = true;
            }
        }
        auto binding = std::make_shared<TileSetBinding>();
        binding->id = chosen_id.value;
        binding->before = legacy->before_ts;
        binding->after = legacy->after_ts;
        FilePlan plan("Migrate Legacy Tile Set " + legacy->tileset_rel);
        plan.write(legacy->tileset_rel, written, read_as);
        if (add_manifest && man_snap) {
            const std::string man_path = platform::join(s.project_folder(), "assets.manifest.json");
            std::string man_txt;
            assets::Manifest copy;
            if (platform::read_text(man_path, man_txt) && copy.load(man_path)) {
                assets::ManifestEntry ne;
                ne.id = chosen_id;
                ne.path = under_assets;
                ne.licence = std::string(copy.default_licence().empty() ? std::string_view("proprietary") : copy.default_licence());
                copy.add(std::move(ne));
                plan.write("assets.manifest.json", write_sorted_manifest_json(copy), core::content_hash(man_txt));
            }
        }
        plan.with(scanned_state(s, plan));
        plan.with(std::make_shared<TileSetParticipant>(binding));
        FileResult fr;
        if (const sc::Result fres = s.apply_files(plan, fr); !fres.ok) { error = fres.reason; return false; }
        if (binding->id != 0) ph::bind_tileset(binding->id, legacy->after_ts);
        attached_ts_id = binding->id;
        legacy->tileset_id = attached_ts_id;
        if (legacy->needs_layer_attach) tile_palette(s).set_tileset(legacy->tileset_rel, attached_ts_id);
        s.touch("assets");
    }

    sc::LocalId next_cid{};
    std::vector<sc::Command> batch;
    batch.reserve(dirty.size() * 2 + 1);
    const bool do_attach = attached_ts_id != 0 && (attach_ts_id != 0 || (legacy != nullptr && legacy->needs_layer_attach));
    if (do_attach) {
        if (const auto tlit = lay->components.find("TileLayer2D"); tlit != lay->components.end()) {
            Value updated = tlit->second;
            updated.set("tile_set", Value(hex_id(attached_ts_id)));
            batch.push_back(sc::cmd_set_component(layer_id, "TileLayer2D", std::move(updated)));
        }
    }
    std::unordered_set<std::uint64_t> taken_stables;
    bool stables_collected = false;
    for (const auto& [coord, ent] : dirty) {
        const auto [cx, cy] = coord;
        const bool empty = chunk_is_empty(ent->cells);
        if (ent->is_new) {
            if (empty) continue;
            if (!stables_collected) { taken_stables = collect_taken_stables(doc); stables_collected = true; }
            next_cid = next_cid.valid() ? doc.free_id(next_cid) : doc.next_id();
            const sc::LocalId cid = next_cid;
            const std::string cname = "Chunk_" + std::to_string(cx) + "_" + std::to_string(cy);
            sc::Command mk = sc::cmd_create(cname, layer_id, 0xFFFFFFFFu, cid);
            const std::uint64_t ch_key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) | static_cast<std::uint32_t>(cy);
            mk.stable = det_stable_id_fast(taken_stables, core::hash_combine(lay->stable, ch_key));
            batch.push_back(std::move(mk));
            batch.push_back(sc::cmd_set_component(cid, "TileChunk2D", make_chunk_component(cx, cy, ent->cells)));
            ++stats.chunks_created;
            ++stats.chunks_touched;
        } else if (prune_empty && empty && ent->entity.valid()) {
            batch.push_back(sc::cmd_destroy(ent->entity));
            ++stats.chunks_removed;
            ++stats.chunks_touched;
        } else if (ent->entity.valid()) {
            batch.push_back(sc::cmd_set_component(ent->entity, "TileChunk2D", make_chunk_component(cx, cy, ent->cells)));
            ++stats.chunks_touched;
        }
    }
    if (batch.empty()) return true;
    const sc::Result r = s.apply(sc::cmd_batch(std::move(batch)));
    if (!r.ok) { error = r.reason; return false; }
    if (legacy != nullptr && legacy->needs_tileset_write) s.join_undo(mark);
    return true;
}

void bresenham_cells(int x0, int y0, int x1, int y1, std::vector<std::pair<int, int>>& out) {
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int x = x0, y = y0;
    for (;;) {
        out.emplace_back(x, y);
        if (x == x1 && y == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x += sx; }
        if (e2 <= dx) { err += dx; y += sy; }
    }
}

sc::LocalId resolve_layer(Session& s, const CommandArgs& a, std::string& error) {
    if (!s.active() || !s.active()->doc) { error = "no active scene"; return {}; }
    const sc::Document& doc = *s.active()->doc;
    const std::string want = a.str("layer");
    if (!want.empty()) {
        if (const sc::LocalId lid = sc::LocalId::parse(want); lid.valid()) {
            const sc::Entity* e = doc.find(lid);
            if (e != nullptr && e->components.contains("TileLayer2D")) return lid;
        }
        for (const sc::LocalId id : doc.all()) {
            const sc::Entity* e = doc.find(id);
            if (e != nullptr && e->name == want && e->components.contains("TileLayer2D")) return id;
        }
        error = "no TileLayer2D named " + want;
        return {};
    }
    TilePalette& tp = tile_palette(s);
    tp.sync_active_layer();
    if (tp.active_layer.valid() && doc.find(tp.active_layer) != nullptr) return tp.active_layer;
    error = "no TileLayer2D in active scene";
    return {};
}

bool check_layer_unlocked(Session& s, sc::LocalId layer_id, std::string& error) {
    if (!s.active() || !s.active()->doc) { error = "no active scene"; return false; }
    if (mark_of(s.edit_marks.locked, *s.active()->doc, layer_id) != Mark::None) {
        error = "tile layer is locked";
        return false;
    }
    if (mark_of(s.edit_marks.hidden, *s.active()->doc, layer_id) != Mark::None) {
        error = "tile layer is hidden";
        return false;
    }
    return true;
}

bool parse_stamp_arg(const CommandArgs& a, const TilePalette& tp, StampData& out, std::string& error) {
    if (const Value* sv = a.get("stamp"); sv != nullptr && sv->type() == Type::Object) {
        const Value* wv = sv->find("width"), *hv = sv->find("height"), *cv = sv->find("cells");
        if (!wv || !hv || !cv || !wv->is_number() || !hv->is_number() || cv->type() != Type::Array) {
            error = "stamp needs width, height and cells";
            return false;
        }
        const std::int64_t w64 = wv->as_int(), h64 = hv->as_int();
        if (w64 < 1 || h64 < 1 || w64 > 1024 || h64 > 1024 || w64 * h64 > 1'000'000 ||
            cv->as_array().size() != static_cast<std::size_t>(w64) * static_cast<std::size_t>(h64)) {
            error = "stamp size mismatch";
            return false;
        }
        out.w = static_cast<std::uint32_t>(w64);
        out.h = static_cast<std::uint32_t>(h64);
        out.cells.assign(cv->as_array().size(), 0);
        for (std::size_t i = 0; i < cv->as_array().size(); ++i) {
            const Value& ce = cv->as_array()[i];
            if (ce.type() == Type::Array && !ce.as_array().empty() && ce.as_array()[0].is_number()) {
                const std::int64_t raw_id = ce.as_array()[0].as_int();
                if (raw_id < 0 || raw_id > ph::kMaxTileId) { error = "stamp tile id must be 0..8191"; return false; }
                const std::uint8_t turn = ce.as_array().size() >= 2 && ce.as_array()[1].is_number() ? static_cast<std::uint8_t>(ce.as_array()[1].as_int() & 7) : 0;
                out.cells[i] = ph::pack_tile_cell(static_cast<std::uint16_t>(raw_id), turn);
            } else if (ce.is_number()) {
                const std::int64_t raw_id = ce.as_int();
                if (raw_id < 0 || raw_id > ph::kMaxTileId) { error = "stamp tile id must be 0..8191"; return false; }
                out.cells[i] = ph::pack_tile_cell(static_cast<std::uint16_t>(raw_id), 0);
            } else {
                error = "stamp cell must be [id, turn] or id";
                return false;
            }
        }
        return true;
    }
    if (const Value* tv = a.get("tile"); tv != nullptr) {
        if (!tv->is_number()) { error = "tile must be a number 0..8191"; return false; }
        const std::int64_t tid = tv->as_int();
        if (tid < 0 || tid > ph::kMaxTileId) { error = "tile id must be 0..8191"; return false; }
        const std::uint8_t turn = static_cast<std::uint8_t>(static_cast<int>(a.num("turn", 0.0)) & 7);
        out.w = 1;
        out.h = 1;
        out.cells = {ph::pack_tile_cell(static_cast<std::uint16_t>(tid), turn)};
        return true;
    }
    out.w = std::max(1u, tp.stamp_w);
    out.h = std::max(1u, tp.stamp_h);
    out.cells = tp.stamp_cells.empty() ? std::vector<std::uint16_t>{ph::pack_tile_cell(1, 0)} : tp.stamp_cells;
    return true;
}

// Runtime chunk limit is [-1,000,000..+1,000,000] chunks (16 cells per chunk).
constexpr std::int64_t kMinCellCoord = -16'000'000;
constexpr std::int64_t kMaxCellCoord = 16'000'015;
constexpr std::int64_t kMaxCommandCells = 1'000'000;

bool read_cell_int(const Value* v, const char* name, int& out, std::string& error) {
    if (v == nullptr || !v->is_number()) {
        error = std::string(name) + " must be an integer";
        return false;
    }
    const double d = v->as_double();
    if (!std::isfinite(d) || std::floor(d) != d || d < static_cast<double>(kMinCellCoord) || d > static_cast<double>(kMaxCellCoord)) {
        error = std::string(name) + " out of range [" + std::to_string(kMinCellCoord) + ".." + std::to_string(kMaxCellCoord) + "]";
        return false;
    }
    out = static_cast<int>(static_cast<std::int64_t>(d));
    return true;
}

bool read_cell_arg(const CommandArgs& a, const char* name, int& out, std::string& error) {
    return read_cell_int(a.get(name), name, out, error);
}

bool check_cell_span(std::int64_t x, std::int64_t y, std::string& error) {
    if (x < kMinCellCoord || x > kMaxCellCoord || y < kMinCellCoord || y > kMaxCellCoord) {
        error = "cell coordinate out of range [" + std::to_string(kMinCellCoord) + ".." + std::to_string(kMaxCellCoord) + "]";
        return false;
    }
    return true;
}

bool check_rect_limit(int x0, int y0, int x1, int y1, std::int64_t max_cells, const char* what, std::string& error) {
    const std::int64_t w64 = static_cast<std::int64_t>(x1) - static_cast<std::int64_t>(x0) + 1;
    const std::int64_t h64 = static_cast<std::int64_t>(y1) - static_cast<std::int64_t>(y0) + 1;
    if (w64 <= 0 || h64 <= 0 || w64 > max_cells || h64 > max_cells || w64 > max_cells / h64) {
        error = std::string(what) + " exceeds " + std::to_string(max_cells) + " cells";
        return false;
    }
    return true;
}

// Resolves a layer's TileSetData, optionally checking against the palette tileset or attaching it when the layer has none.
std::shared_ptr<const ph::TileSetData> layer_tileset(Session& s, sc::LocalId layer_id, std::string& error,
                                                     const LegacyLayerPlan* legacy = nullptr,
                                                     std::uint64_t check_palette_ts = 0,
                                                     bool allow_attach_palette = false,
                                                     std::uint64_t* out_attach_ts = nullptr) {
    if (out_attach_ts != nullptr) *out_attach_ts = 0;
    if (legacy != nullptr && legacy->has_legacy_chunks && legacy->after_ts) {
        if (check_palette_ts != 0 && legacy->tileset_id != 0 && legacy->tileset_id != check_palette_ts) {
            error = "active layer uses a different tile set than the palette; switch layer or add a new layer";
            return nullptr;
        }
        return legacy->after_ts;
    }
    if (!s.active() || !s.active()->doc) { error = "no active scene"; return nullptr; }
    const sc::Entity* e = s.active()->doc->find(layer_id);
    if (e == nullptr) { error = "tile layer not found"; return nullptr; }
    const auto it = e->components.find("TileLayer2D");
    if (it == e->components.end()) { error = "entity has no TileLayer2D component"; return nullptr; }
    const Value* ts = it->second.find("tile_set");
    if (ts == nullptr || ts->type() != Type::String || ts->as_string().empty()) {
        if (allow_attach_palette) {
            const std::uint64_t cand = check_palette_ts != 0 ? check_palette_ts : tile_palette(s).tileset_id;
            if (cand != 0) {
                if (auto doc = ph::tileset_data(cand)) {
                    if (out_attach_ts != nullptr) *out_attach_ts = cand;
                    return doc;
                }
            }
        }
        error = "tile layer has no tile_set assigned";
        return nullptr;
    }
    const std::uint64_t tid = resolve_tileset_id(s, ts->as_string());
    if (tid == 0) { error = "tile layer tile_set does not resolve: " + ts->as_string(); return nullptr; }
    if (check_palette_ts != 0 && tid != check_palette_ts) {
        error = "active layer uses a different tile set than the palette; switch layer or add a new layer";
        return nullptr;
    }
    auto doc = ph::tileset_data(tid);
    if (!doc) { error = "missing tile set asset: " + ts->as_string(); return nullptr; }
    return doc;
}

bool validate_tile_id_in_set(const ph::TileSetData& ts, std::uint16_t tid, std::string& error) {
    if (tid == 0) return true;
    if (ts.find(tid) == nullptr) {
        error = "unknown tile id " + std::to_string(tid) + " in tile set " + ts.name;
        return false;
    }
    return true;
}

bool validate_stamp_in_set(const ph::TileSetData& ts, const StampData& stamp, std::string& error) {
    for (const std::uint16_t cell : stamp.cells) {
        if (!validate_tile_id_in_set(ts, ph::tile_cell_id(cell), error)) return false;
    }
    return true;
}

std::uint64_t resolve_tileset_id(Session& s, const std::string& arg) {
    if (arg.empty()) return 0;
    if (arg.size() == 16) {
        if (const assets::AssetId aid = assets::AssetId::parse(arg); aid.valid()) return aid.value;
    }
    if (s.assets() == nullptr) return 0;
    std::string rel = arg;
    if (rel.starts_with("assets/")) rel.erase(0, 7);
    if (const auto rec = s.assets()->find_path(rel); rec != nullptr) return rec->id.value;
    const auto man = s.assets()->manifest_snapshot();
    if (man) {
        if (const auto* e = man->find_path(rel); e != nullptr) return e->id.value;
    }
    return 0;
}

// Bounded 4-connected BFS flood fill over a layer's used bounding box.
struct FillResult {
    std::uint32_t changed = 0;
    bool clamped = false;
    bool refused = false;
    int bounds[4] = {0, 0, 0, 0};
    std::string message;
};

FillResult run_bounded_fill(ChunkMap& map, int sx, int sy, const StampData& stamp) {
    JAGE_PROFILE_ZONE("tiles.fill", "editor");
    FillResult out;
    int min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    if (!map.used_bounds(min_x, min_y, max_x, max_y)) {
        out.clamped = true;
        out.message = "fill stopped: layer has no used area yet";
        return out;
    }
    out.bounds[0] = min_x; out.bounds[1] = min_y; out.bounds[2] = max_x; out.bounds[3] = max_y;
    if (sx < min_x || sx > max_x || sy < min_y || sy > max_y) {
        out.clamped = true;
        out.message = "fill stopped at the border of the layer's used area [" + std::to_string(min_x) + ".." + std::to_string(max_x) + ", " + std::to_string(min_y) + ".." + std::to_string(max_y) + "]";
        return out;
    }
    const std::int64_t gw64 = static_cast<std::int64_t>(max_x) - static_cast<std::int64_t>(min_x) + 1;
    const std::int64_t gh64 = static_cast<std::int64_t>(max_y) - static_cast<std::int64_t>(min_y) + 1;
    constexpr std::int64_t kMaxCells = 2'000'000;
    if (gw64 <= 0 || gh64 <= 0 || gw64 > kMaxCells || gh64 > kMaxCells || gw64 * gh64 > kMaxCells) {
        out.clamped = true;
        out.refused = true;
        out.message = "fill refused: used area exceeds 2,000,000 cells";
        return out;
    }
    const std::size_t gw = static_cast<std::size_t>(gw64);
    const std::size_t gh = static_cast<std::size_t>(gh64);
    const std::uint16_t target = map.get(sx, sy);

    // Flatten existing cells inside used_bounds into contiguous RAM for sub-millisecond BFS.
    std::vector<std::uint16_t> grid(gw * gh, 0);
    for (const auto& [coord, ent] : map.chunks) {
        const int bx = coord.first * ph::kTileSide;
        const int by = coord.second * ph::kTileSide;
        if (bx + ph::kTileSide - 1 < min_x || bx > max_x || by + ph::kTileSide - 1 < min_y || by > max_y) continue;
        const int ly0 = std::max(0, min_y - by), ly1 = std::min(ph::kTileSide - 1, max_y - by);
        const int lx0 = std::max(0, min_x - bx), lx1 = std::min(ph::kTileSide - 1, max_x - bx);
        for (int ly = ly0; ly <= ly1; ++ly) {
            const std::size_t dst_row = static_cast<std::size_t>(by + ly - min_y) * gw;
            const std::size_t src_row = static_cast<std::size_t>(ly * ph::kTileSide);
            for (int lx = lx0; lx <= lx1; ++lx) {
                grid[dst_row + static_cast<std::size_t>(bx + lx - min_x)] = ent.cells[src_row + static_cast<std::size_t>(lx)];
            }
        }
    }

    std::vector<std::uint8_t> seen(gw * gh, 0);
    std::vector<std::uint32_t> queue;
    queue.reserve(std::min<std::size_t>(gw * gh, 65536));
    const std::size_t start_idx = static_cast<std::size_t>(sy - min_y) * gw + static_cast<std::size_t>(sx - min_x);
    seen[start_idx] = 1;
    queue.push_back(static_cast<std::uint32_t>(start_idx));

    std::size_t head = 0;
    while (head < queue.size()) {
        const std::size_t cur = queue[head++];
        const std::size_t gx = cur % gw;
        const std::size_t gy = cur / gw;
        if (gx == 0 || gx + 1 == gw || gy == 0 || gy + 1 == gh) out.clamped = true;
        const auto try_push = [&](std::size_t nidx) {
            if (!seen[nidx] && grid[nidx] == target) {
                seen[nidx] = 1;
                queue.push_back(static_cast<std::uint32_t>(nidx));
            }
        };
        if (gx > 0) try_push(cur - 1);
        if (gx + 1 < gw) try_push(cur + 1);
        if (gy > 0) try_push(cur - gw);
        if (gy + 1 < gh) try_push(cur + gw);
    }

    const bool multi = stamp.w > 1 || stamp.h > 1;
    for (const std::uint32_t idx : queue) {
        const int wx = min_x + static_cast<int>(idx % gw);
        const int wy = min_y + static_cast<int>(idx / gw);
        const std::uint16_t val = stamp.at(wx - sx, wy - sy);
        if (multi && ph::tile_cell_id(val) == 0) continue;
        if (map.set(wx, wy, val)) ++out.changed;
    }
    if (out.clamped) {
        out.message = "fill stopped at the border of the layer's used area [" + std::to_string(min_x) + ".." + std::to_string(max_x) + ", " + std::to_string(min_y) + ".." + std::to_string(max_y) + "]";
    }
    return out;
}

}  // namespace

struct TilePalette::PendingFill {
    sc::LocalId layer_id{};
    std::string scene_name;
    int sx = 0, sy = 0;
    StampData stamp;
    ChunkMap map;
    std::map<std::pair<int, int>, ph::TileBlockCells> before_map;
    LegacyLayerPlan legacy;
    FillResult result;
    std::vector<std::pair<std::pair<int, int>, Value>> prepared;  // pre-built chunk JSON values sorted by (cy, cx)
    std::vector<std::pair<sc::LocalId, bool>> meta;               // (existing_entity, is_new)
    std::vector<ph::TileBlockCells> before_cells;
    std::vector<ph::TileBlockCells> after_cells;
    std::vector<sc::LocalId> applied_entities;
    std::atomic<bool> compute_done{false};
    std::size_t applied = 0;
    std::size_t slices_applied = 0;
    std::size_t undo_mark = 0;
    bool undo_started = false;
    std::uint64_t layer_stable = 0;
    std::uint64_t expected_doc_rev = 0;
};

struct TilePalette::PendingReload {
    struct Ready {
        std::uint64_t id = 0;
        std::string rel;
        bool removed = false;
        std::shared_ptr<const ph::TileSetData> data;
        std::string error;
    };
    std::mutex mutex;
    std::atomic<int> in_flight{0};
    std::vector<Ready> ready;
};

TilePalette::TilePalette(Session& s) : s_(s), pending_reload_(std::make_unique<PendingReload>()) {
    stamp_cells = {ph::pack_tile_cell(1, 0)};
}
TilePalette::~TilePalette() {
    if (pending_fill_) {
        while (!pending_fill_->compute_done.load(std::memory_order_acquire)) {}
    }
    if (pending_reload_) {
        while (pending_reload_->in_flight.load(std::memory_order_acquire) != 0) {}
    }
}

void TilePalette::reset_project_state() {
    if (pending_fill_) {
        while (!pending_fill_->compute_done.load(std::memory_order_acquire)) {}
        pending_fill_.reset();
    }
    active_layer = {};
    tileset_id = 0;
    tileset_path.clear();
    seen_scene_name_.clear();
    seen_layer_ = {};
    seen_layer_ts_ = 0;
    has_selection = false;
    drag_active_ = false;
    stroke_cells_.clear();
    move_preview_cells_.clear();
    touch();
}

std::uint64_t TilePalette::active_layer_tileset_id() const {
    if (!active_layer.valid() || !s_.active() || !s_.active()->doc) return 0;
    const sc::Entity* e = s_.active()->doc->find(active_layer);
    if (e == nullptr) return 0;
    const auto it = e->components.find("TileLayer2D");
    if (it == e->components.end()) return 0;
    const Value* ts = it->second.find("tile_set");
    if (ts == nullptr || ts->type() != Type::String || ts->as_string().empty()) return 0;
    return resolve_tileset_id(s_, ts->as_string());
}

bool TilePalette::check_palette_matches_active_layer(std::string& error) const {
    const std::uint64_t layer_ts = active_layer_tileset_id();
    if (layer_ts != 0 && tileset_id != 0 && layer_ts != tileset_id) {
        error = "active layer uses a different tile set than the palette; switch layer or add a new layer";
        return false;
    }
    return true;
}

void TilePalette::queue_tileset_reload(std::uint64_t id, std::string rel_path, bool removed) {
    if (id == 0) return;
    if (removed) {
        ph::unbind_tileset(id);
        touch();
        return;
    }
    if (!s_.has_project()) return;
    std::string full, refused;
    (void)assets_path(s_, "tileset", rel_path, full, refused);
    const std::string project_root = std::string(s_.project_folder());
    auto load_one = [id, rel_path, full, refused, project_root]() -> PendingReload::Ready {
        PendingReload::Ready out;
        out.id = id;
        out.rel = rel_path;
        if (!refused.empty()) {
            out.error = refused;
            return out;
        }
        std::string txt, err;
        if (!platform::read_text(full, txt)) {
            out.error = "cannot read tileset " + rel_path;
            return out;
        }
        auto parsed = std::make_shared<ph::TileSetData>();
        if (!ph::parse_tileset(txt, *parsed, err)) {
            out.error = rel_path + ": " + err;
            return out;
        }
        sc::Project proj;
        if (std::string perr; proj.open(project_root, perr)) ph::resolve_tileset_prefabs(proj, *parsed);
        out.data = std::move(parsed);
        return out;
    };
    if (s_.in_window() && jobs::started()) {
        PendingReload* pr = pending_reload_.get();
        pr->in_flight.fetch_add(1, std::memory_order_acq_rel);
        jobs::JobDesc job;
        job.name = "tileset-reload";
        job.subsystem = "editor";
        job.top_level = true;
        job.background = true;
        job.fn = [pr, load_one = std::move(load_one)]() {
            PendingReload::Ready r = load_one();
            {
                const std::lock_guard lock(pr->mutex);
                pr->ready.push_back(std::move(r));
            }
            pr->in_flight.fetch_sub(1, std::memory_order_acq_rel);
        };
        jobs::run(std::move(job));
        return;
    }
    const PendingReload::Ready r = load_one();
    if (r.data) {
        ph::bind_tileset(r.id, r.data);
    } else if (!r.error.empty()) {
        ph::unbind_tileset(r.id);
        s_.log(core::Severity::Warning, "tiles", r.error);
    }
    touch();
}

void TilePalette::pump_tileset_reloads() {
    if (!pending_reload_) return;
    std::vector<PendingReload::Ready> ready;
    {
        const std::lock_guard lock(pending_reload_->mutex);
        ready.swap(pending_reload_->ready);
    }
    if (ready.empty()) return;
    for (PendingReload::Ready& r : ready) {
        if (r.removed || !r.data) {
            ph::unbind_tileset(r.id);
            if (!r.error.empty()) s_.log(core::Severity::Warning, "tiles", r.error);
        } else {
            ph::bind_tileset(r.id, r.data);
        }
    }
    touch();
    s_.touch("assets");
}

bool TilePalette::fill_pending() const noexcept { return pending_fill_ != nullptr; }

void TilePalette::set_tool(TileTool next, bool activate_scene_tool) {
    tool = next;
    drag_active_ = false;
    stroke_cells_.clear();
    move_preview_cells_.clear();
    if (activate_scene_tool && s_.tool != kTileTool) {
        s_.tool = std::string(kTileTool);
        s_.touch("tool");
    }
    touch();
}

void TilePalette::set_active_layer(sc::LocalId id) {
    active_layer = id;
    seen_scene_name_ = s_.active() ? s_.active()->name : std::string();
    seen_layer_ = id;
    const std::uint64_t tid = active_layer_tileset_id();
    seen_layer_ts_ = tid;
    if (tid != 0) {
        tileset_id = tid;
        if (s_.assets() != nullptr) {
            if (const auto rec = s_.assets()->find(assets::AssetId{tid})) tileset_path = "assets/" + rec->path;
        }
    }
    touch();
}

void TilePalette::set_tileset(const std::string& rel_path, std::uint64_t id) {
    tileset_path = rel_path;
    tileset_id = id;
    touch();
}

std::vector<sc::LocalId> TilePalette::scene_tile_layers() const {
    std::vector<sc::LocalId> out;
    if (!s_.active() || !s_.active()->doc) return out;
    const sc::Document& doc = *s_.active()->doc;
    for (const sc::LocalId id : doc.all()) {
        const sc::Entity* e = doc.find(id);
        if (e != nullptr && e->components.contains("TileLayer2D")) out.push_back(id);
    }
    return out;
}

void TilePalette::sync_active_layer() {
    if (!s_.active() || !s_.active()->doc) {
        active_layer = {};
        seen_scene_name_.clear();
        seen_layer_ = {};
        seen_layer_ts_ = 0;
        return;
    }
    const sc::Document& doc = *s_.active()->doc;
    const std::string cur_scene = s_.active()->name;
    if (cur_scene != seen_scene_name_) {
        seen_scene_name_ = cur_scene;
        active_layer = {};
        seen_layer_ = {};
        seen_layer_ts_ = 0;
        const auto layers = scene_tile_layers();
        if (!layers.empty()) {
            set_active_layer(layers.front());
            if (seen_layer_ts_ == 0) { tileset_id = 0; tileset_path.clear(); }
        } else {
            tileset_id = 0;
            tileset_path.clear();
        }
        return;
    }
    if (active_layer.valid()) {
        const sc::Entity* e = doc.find(active_layer);
        if (e != nullptr && e->components.contains("TileLayer2D")) {
            const std::uint64_t cur_ts = active_layer_tileset_id();
            if (active_layer != seen_layer_ || cur_ts != seen_layer_ts_) {
                seen_layer_ = active_layer;
                seen_layer_ts_ = cur_ts;
                if (cur_ts != 0) {
                    tileset_id = cur_ts;
                    if (s_.assets() != nullptr) {
                        if (const auto rec = s_.assets()->find(assets::AssetId{cur_ts})) tileset_path = "assets/" + rec->path;
                    }
                    touch();
                }
            }
            return;
        }
    }
    const auto layers = scene_tile_layers();
    if (!layers.empty()) set_active_layer(layers.front());
    else { active_layer = {}; seen_layer_ = {}; seen_layer_ts_ = 0; }
}

std::shared_ptr<const ph::TileSetData> TilePalette::current_tileset() {
    if (tileset_id != 0) {
        if (auto d = ph::tileset_data(tileset_id)) return d;
    }
    if (!tileset_path.empty() && s_.has_project()) {
        const std::uint64_t id = resolve_tileset_id(s_, tileset_path);
        if (id != 0) {
            tileset_id = id;
            if (auto d = ph::tileset_data(id)) return d;
        }
        std::string full, err;
        if (project_path(s_, "tileset", tileset_path, full, err)) {
            std::string txt;
            auto parsed = std::make_shared<ph::TileSetData>();
            if (platform::read_text(full, txt) && ph::parse_tileset(txt, *parsed, err)) {
                if (const sc::Project* proj = s_.project()) ph::resolve_tileset_prefabs(*proj, *parsed);
                if (tileset_id != 0) ph::bind_tileset(tileset_id, parsed);
                return parsed;
            }
        }
    }
    return nullptr;
}

void TilePalette::select_single_tile(std::uint16_t id, std::uint8_t turn) {
    stamp_w = 1;
    stamp_h = 1;
    stamp_cells = {ph::pack_tile_cell(id, turn)};
    touch();
}

void TilePalette::select_stamp(std::uint32_t w, std::uint32_t h, std::vector<std::uint16_t> cells) {
    if (w == 0 || h == 0 || cells.size() != static_cast<std::size_t>(w) * h) return;
    stamp_w = w;
    stamp_h = h;
    stamp_cells = std::move(cells);
    touch();
}

void TilePalette::turn_stamp_ccw() {
    if (stamp_w == 0 || stamp_h == 0 || stamp_cells.size() != static_cast<std::size_t>(stamp_w) * stamp_h) return;
    const std::uint32_t nw = stamp_h, nh = stamp_w;
    std::vector<std::uint16_t> next(static_cast<std::size_t>(nw) * nh, 0);
    for (std::uint32_t y = 0; y < stamp_h; ++y) {
        for (std::uint32_t x = 0; x < stamp_w; ++x) {
            const std::uint16_t c = stamp_cells[static_cast<std::size_t>(y) * stamp_w + x];
            const std::uint16_t id = ph::tile_cell_id(c);
            const std::uint8_t t = ph::tile_turn_rotate_ccw(ph::tile_cell_turn(c));
            const std::uint32_t nx = stamp_h - 1 - y;
            const std::uint32_t ny = x;
            next[static_cast<std::size_t>(ny) * nw + nx] = ph::pack_tile_cell(id, t);
        }
    }
    stamp_w = nw; stamp_h = nh; stamp_cells = std::move(next);
    touch();
}

void TilePalette::turn_stamp_cw() {
    if (stamp_w == 0 || stamp_h == 0 || stamp_cells.size() != static_cast<std::size_t>(stamp_w) * stamp_h) return;
    const std::uint32_t nw = stamp_h, nh = stamp_w;
    std::vector<std::uint16_t> next(static_cast<std::size_t>(nw) * nh, 0);
    for (std::uint32_t y = 0; y < stamp_h; ++y) {
        for (std::uint32_t x = 0; x < stamp_w; ++x) {
            const std::uint16_t c = stamp_cells[static_cast<std::size_t>(y) * stamp_w + x];
            const std::uint16_t id = ph::tile_cell_id(c);
            const std::uint8_t t = ph::tile_turn_rotate_cw(ph::tile_cell_turn(c));
            const std::uint32_t nx = y;
            const std::uint32_t ny = stamp_w - 1 - x;
            next[static_cast<std::size_t>(ny) * nw + nx] = ph::pack_tile_cell(id, t);
        }
    }
    stamp_w = nw; stamp_h = nh; stamp_cells = std::move(next);
    touch();
}

void TilePalette::mirror_stamp_x() {
    if (stamp_w == 0 || stamp_h == 0 || stamp_cells.size() != static_cast<std::size_t>(stamp_w) * stamp_h) return;
    std::vector<std::uint16_t> next(stamp_cells.size(), 0);
    for (std::uint32_t y = 0; y < stamp_h; ++y) {
        for (std::uint32_t x = 0; x < stamp_w; ++x) {
            const std::uint16_t c = stamp_cells[static_cast<std::size_t>(y) * stamp_w + x];
            const std::uint16_t id = ph::tile_cell_id(c);
            const std::uint8_t t = ph::tile_turn_mirror_x(ph::tile_cell_turn(c));
            next[static_cast<std::size_t>(y) * stamp_w + (stamp_w - 1 - x)] = ph::pack_tile_cell(id, t);
        }
    }
    stamp_cells = std::move(next);
    touch();
}

void TilePalette::mirror_stamp_y() {
    if (stamp_w == 0 || stamp_h == 0 || stamp_cells.size() != static_cast<std::size_t>(stamp_w) * stamp_h) return;
    std::vector<std::uint16_t> next(stamp_cells.size(), 0);
    for (std::uint32_t y = 0; y < stamp_h; ++y) {
        for (std::uint32_t x = 0; x < stamp_w; ++x) {
            const std::uint16_t c = stamp_cells[static_cast<std::size_t>(y) * stamp_w + x];
            const std::uint16_t id = ph::tile_cell_id(c);
            const std::uint8_t t = ph::tile_turn_mirror_y(ph::tile_cell_turn(c));
            next[static_cast<std::size_t>(stamp_h - 1 - y) * stamp_w + x] = ph::pack_tile_cell(id, t);
        }
    }
    stamp_cells = std::move(next);
    touch();
}

bool TilePalette::save_current_stamp(std::string_view name, std::string& error) {
    Object args;
    if (!tileset_path.empty()) args.emplace_back("tileset", Value(tileset_path));
    else if (tileset_id != 0) args.emplace_back("tileset", Value(hex_id(tileset_id)));
    if (!name.empty()) args.emplace_back("name", Value(std::string(name)));
    Array scells;
    scells.reserve(stamp_cells.size());
    for (const std::uint16_t c : stamp_cells)
        scells.emplace_back(Array{Value(static_cast<std::int64_t>(ph::tile_cell_id(c))), Value(static_cast<std::int64_t>(ph::tile_cell_turn(c)))});
    args.emplace_back("stamp", Value(Object{
        {"width", Value(static_cast<std::int64_t>(std::max(1u, stamp_w)))},
        {"height", Value(static_cast<std::int64_t>(std::max(1u, stamp_h)))},
        {"cells", Value(std::move(scells))},
    }));
    const CommandResult r = s_.run("tile.stamp.save", Value(std::move(args)));
    if (!r.ok) {
        error = r.error;
        status = r.error;
        touch();
        return false;
    }
    const std::string saved_name = r.value.find("name") ? r.value.find("name")->as_string() : std::string(name);
    status = "saved stamp " + saved_name;
    touch();
    return true;
}

bool TilePalette::drop_sheet(std::string_view asset_path, std::string& error) {
    std::string rel(asset_path);
    if (rel.starts_with("assets/")) rel.erase(0, 7);
    std::string stem = rel;
    if (const std::size_t slash = stem.rfind('/'); slash != std::string::npos) stem = stem.substr(slash + 1);
    if (const std::size_t dot = stem.find('.'); dot != std::string::npos) stem = stem.substr(0, dot);
    if (stem.empty()) stem = "tileset";
    const std::string out_rel = free_tileset_rel(s_, stem);
    const CommandResult r = s_.run("tile.set.new", Value(Object{
        {"path", Value(out_rel)},
        {"from_sheet", Value(rel)},
    }));
    if (!r.ok) { error = r.error; status = r.error; touch(); return false; }
    const std::string out_path = r.value.find("path") ? r.value.find("path")->as_string() : std::string();
    const std::uint64_t out_id = r.value.find("id") ? resolve_tileset_id(s_, r.value.find("id")->as_string()) : 0;
    set_tileset(out_path, out_id);
    if (auto ts = current_tileset(); ts && !ts->tiles.empty()) select_single_tile(ts->tiles.front().id, 0);
    status = "created " + out_path;
    touch();
    return true;
}

bool TilePalette::layer_grid(float origin[2], float& cell_size, float& depth) const {
    origin[0] = 0.0f; origin[1] = 0.0f;
    cell_size = 1.0f;
    depth = 0.0f;
    if (!s_.active() || !s_.active()->doc || !active_layer.valid()) return false;
    const sc::Entity* e = s_.active()->doc->find(active_layer);
    if (e == nullptr) return false;
    const auto it = e->components.find("TileLayer2D");
    if (it == e->components.end()) return false;
    const Value& v = it->second;
    if (const Value* org = v.find("origin"); org != nullptr && org->type() == Type::Array && org->as_array().size() >= 2) {
        if (org->as_array()[0].is_number()) origin[0] = static_cast<float>(org->as_array()[0].as_double());
        if (org->as_array()[1].is_number()) origin[1] = static_cast<float>(org->as_array()[1].as_double());
    }
    if (const Value* cs = v.find("cell_size"); cs != nullptr && cs->is_number() && cs->as_double() >= 0.001)
        cell_size = static_cast<float>(cs->as_double());
    if (const Value* dp = v.find("depth"); dp != nullptr && dp->is_number())
        depth = static_cast<float>(dp->as_double());
    return true;
}

bool TilePalette::screen_to_cell(float x, float y, float width, float height, int& cx, int& cy) const {
    if (!s_.camera.mode_2d || width <= 1.0f || height <= 1.0f) return false;
    const Camera ec = effective_scene_camera(s_, width, height);
    const float wpp = (2.0f * ec.ortho_size) / height;
    const float wx = ec.x + (x - width * 0.5f) * wpp;
    const float wy = ec.y + (height * 0.5f - y) * wpp;
    float origin[2] = {0.0f, 0.0f};
    float cs = 1.0f, depth = 0.0f;
    (void)layer_grid(origin, cs, depth);
    cx = core::saturate_cast<int>(std::floor((wx - origin[0]) / cs));
    cy = core::saturate_cast<int>(std::floor((wy - origin[1]) / cs));
    return true;
}

void TilePalette::begin_async_fill(sc::LocalId layer_id, int sx, int sy) {
    if (pending_fill_) return;
    if (!s_.active() || !s_.active()->doc) return;
    std::string err;
    if (!check_layer_unlocked(s_, layer_id, err)) { status = err; touch(); return; }
    if (!check_palette_matches_active_layer(err)) { status = err; touch(); return; }
    auto pf = std::make_unique<PendingFill>();
    pf->layer_id = layer_id;
    pf->scene_name = s_.active()->name;
    pf->sx = sx;
    pf->sy = sy;
    pf->stamp.w = std::max(1u, stamp_w);
    pf->stamp.h = std::max(1u, stamp_h);
    pf->stamp.cells = stamp_cells.empty() ? std::vector<std::uint16_t>{ph::pack_tile_cell(1, 0)} : stamp_cells;
    if (!prepare_legacy_layer(s_, layer_id, pf->legacy, err)) { status = err; touch(); return; }
    std::uint64_t attach_ts = 0;
    const auto ts_doc = layer_tileset(s_, layer_id, err, &pf->legacy, tileset_id, true, &attach_ts);
    if (!ts_doc || !validate_stamp_in_set(*ts_doc, pf->stamp, err)) { status = err; touch(); return; }
    if (!read_layer_chunks(*s_.active()->doc, layer_id, pf->map, err, &pf->legacy)) { status = err; touch(); return; }
    const sc::Entity* lay = s_.active()->doc->find(layer_id);
    if (lay == nullptr) return;
    pf->layer_stable = lay->stable;
    pf->expected_doc_rev = s_.active()->revision;
    for (const auto& [coord, ent] : pf->map.chunks) pf->before_map[coord] = ent.cells;

    // Small layers fill synchronously (< 1 ms); large areas (> 4,096 cells) compute on a job and commit in bounded per-frame slices.
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    const bool has_bounds = pf->map.used_bounds(bx0, by0, bx1, by1);
    const std::int64_t area = has_bounds ? (static_cast<std::int64_t>(bx1) - bx0 + 1) * (static_cast<std::int64_t>(by1) - by0 + 1) : 0;
    if (area <= 4096 || pf->legacy.needs_tileset_write || attach_ts != 0) {
        const FillResult res = run_bounded_fill(pf->map, sx, sy, pf->stamp);
        if (res.refused) { status = res.message; touch(); return; }
        CommitStats cs;
        if (res.changed > 0 && !commit_chunk_map(s_, layer_id, pf->map, false, cs, err, &pf->legacy, attach_ts)) { status = err; touch(); return; }
        status = !res.message.empty() ? res.message : ("filled " + std::to_string(res.changed) + " cells");
        touch();
        return;
    }

    PendingFill* raw = pf.get();
    pending_fill_ = std::move(pf);
    const auto work = [raw] {
        raw->result = run_bounded_fill(raw->map, raw->sx, raw->sy, raw->stamp);
        if (raw->result.refused) {
            raw->compute_done.store(true, std::memory_order_release);
            return;
        }
        std::vector<std::pair<std::pair<int, int>, const ChunkMap::Entry*>> dirty;
        for (const auto& [coord, ent] : raw->map.chunks) if (ent.dirty) dirty.emplace_back(coord, &ent);
        std::sort(dirty.begin(), dirty.end(), [](const auto& a, const auto& b) {
            return a.first.second != b.first.second ? a.first.second < b.first.second : a.first.first < b.first.first;
        });
        raw->prepared.reserve(dirty.size());
        raw->meta.reserve(dirty.size());
        raw->before_cells.reserve(dirty.size());
        raw->after_cells.reserve(dirty.size());
        for (const auto& [coord, ent] : dirty) {
            if (ent->is_new && chunk_is_empty(ent->cells)) continue;
            ph::TileBlockCells prev{};
            if (const auto bit = raw->before_map.find(coord); bit != raw->before_map.end()) prev = bit->second;
            raw->before_cells.push_back(prev);
            raw->after_cells.push_back(ent->cells);
            raw->prepared.emplace_back(coord, make_chunk_component(coord.first, coord.second, ent->cells));
            raw->meta.emplace_back(ent->entity, ent->is_new);
        }
        raw->compute_done.store(true, std::memory_order_release);
    };
    if (jobs::started()) {
        jobs::JobDesc job;
        job.name = "tile-fill";
        job.subsystem = "editor";
        job.top_level = true;
        job.background = true;
        job.fn = work;
        jobs::run(std::move(job));
    } else {
        work();
    }
    status = "filling...";
    touch();
}

void TilePalette::tick() {
    pump_tileset_reloads();
    if (!pending_fill_) return;
    if (!pending_fill_->compute_done.load(std::memory_order_acquire)) return;
    PendingFill& pf = *pending_fill_;

    auto revert_partial_in_active = [&] {
        if (pf.slices_applied == 0 || !s_.active() || !s_.active()->doc) return;
        const sc::Document& cur_doc = *s_.active()->doc;
        if (cur_doc.find(pf.layer_id) == nullptr) return;
        std::vector<sc::Command> rev;
        for (std::size_t k = 0; k < pf.applied && k < pf.applied_entities.size(); ++k) {
            const sc::LocalId cid = pf.applied_entities[k];
            const sc::Entity* ce = cur_doc.find(cid);
            if (ce == nullptr) continue;
            const auto cit = ce->components.find("TileChunk2D");
            if (cit == ce->components.end()) continue;
            const Value* rows_v = cit->second.find("rows");
            if (rows_v == nullptr || rows_v->type() != Type::Array || rows_v->as_array().size() != static_cast<std::size_t>(ph::kTileSide)) continue;
            ph::TileBlockCells live{};
            bool ok_dec = true;
            std::string derr;
            for (int y = 0; y < ph::kTileSide; ++y) {
                const Value& rv = rows_v->as_array()[static_cast<std::size_t>(y)];
                if (rv.type() != Type::String || !ph::decode_tile_row(rv.as_string(), std::span<std::uint16_t, ph::kTileSide>(live.data() + static_cast<std::size_t>(y * ph::kTileSide), ph::kTileSide), derr)) {
                    ok_dec = false;
                    break;
                }
            }
            if (!ok_dec) continue;
            bool changed = false;
            for (std::size_t i = 0; i < live.size(); ++i) {
                if (live[i] == pf.after_cells[k][i] && pf.after_cells[k][i] != pf.before_cells[k][i]) {
                    live[i] = pf.before_cells[k][i];
                    changed = true;
                }
            }
            if (!changed) continue;
            if (pf.meta[k].second && chunk_is_empty(live)) rev.push_back(sc::cmd_destroy(cid));
            else rev.push_back(sc::cmd_set_component(cid, "TileChunk2D", make_chunk_component(pf.prepared[k].first.first, pf.prepared[k].first.second, live)));
        }
        if (!rev.empty()) (void)s_.apply(sc::cmd_batch(std::move(rev)));
    };

    if (!s_.active() || !s_.active()->doc || s_.active()->name != pf.scene_name) {
        if (pf.slices_applied > 0) {
            if (OpenDocument* orig = s_.document(pf.scene_name); orig != nullptr && orig->doc && orig->undo && orig->revision == pf.expected_doc_rev && orig->undo->undo_count() > 0) {
                (void)orig->undo->undo();
                orig->undo->clear_redo();
                ++orig->revision;
            }
        }
        status = "fill cancelled: active scene changed";
        pending_fill_.reset();
        touch();
        return;
    }
    if (s_.active()->revision != pf.expected_doc_rev || s_.active()->doc->find(pf.layer_id) == nullptr) {
        revert_partial_in_active();
        status = "fill cancelled: scene changed during fill";
        pending_fill_.reset();
        touch();
        return;
    }
    if (pf.result.refused) {
        status = pf.result.message;
        pending_fill_.reset();
        touch();
        return;
    }
    if (pf.prepared.empty()) {
        status = !pf.result.message.empty() ? pf.result.message : "filled 0 cells";
        pending_fill_.reset();
        touch();
        return;
    }
    JAGE_PROFILE_ZONE("tiles.fill.apply", "editor");
    if (!pf.undo_started) {
        pf.undo_mark = s_.undo_mark();
        pf.undo_started = true;
    }
    const sc::Document& doc = *s_.active()->doc;
    const std::int64_t t_start = platform::monotonic_ns();
    constexpr std::int64_t kBudgetNs = 3'500'000;  // <= 3.5 ms per frame so frames never stall
    constexpr std::size_t kMaxPerSlice = 24;
    std::vector<sc::Command> batch;
    std::vector<sc::LocalId> slice_entities;
    sc::LocalId next_cid{};
    std::size_t count = 0;
    const std::size_t slice_begin = pf.applied;
    std::unordered_set<std::uint64_t> taken_stables;
    bool stables_collected = false;
    while (pf.applied < pf.prepared.size() && count < kMaxPerSlice) {
        const auto [cx, cy] = pf.prepared[pf.applied].first;
        const auto [existing_ent, is_new] = pf.meta[pf.applied];
        if (is_new) {
            if (!stables_collected) { taken_stables = collect_taken_stables(doc); stables_collected = true; }
            next_cid = next_cid.valid() ? doc.free_id(next_cid) : doc.next_id();
            const sc::LocalId cid = next_cid;
            sc::Command mk = sc::cmd_create("Chunk_" + std::to_string(cx) + "_" + std::to_string(cy), pf.layer_id, 0xFFFFFFFFu, cid);
            const std::uint64_t ch_key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) | static_cast<std::uint32_t>(cy);
            mk.stable = det_stable_id_fast(taken_stables, core::hash_combine(pf.layer_stable, ch_key));
            batch.push_back(std::move(mk));
            batch.push_back(sc::cmd_set_component(cid, "TileChunk2D", std::move(pf.prepared[pf.applied].second)));
            slice_entities.push_back(cid);
        } else if (existing_ent.valid()) {
            batch.push_back(sc::cmd_set_component(existing_ent, "TileChunk2D", std::move(pf.prepared[pf.applied].second)));
            slice_entities.push_back(existing_ent);
        } else {
            slice_entities.push_back({});
        }
        ++pf.applied;
        ++count;
        if (count >= 4 && platform::monotonic_ns() - t_start >= kBudgetNs) break;
    }
    if (!batch.empty()) {
        const sc::Result r = s_.apply(sc::cmd_batch(std::move(batch)));
        if (!r.ok) {
            pf.applied = slice_begin;
            if (pf.slices_applied > 0) (void)s_.undo();
            status = "fill failed: " + r.reason;
            s_.log(core::Severity::Warning, "tiles", status);
            pending_fill_.reset();
            touch();
            return;
        }
        for (const sc::LocalId id : slice_entities) pf.applied_entities.push_back(id);
        s_.join_undo(pf.undo_mark);
        pf.expected_doc_rev = s_.active()->revision;
        ++pf.slices_applied;
    }
    if (pf.applied >= pf.prepared.size()) {
        status = !pf.result.message.empty() ? pf.result.message : ("filled " + std::to_string(pf.result.changed) + " cells");
        pending_fill_.reset();
    } else {
        status = "filling... " + std::to_string(pf.applied) + "/" + std::to_string(pf.prepared.size()) + " chunks";
    }
    touch();
}

void TilePalette::commit_brush_or_erase() {
    if (stroke_cells_.empty() || !active_layer.valid()) return;
    const std::size_t mark = s_.undo_mark();
    bool attached = false;
    if (tool != TileTool::Eraser) {
        std::string err;
        if (!check_palette_matches_active_layer(err)) { status = err; stroke_cells_.clear(); touch(); return; }
        if (active_layer_tileset_id() == 0 && tileset_id != 0 && s_.active() && s_.active()->doc) {
            if (const sc::Entity* e = s_.active()->doc->find(active_layer)) {
                if (const auto it = e->components.find("TileLayer2D"); it != e->components.end()) {
                    Value upd = it->second;
                    upd.set("tile_set", Value(hex_id(tileset_id)));
                    if (s_.apply(sc::cmd_set_component(active_layer, "TileLayer2D", std::move(upd))).ok) {
                        seen_layer_ts_ = tileset_id;
                        attached = true;
                    }
                }
            }
        }
    }
    Array arr;
    arr.reserve(stroke_cells_.size());
    for (const auto& [cx, cy] : stroke_cells_) arr.emplace_back(Array{Value(static_cast<std::int64_t>(cx)), Value(static_cast<std::int64_t>(cy))});
    if (tool == TileTool::Eraser) {
        const CommandResult r = s_.run("tile.erase", Value(Object{{"layer", Value(active_layer.str())}, {"cells", Value(std::move(arr))}}));
        if (!r.ok) status = r.error;
    } else {
        Array scells;
        for (const std::uint16_t c : stamp_cells)
            scells.emplace_back(Array{Value(static_cast<std::int64_t>(ph::tile_cell_id(c))), Value(static_cast<std::int64_t>(ph::tile_cell_turn(c)))});
        const CommandResult r = s_.run("tile.paint", Value(Object{
            {"layer", Value(active_layer.str())},
            {"cells", Value(std::move(arr))},
            {"stamp", Value(Object{{"width", Value(static_cast<std::int64_t>(stamp_w))}, {"height", Value(static_cast<std::int64_t>(stamp_h))}, {"cells", Value(std::move(scells))}})},
        }));
        if (!r.ok) {
            if (attached) { (void)s_.undo(); seen_layer_ts_ = active_layer_tileset_id(); }
            status = r.error;
        } else if (attached) {
            s_.join_undo(mark);
        }
    }
    stroke_cells_.clear();
    touch();
}

void TilePalette::commit_rect() {
    if (!active_layer.valid()) return;
    if (std::string err; !check_palette_matches_active_layer(err)) { status = err; touch(); return; }
    const std::size_t mark = s_.undo_mark();
    bool attached = false;
    if (active_layer_tileset_id() == 0 && tileset_id != 0 && s_.active() && s_.active()->doc) {
        if (const sc::Entity* e = s_.active()->doc->find(active_layer)) {
            if (const auto it = e->components.find("TileLayer2D"); it != e->components.end()) {
                Value upd = it->second;
                upd.set("tile_set", Value(hex_id(tileset_id)));
                if (s_.apply(sc::cmd_set_component(active_layer, "TileLayer2D", std::move(upd))).ok) {
                    seen_layer_ts_ = tileset_id;
                    attached = true;
                }
            }
        }
    }
    Array scells;
    for (const std::uint16_t c : stamp_cells)
        scells.emplace_back(Array{Value(static_cast<std::int64_t>(ph::tile_cell_id(c))), Value(static_cast<std::int64_t>(ph::tile_cell_turn(c)))});
    const CommandResult r = s_.run("tile.rect", Value(Object{
        {"layer", Value(active_layer.str())},
        {"x0", Value(static_cast<std::int64_t>(drag_x0_))},
        {"y0", Value(static_cast<std::int64_t>(drag_y0_))},
        {"x1", Value(static_cast<std::int64_t>(drag_x1_))},
        {"y1", Value(static_cast<std::int64_t>(drag_y1_))},
        {"stamp", Value(Object{{"width", Value(static_cast<std::int64_t>(stamp_w))}, {"height", Value(static_cast<std::int64_t>(stamp_h))}, {"cells", Value(std::move(scells))}})},
    }));
    if (!r.ok) {
        if (attached) { (void)s_.undo(); seen_layer_ts_ = active_layer_tileset_id(); }
        status = r.error;
    } else if (attached) {
        s_.join_undo(mark);
    }
    touch();
}

void TilePalette::commit_line() {
    if (!active_layer.valid()) return;
    if (std::string err; !check_palette_matches_active_layer(err)) { status = err; touch(); return; }
    const std::size_t mark = s_.undo_mark();
    bool attached = false;
    if (active_layer_tileset_id() == 0 && tileset_id != 0 && s_.active() && s_.active()->doc) {
        if (const sc::Entity* e = s_.active()->doc->find(active_layer)) {
            if (const auto it = e->components.find("TileLayer2D"); it != e->components.end()) {
                Value upd = it->second;
                upd.set("tile_set", Value(hex_id(tileset_id)));
                if (s_.apply(sc::cmd_set_component(active_layer, "TileLayer2D", std::move(upd))).ok) {
                    seen_layer_ts_ = tileset_id;
                    attached = true;
                }
            }
        }
    }
    Array scells;
    for (const std::uint16_t c : stamp_cells)
        scells.emplace_back(Array{Value(static_cast<std::int64_t>(ph::tile_cell_id(c))), Value(static_cast<std::int64_t>(ph::tile_cell_turn(c)))});
    const CommandResult r = s_.run("tile.line", Value(Object{
        {"layer", Value(active_layer.str())},
        {"x0", Value(static_cast<std::int64_t>(drag_x0_))},
        {"y0", Value(static_cast<std::int64_t>(drag_y0_))},
        {"x1", Value(static_cast<std::int64_t>(drag_x1_))},
        {"y1", Value(static_cast<std::int64_t>(drag_y1_))},
        {"stamp", Value(Object{{"width", Value(static_cast<std::int64_t>(stamp_w))}, {"height", Value(static_cast<std::int64_t>(stamp_h))}, {"cells", Value(std::move(scells))}})},
    }));
    if (!r.ok) {
        if (attached) { (void)s_.undo(); seen_layer_ts_ = active_layer_tileset_id(); }
        status = r.error;
    } else if (attached) {
        s_.join_undo(mark);
    }
    touch();
}

void TilePalette::commit_move() {
    if (!active_layer.valid() || !has_selection) return;
    const int dx = drag_x1_ - drag_x0_;
    const int dy = drag_y1_ - drag_y0_;
    if (dx == 0 && dy == 0) return;
    const CommandResult r = s_.run("tile.move", Value(Object{
        {"layer", Value(active_layer.str())},
        {"x0", Value(static_cast<std::int64_t>(sel_x0))},
        {"y0", Value(static_cast<std::int64_t>(sel_y0))},
        {"x1", Value(static_cast<std::int64_t>(sel_x1))},
        {"y1", Value(static_cast<std::int64_t>(sel_y1))},
        {"dx", Value(static_cast<std::int64_t>(dx))},
        {"dy", Value(static_cast<std::int64_t>(dy))},
    }));
    if (r.ok) {
        sel_x0 += dx; sel_x1 += dx; sel_y0 += dy; sel_y1 += dy;
    } else {
        status = r.error;
    }
    touch();
}

void TilePalette::copy_selection(bool cut) {
    if (!has_selection || !active_layer.valid() || !s_.active() || !s_.active()->doc) return;
    const int x0 = std::min(sel_x0, sel_x1), x1 = std::max(sel_x0, sel_x1);
    const int y0 = std::min(sel_y0, sel_y1), y1 = std::max(sel_y0, sel_y1);
    const std::int64_t w64 = static_cast<std::int64_t>(x1) - static_cast<std::int64_t>(x0) + 1;
    const std::int64_t h64 = static_cast<std::int64_t>(y1) - static_cast<std::int64_t>(y0) + 1;
    if (w64 <= 0 || h64 <= 0 || w64 > 1024 || h64 > 1024 || w64 * h64 > 1'000'000) {
        status = "selection too large to copy (max 1024 x 1024)";
        touch();
        return;
    }
    LegacyLayerPlan legacy;
    std::string err;
    if (!prepare_legacy_layer(s_, active_layer, legacy, err)) { status = err; touch(); return; }
    ChunkMap map;
    if (!read_layer_chunks(*s_.active()->doc, active_layer, map, err, &legacy)) { status = err; touch(); return; }
    const std::uint32_t w = static_cast<std::uint32_t>(w64);
    const std::uint32_t h = static_cast<std::uint32_t>(h64);
    clip_w = w; clip_h = h;
    clip_cells.assign(static_cast<std::size_t>(w) * h, 0);
    for (std::uint32_t dy = 0; dy < h; ++dy)
        for (std::uint32_t dx = 0; dx < w; ++dx)
            clip_cells[static_cast<std::size_t>(dy) * w + dx] = map.get(x0 + static_cast<int>(dx), y0 + static_cast<int>(dy));
    if (cut) delete_selection();
    touch();
}

void TilePalette::paste_clipboard() {
    if (clip_w == 0 || clip_h == 0 || clip_cells.empty()) return;
    select_stamp(clip_w, clip_h, clip_cells);
    set_tool(TileTool::Brush);
}

void TilePalette::delete_selection() {
    if (!has_selection || !active_layer.valid()) return;
    const CommandResult r = s_.run("tile.erase", Value(Object{
        {"layer", Value(active_layer.str())},
        {"x0", Value(static_cast<std::int64_t>(sel_x0))},
        {"y0", Value(static_cast<std::int64_t>(sel_y0))},
        {"x1", Value(static_cast<std::int64_t>(sel_x1))},
        {"y1", Value(static_cast<std::int64_t>(sel_y1))},
    }));
    if (!r.ok) status = r.error;
    touch();
}

bool TilePalette::pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height) {
    if (!active() || !s_.camera.mode_2d || s_.playing()) return false;
    if (ev.kind == "cancel" || ev.kind == "escape") {
        if (!drag_active_) return false;
        drag_active_ = false;
        stroke_cells_.clear();
        move_preview_cells_.clear();
        touch();
        return true;
    }
    if (ev.kind == "leave") {
        if (has_hover) { has_hover = false; touch_hover(); }
        return false;
    }
    if (ev.button != 1 && ev.kind != "move") return false;
    if (ev.kind == "down" && ev.alt) return false;
    sync_active_layer();
    int cx = 0, cy = 0;
    if (!screen_to_cell(x, y, width, height, cx, cy)) return false;
    const bool hover_changed = !has_hover || hover_x != cx || hover_y != cy;
    has_hover = true;
    hover_x = cx;
    hover_y = cy;

    if (ev.kind == "move") {
        if (!drag_active_) {
            if (hover_changed) touch_hover();
            return true;
        }
        if (cx == drag_x1_ && cy == drag_y1_) return true;
        if (tool == TileTool::Brush || tool == TileTool::Eraser) {
            std::vector<std::pair<int, int>> seg;
            bresenham_cells(drag_x1_, drag_y1_, cx, cy, seg);
            for (const auto& pt : seg) {
                if (stroke_cells_.empty() || stroke_cells_.back() != pt) stroke_cells_.push_back(pt);
            }
        }
        drag_x1_ = cx;
        drag_y1_ = cy;
        touch_hover();
        return true;
    }
    if (ev.kind == "down" && ev.button == 1) {
        if (!active_layer.valid()) { status = "create or select a TileLayer2D first"; touch(); return true; }
        drag_active_ = true;
        drag_x0_ = drag_x1_ = cx;
        drag_y0_ = drag_y1_ = cy;
        stroke_cells_.clear();
        move_preview_cells_.clear();
        if (tool == TileTool::Brush || tool == TileTool::Eraser) stroke_cells_.emplace_back(cx, cy);
        if (tool == TileTool::Move && has_selection && s_.active() && s_.active()->doc) {
            LegacyLayerPlan legacy;
            std::string perr;
            ChunkMap map;
            if (prepare_legacy_layer(s_, active_layer, legacy, perr) && read_layer_chunks(*s_.active()->doc, active_layer, map, perr, &legacy)) {
                const int sx0 = std::min(sel_x0, sel_x1), sx1 = std::max(sel_x0, sel_x1);
                const int sy0 = std::min(sel_y0, sel_y1), sy1 = std::max(sel_y0, sel_y1);
                const std::int64_t area = (static_cast<std::int64_t>(sx1) - sx0 + 1) * (static_cast<std::int64_t>(sy1) - sy0 + 1);
                if (area > 0 && area <= 65536) {
                    for (int y0 = sy0; y0 <= sy1; ++y0) {
                        for (int x0 = sx0; x0 <= sx1; ++x0) {
                            const std::uint16_t c = map.get(x0, y0);
                            if (ph::tile_cell_id(c) != 0) move_preview_cells_.push_back({x0, y0, c, false});
                        }
                    }
                }
            }
        }
        touch();
        return true;
    }
    if (ev.kind == "up" && ev.button == 1 && drag_active_) {
        drag_active_ = false;
        drag_x1_ = cx;
        drag_y1_ = cy;
        move_preview_cells_.clear();
        switch (tool) {
            case TileTool::Brush:
            case TileTool::Eraser:
                if (stroke_cells_.empty() || stroke_cells_.back() != std::pair{cx, cy}) {
                    std::vector<std::pair<int, int>> seg;
                    bresenham_cells(stroke_cells_.empty() ? drag_x0_ : stroke_cells_.back().first,
                                    stroke_cells_.empty() ? drag_y0_ : stroke_cells_.back().second, cx, cy, seg);
                    for (const auto& pt : seg) if (stroke_cells_.empty() || stroke_cells_.back() != pt) stroke_cells_.push_back(pt);
                }
                commit_brush_or_erase();
                break;
            case TileTool::Rect: commit_rect(); break;
            case TileTool::Line: commit_line(); break;
            case TileTool::Fill: begin_async_fill(active_layer, cx, cy); break;
            case TileTool::Picker: {
                const CommandResult r = s_.run("tile.pick", Value(Object{
                    {"layer", Value(active_layer.str())},
                    {"x0", Value(static_cast<std::int64_t>(drag_x0_))},
                    {"y0", Value(static_cast<std::int64_t>(drag_y0_))},
                    {"x1", Value(static_cast<std::int64_t>(drag_x1_))},
                    {"y1", Value(static_cast<std::int64_t>(drag_y1_))},
                    {"select", Value(true)},
                }));
                if (!r.ok) status = r.error;
                break;
            }
            case TileTool::Select:
                has_selection = true;
                sel_x0 = std::min(drag_x0_, drag_x1_);
                sel_y0 = std::min(drag_y0_, drag_y1_);
                sel_x1 = std::max(drag_x0_, drag_x1_);
                sel_y1 = std::max(drag_y0_, drag_y1_);
                break;
            case TileTool::Move: commit_move(); break;
        }
        touch();
        return true;
    }
    return false;
}

bool TilePalette::key(platform::Key k, bool shift, bool accel) {
    if (s_.playing()) return false;
    if (accel) {
        if (active() && tool == TileTool::Select && has_selection) {
            if (k == platform::Key::C) { copy_selection(false); return true; }
            if (k == platform::Key::X) { copy_selection(true); return true; }
        }
        if (active() && k == platform::Key::V && !clip_cells.empty()) { paste_clipboard(); return true; }
        return false;
    }
    if (k == platform::Key::Escape && active()) {
        if (drag_active_) { drag_active_ = false; stroke_cells_.clear(); touch(); return true; }
        if (has_selection) { has_selection = false; touch(); return true; }
        return false;
    }
    if ((k == platform::Key::Backspace || k == platform::Key::Delete) && active() && tool == TileTool::Select && has_selection) {
        delete_selection();
        return true;
    }
    if (k == platform::Key::LeftBracket) {
        if (shift) mirror_stamp_x();
        else turn_stamp_ccw();
        return true;
    }
    if (k == platform::Key::RightBracket) {
        if (shift) mirror_stamp_y();
        else turn_stamp_cw();
        return true;
    }
    if (shift) return false;
    switch (k) {
        case platform::Key::S: set_tool(TileTool::Select); return true;
        case platform::Key::M: set_tool(TileTool::Move); return true;
        case platform::Key::B: set_tool(TileTool::Brush); return true;
        case platform::Key::U: set_tool(TileTool::Rect); return true;
        case platform::Key::L: set_tool(TileTool::Line); return true;
        case platform::Key::G: set_tool(TileTool::Fill); return true;
        case platform::Key::D: set_tool(TileTool::Eraser); return true;
        case platform::Key::I: set_tool(TileTool::Picker); return true;
        default: return false;
    }
}

void TilePalette::collect_preview(std::vector<PreviewCell>& out) const {
    out.clear();
    if (!active() || !s_.camera.mode_2d || s_.playing()) return;
    const StampData st{std::max(1u, stamp_w), std::max(1u, stamp_h), stamp_cells.empty() ? std::vector<std::uint16_t>{0} : stamp_cells};
    const auto push_stamp_at = [&](int ox, int oy, bool erase) {
        for (std::uint32_t dy = 0; dy < st.h; ++dy) {
            for (std::uint32_t dx = 0; dx < st.w; ++dx) {
                const std::uint16_t c = st.cells[static_cast<std::size_t>(dy) * st.w + dx];
                if (!erase && ph::tile_cell_id(c) == 0) continue;
                out.push_back({ox + static_cast<int>(dx), oy + static_cast<int>(dy), erase ? std::uint16_t{0} : c, erase});
            }
        }
    };
    if (drag_active_) {
        if (tool == TileTool::Brush || tool == TileTool::Eraser) {
            for (const auto& [cx, cy] : stroke_cells_) push_stamp_at(cx, cy, tool == TileTool::Eraser);
            return;
        }
        if (tool == TileTool::Rect) {
            const int x0 = std::min(drag_x0_, drag_x1_), x1 = std::max(drag_x0_, drag_x1_);
            const int y0 = std::min(drag_y0_, drag_y1_), y1 = std::max(drag_y0_, drag_y1_);
            const std::int64_t w64 = static_cast<std::int64_t>(x1) - x0 + 1;
            const std::int64_t h64 = static_cast<std::int64_t>(y1) - y0 + 1;
            const bool multi = st.w > 1 || st.h > 1;
            if (w64 > 0 && h64 > 0 && w64 <= 4096 && h64 <= 4096 && w64 * h64 <= 4096) {
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const std::uint16_t val = st.at(x - x0, y - y0);
                        if (multi && ph::tile_cell_id(val) == 0) continue;
                        out.push_back({x, y, val, false});
                    }
            }
            return;
        }
        if (tool == TileTool::Line) {
            std::vector<std::pair<int, int>> pts;
            bresenham_cells(drag_x0_, drag_y0_, drag_x1_, drag_y1_, pts);
            for (const auto& [cx, cy] : pts) push_stamp_at(cx, cy, false);
            return;
        }
        if (tool == TileTool::Move && has_selection) {
            const int dx = drag_x1_ - drag_x0_, dy = drag_y1_ - drag_y0_;
            float org[2] = {0.0f, 0.0f};
            float cs = 1.0f, depth = 0.0f;
            (void)layer_grid(org, cs, depth);
            const float half_h = std::max(1.0f, s_.camera.ortho_size);
            const float half_w = half_h * 2.5f;
            const int vx0 = core::saturate_cast<int>(std::floor((s_.camera.x - half_w - org[0]) / cs)) - 2;
            const int vx1 = core::saturate_cast<int>(std::ceil((s_.camera.x + half_w - org[0]) / cs)) + 2;
            const int vy0 = core::saturate_cast<int>(std::floor((s_.camera.y - half_h - org[1]) / cs)) - 2;
            const int vy1 = core::saturate_cast<int>(std::ceil((s_.camera.y + half_h - org[1]) / cs)) + 2;
            for (const PreviewCell& c : move_preview_cells_) {
                const int nx = c.x + dx, ny = c.y + dy;
                if (nx < vx0 || nx > vx1 || ny < vy0 || ny > vy1) continue;
                out.push_back({nx, ny, c.packed, false});
            }
            return;
        }
    }
    if (has_hover) {
        if (tool == TileTool::Brush || tool == TileTool::Rect || tool == TileTool::Line || tool == TileTool::Fill) {
            push_stamp_at(hover_x, hover_y, false);
        } else if (tool == TileTool::Eraser) {
            out.push_back({hover_x, hover_y, 0, true});
        } else if (tool == TileTool::Picker || tool == TileTool::Select) {
            out.push_back({hover_x, hover_y, 0, false});
        }
    }
}

namespace {

CommandResult cmd_tile_set_new(Session& s, const CommandArgs& a) {
    if (!s.has_project() || s.assets() == nullptr) return CommandResult::fail("no project open");
    std::string rel = a.str("path");
    std::string name = a.str("name");
    if (rel.empty() && !name.empty()) rel = "assets/tilesets/" + name + std::string(kTileSetEnding);
    if (rel.empty()) return CommandResult::fail("name or path (assets/.../*.tileset.json) is required");
    if (!rel.starts_with("assets/") || !rel.ends_with(kTileSetEnding) || rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos)
        return CommandResult::fail("tileset path must lie below assets/ and end in .tileset.json: " + rel);
    if (name.empty()) {
        name = rel.substr(rel.rfind('/') + 1);
        name.resize(name.size() - kTileSetEnding.size());
    }
    std::string full, error;
    if (!project_path(s, "path", rel, full, error)) return CommandResult::fail(error);
    const bool existed = platform::exists(full);
    if (existed && !a.flag("overwrite"))
        return CommandResult::fail("tileset already exists (pass overwrite=true): " + rel);

    ph::TileSetData data;
    data.name = name;
    data.columns = static_cast<std::uint32_t>(std::clamp<int>(static_cast<int>(a.num("columns", 8.0)), 1, 256));

    const bool default_solid = a.get("solid") != nullptr ? a.flag("solid") : true;
    const std::string from_sheet = a.str("from_sheet");
    if (!from_sheet.empty()) {
        std::string srel = from_sheet;
        if (srel.starts_with("assets/")) srel.erase(0, 7);
        const auto rec = s.assets()->find_path(srel);
        if (rec == nullptr || rec->kind != assets::Kind::Texture) return CommandResult::fail("no imported texture at " + srel);
        assets::SpriteImport table;
        if (!assets::read_sprite_table(rec->metadata, table, error) || table.sprites.empty()) {
            // Single-sprite texture fallback
            const assets::AssetId sid = assets::find_sprite(*s.assets(), srel);
            if (!sid.valid()) return CommandResult::fail(srel + " has no sprites: slice it in Sprite Slicer first");
            ph::TileDef td;
            td.id = 1;
            td.name = name;
            td.sprite = sid.value;
            td.solid = default_solid;
            td.shape.kind = ph::TileShapeKind::Full;
            td.shape.preset = "full";
            td.order = 0;
            data.tiles.push_back(std::move(td));
            data.columns = 1;
        } else {
            // Infer sheet column count from sprite rect grid when regular.
            if (a.get("columns") == nullptr && !table.sprites.empty()) {
                std::set<std::uint32_t> xs;
                for (const auto& sp : table.sprites) xs.insert(sp.rect.x);
                if (!xs.empty()) data.columns = static_cast<std::uint32_t>(std::clamp<std::size_t>(xs.size(), 1, 256));
            }
            const auto man = s.assets()->manifest_snapshot();
            const assets::ManifestEntry* me = man ? man->find(rec->id) : nullptr;
            if (table.sprites.size() > ph::kMaxTileId) {
                return CommandResult::fail("sprite sheet has " + std::to_string(table.sprites.size()) + " sprites, exceeding the 8,191 tile limit");
            }
            std::uint16_t next_id = 1;
            for (const assets::SpriteDef& sd : table.sprites) {
                assets::AssetId sid{};
                const std::string sub_name = "sprite:" + sd.name;
                for (const auto& sa : rec->subassets) if (sa.name == sub_name) { sid = sa.id; break; }
                if (!sid.valid() && me != nullptr) {
                    for (const auto& sa : me->subassets) if (sa.name == sub_name) { sid = sa.id; break; }
                }
                if (!sid.valid()) sid = assets::AssetId::sub(rec->id, sub_name);
                ph::TileDef td;
                td.id = next_id;
                td.name = sd.name;
                td.sprite = sid.value;
                td.solid = default_solid;
                td.shape.kind = ph::TileShapeKind::Full;
                td.shape.preset = "full";
                td.order = static_cast<std::int32_t>(next_id - 1);
                data.tiles.push_back(std::move(td));
                ++next_id;
            }
        }
    }

    if (const Value* tv = a.get("tiles"); tv != nullptr) {
        if (tv->type() != Type::Array) return CommandResult::fail("tiles must be an array");
        Array norm_tiles;
        norm_tiles.reserve(tv->as_array().size());
        std::int64_t auto_id = 1;
        for (const Value& item : tv->as_array()) {
            if (item.type() != Type::Object) return CommandResult::fail("each tile entry must be an object");
            Object nt;
            std::int64_t raw_id = auto_id;
            if (const Value* idv = item.find("id"); idv != nullptr) {
                if (!idv->is_number()) return CommandResult::fail("tile id must be between 1 and 8191");
                raw_id = idv->as_int();
            }
            if (raw_id < 1 || raw_id > ph::kMaxTileId) return CommandResult::fail("tile id must be between 1 and 8191");
            auto_id = std::max(auto_id, raw_id + 1);
            nt.emplace_back("id", Value(raw_id));

            if (const Value* nv = item.find("name"); nv != nullptr) {
                if (nv->type() != Type::String) return CommandResult::fail("tile name must be a string");
                nt.emplace_back("name", *nv);
            } else {
                nt.emplace_back("name", Value("tile_" + std::to_string(raw_id)));
            }
            if (const Value* sv = item.find("sprite"); sv != nullptr) {
                if (sv->type() != Type::String) return CommandResult::fail("tile sprite must be a string");
                if (!sv->as_string().empty()) {
                    assets::AssetId sid = assets::AssetId::parse(sv->as_string());
                    if (!sid.valid()) sid = assets::find_sprite(*s.assets(), sv->as_string());
                    if (!sid.valid()) return CommandResult::fail("unknown sprite " + sv->as_string());
                    nt.emplace_back("sprite", Value(hex_id(sid.value)));
                }
            }
            if (const Value* pv = item.find("prefab"); pv != nullptr) {
                if (pv->type() != Type::String) return CommandResult::fail("tile prefab must be a string");
                if (!pv->as_string().empty()) nt.emplace_back("prefab", *pv);
            }
            if (const Value* sol = item.find("solid"); sol != nullptr) {
                if (sol->type() != Type::Bool) return CommandResult::fail("tile solid must be a bool");
                nt.emplace_back("solid", *sol);
            } else {
                nt.emplace_back("solid", Value(default_solid));
            }
            if (const Value* ord = item.find("order"); ord != nullptr) {
                if (!ord->is_number()) return CommandResult::fail("tile order must be a number");
                nt.emplace_back("order", *ord);
            } else {
                nt.emplace_back("order", Value(static_cast<std::int64_t>(norm_tiles.size())));
            }
            if (const Value* sh = item.find("shape"); sh != nullptr) {
                if (sh->type() != Type::String && sh->type() != Type::Object)
                    return CommandResult::fail("shape must be a preset string or object");
                nt.emplace_back("shape", *sh);
            } else {
                nt.emplace_back("shape", Value("full"));
            }
            norm_tiles.emplace_back(std::move(nt));
        }
        Object doc_obj;
        doc_obj.emplace_back("format", Value(std::string(ph::kTileSetFormat)));
        doc_obj.emplace_back("version", Value(ph::kTileSetVersion));
        doc_obj.emplace_back("name", Value(data.name));
        doc_obj.emplace_back("columns", Value(static_cast<std::int64_t>(data.columns)));
        doc_obj.emplace_back("tiles", Value(std::move(norm_tiles)));
        doc_obj.emplace_back("stamps", Value(Array{}));
        ph::TileSetData parsed;
        if (!ph::parse_tileset(core::json::write(Value(std::move(doc_obj))), parsed, error))
            return CommandResult::fail(error);
        data = std::move(parsed);
    }

    const std::string written = ph::write_tileset_json(data);
    auto after_parsed = std::make_shared<ph::TileSetData>();
    if (!ph::parse_tileset(written, *after_parsed, error)) return CommandResult::fail(error);
    if (const sc::Project* proj = s.project()) ph::resolve_tileset_prefabs(*proj, *after_parsed);

    auto binding = std::make_shared<TileSetBinding>();
    binding->after = after_parsed;
    std::optional<core::ContentHash> read_as;
    if (std::string prev_txt; existed && platform::read_text(full, prev_txt)) {
        auto prev_parsed = std::make_shared<ph::TileSetData>();
        if (ph::parse_tileset(prev_txt, *prev_parsed, error)) binding->before = prev_parsed;
        read_as = core::content_hash(prev_txt);
    }

    // Assign a deterministic AssetId for new tilesets in assets.manifest.json so events and commands match byte for byte.
    const std::string under_assets = rel.substr(7);
    const auto man_snap = s.assets()->manifest_snapshot();
    assets::AssetId chosen_id{};
    bool add_manifest_entry = false;
    if (man_snap) {
        if (const assets::ManifestEntry* me = man_snap->find_path(under_assets); me != nullptr) {
            chosen_id = me->id;
        } else {
            chosen_id = assets::AssetId::sub(assets::AssetId{kTileSetIdNamespace}, under_assets);
            if (man_snap->find(chosen_id) != nullptr) chosen_id = assets::AssetId::random();
            add_manifest_entry = true;
        }
    }
    binding->id = chosen_id.value;

    FilePlan plan("Tile Set " + rel);
    plan.write(rel, written, read_as);
    if (add_manifest_entry && man_snap) {
        const std::string man_path = platform::join(s.project_folder(), "assets.manifest.json");
        std::string man_txt;
        assets::Manifest copy;
        if (platform::read_text(man_path, man_txt) && copy.load(man_path)) {
            assets::ManifestEntry ne;
            ne.id = chosen_id;
            ne.path = under_assets;
            ne.licence = std::string(copy.default_licence().empty() ? std::string_view("proprietary") : copy.default_licence());
            copy.add(std::move(ne));
            plan.write("assets.manifest.json", write_sorted_manifest_json(copy), core::content_hash(man_txt));
        }
    }
    plan.with(scanned_state(s, plan));
    plan.with(std::make_shared<TileSetParticipant>(binding));
    return files_first(s, "tile.set.new", a, std::move(plan), [binding, rel, under_assets, after_parsed](Session& to, const sc::Result& step) {
        if (!step.ok) return CommandResult::fail(step.reason);
        if (binding->id == 0) binding->id = resolve_tileset_id(to, under_assets);
        if (binding->id != 0) ph::bind_tileset(binding->id, after_parsed);
        tile_palette(to).set_tileset(rel, binding->id);
        to.touch("assets");
        return CommandResult::success(Value(Object{
            {"id", Value(hex_id(binding->id))},
            {"path", Value(rel)},
            {"tiles", Value(static_cast<std::int64_t>(after_parsed->tiles.size()))},
            {"undo", Value(true)},
        }));
    });
}

CommandResult cmd_tile_layer_new(Session& s, const CommandArgs& a) {
    if (!s.active() || !s.active()->doc) return CommandResult::fail("no active scene");
    const sc::Document& doc = *s.active()->doc;
    TilePalette& tp = tile_palette(s);
    const std::size_t existing = tp.scene_tile_layers().size();
    std::string name = a.str("name");
    if (name.empty()) name = "Tile Layer " + std::to_string(existing + 1);

    sc::LocalId parent{};
    if (const std::string ps = a.str("parent"); !ps.empty()) {
        parent = sc::LocalId::parse(ps);
        if (!parent.valid() || doc.find(parent) == nullptr) return CommandResult::fail("parent entity not found: " + ps);
    }

    std::uint64_t ts_id = 0;
    if (const Value* tsv = a.get("tileset"); tsv != nullptr) {
        if (tsv->type() != Type::String) return CommandResult::fail("tileset must be a string");
        if (!tsv->as_string().empty()) {
            ts_id = resolve_tileset_id(s, tsv->as_string());
            if (ts_id == 0) return CommandResult::fail("unknown tileset: " + tsv->as_string());
        }
    } else if (tp.tileset_id != 0) {
        ts_id = tp.tileset_id;
    }

    double org[2] = {0.0, 0.0};
    if (const Value* ov = a.get("origin"); ov && ov->type() == Type::Array && ov->as_array().size() >= 2) {
        if (ov->as_array()[0].is_number()) org[0] = ov->as_array()[0].as_double();
        if (ov->as_array()[1].is_number()) org[1] = ov->as_array()[1].as_double();
    }
    const double cell_size = std::max(0.001, a.num("cell_size", 1.0));
    const double depth = a.num("depth", 0.0);
    const std::int64_t sorting_layer = static_cast<std::int64_t>(a.num("sorting_layer", 0.0));
    const std::int64_t order = static_cast<std::int64_t>(a.num("order", static_cast<double>(existing)));

    const sc::LocalId lid = doc.next_id();
    sc::Command mk = sc::cmd_create(name, parent, 0xFFFFFFFFu, lid);
    mk.stable = det_stable_id(doc, core::fnv1a64("tile-layer:" + s.active()->name + ":" + name + ":" + lid.str()));
    Value comp(Object{
        {"$v", Value(2)},
        {"focus", Value(std::string())},
        {"tileset", Value(std::string())},
        {"tile_set", Value(hex_id(ts_id))},
        {"origin", Value(Array{Value(org[0]), Value(org[1])})},
        {"center", Value(Array{Value(0.0), Value(0.0)})},
        {"cell_size", Value(cell_size)},
        {"depth", Value(depth)},
        {"radius", Value(2)},
        {"sorting_layer", Value(sorting_layer)},
        {"order", Value(order)},
    });
    std::vector<sc::Command> batch;
    batch.push_back(std::move(mk));
    batch.push_back(sc::cmd_set_component(lid, "TileLayer2D", std::move(comp)));
    const sc::Result r = s.apply(sc::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    tp.set_active_layer(lid);
    return CommandResult::success(Value(Object{
        {"created", Value(lid.str())},
        {"name", Value(name)},
        {"tileset", Value(hex_id(ts_id))},
    }));
}

CommandResult cmd_tile_stamp_save(Session& s, const CommandArgs& a) {
    if (!s.has_project() || s.assets() == nullptr) return CommandResult::fail("no project open");
    TilePalette& tp = tile_palette(s);
    std::string rel = a.str("tileset");
    std::uint64_t tid = 0;
    if (!rel.empty()) {
        tid = resolve_tileset_id(s, rel);
        if (!rel.starts_with("assets/") && tid != 0) {
            if (const auto rec = s.assets()->find(assets::AssetId{tid})) rel = "assets/" + rec->path;
        }
    } else if (!tp.tileset_path.empty()) {
        rel = tp.tileset_path;
        tid = tp.tileset_id != 0 ? tp.tileset_id : resolve_tileset_id(s, rel);
    } else if (tp.tileset_id != 0) {
        tid = tp.tileset_id;
        if (const auto rec = s.assets()->find(assets::AssetId{tid})) rel = "assets/" + rec->path;
    }
    if (rel.empty() || !rel.ends_with(kTileSetEnding)) return CommandResult::fail("no active tileset");
    std::string full, error;
    if (!project_path(s, "tileset", rel, full, error)) return CommandResult::fail(error);
    std::string disk_txt;
    if (!platform::read_text(full, disk_txt)) return CommandResult::fail("cannot read tileset " + rel);
    const core::ContentHash read_as = core::content_hash(disk_txt);

    ph::TileSetData updated;
    if (!ph::parse_tileset(disk_txt, updated, error)) return CommandResult::fail(rel + ": " + error);
    auto before_parsed = std::make_shared<ph::TileSetData>(updated);
    if (const sc::Project* proj = s.project()) ph::resolve_tileset_prefabs(*proj, *before_parsed);

    StampData stamp;
    if (!parse_stamp_arg(a, tp, stamp, error)) return CommandResult::fail(error);
    if (stamp.w > 64 || stamp.h > 64) return CommandResult::fail("saved stamp width and height must be 1..64");
    if (!validate_stamp_in_set(updated, stamp, error)) return CommandResult::fail(error);

    ph::TileStamp st;
    st.name = a.str("name");
    if (st.name.empty()) st.name = "Stamp " + std::to_string(updated.stamps.size() + 1);
    st.width = stamp.w;
    st.height = stamp.h;
    st.cells = stamp.cells;
    const std::string saved_name = st.name;
    updated.stamps.push_back(std::move(st));

    const std::string written = ph::write_tileset_json(updated);
    auto after_parsed = std::make_shared<ph::TileSetData>();
    if (!ph::parse_tileset(written, *after_parsed, error)) return CommandResult::fail(error);
    if (const sc::Project* proj = s.project()) ph::resolve_tileset_prefabs(*proj, *after_parsed);

    if (tid == 0) tid = resolve_tileset_id(s, rel);
    auto binding = std::make_shared<TileSetBinding>();
    binding->id = tid;
    binding->before = before_parsed;
    binding->after = after_parsed;
    FilePlan plan("Save Tile Stamp " + saved_name);
    plan.write(rel, written, read_as);
    plan.with(std::make_shared<TileSetParticipant>(binding));
    return files_first(s, "tile.stamp.save", a, std::move(plan), [binding, rel, saved_name, after_parsed](Session& to, const sc::Result& step) {
        if (!step.ok) return CommandResult::fail(step.reason);
        if (binding->id != 0) ph::bind_tileset(binding->id, after_parsed);
        tile_palette(to).touch();
        to.touch("assets");
        return CommandResult::success(Value(Object{
            {"tileset", Value(rel)},
            {"name", Value(saved_name)},
            {"stamps", Value(static_cast<std::int64_t>(after_parsed->stamps.size()))},
            {"undo", Value(true)},
        }));
    });
}

CommandResult cmd_tile_paint(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("tiles.paint", "editor");
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    const TilePalette& tp = tile_palette(s);
    StampData stamp;
    if (!parse_stamp_arg(a, tp, stamp, error)) return CommandResult::fail(error);
    const bool uses_palette_stamp = a.get("tile") == nullptr && a.get("stamp") == nullptr;
    const std::uint64_t check_ts = (uses_palette_stamp && a.str("layer").empty()) ? tp.tileset_id : 0;
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    std::uint64_t attach_ts = 0;
    const auto ts_doc = layer_tileset(s, layer_id, error, &legacy, check_ts, false, &attach_ts);
    if (!ts_doc) return CommandResult::fail(error);
    if (a.get("cells") == nullptr) {
        if (!validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
    }

    struct PaintOp { int x = 0, y = 0; bool use_stamp = false; std::uint16_t packed = 0; };
    std::vector<PaintOp> ops;
    if (const Value* cv = a.get("cells"); cv != nullptr) {
        if (cv->type() != Type::Array) return CommandResult::fail("cells must be an array");
        if (cv->as_array().size() > static_cast<std::size_t>(kMaxCommandCells))
            return CommandResult::fail("cells exceeds 1,000,000 entries");
        ops.reserve(cv->as_array().size());
        std::int64_t total_writes = 0;
        for (const Value& item : cv->as_array()) {
            if (item.type() == Type::Array && item.as_array().size() >= 2) {
                int cx = 0, cy = 0;
                if (!read_cell_int(&item.as_array()[0], "cell x", cx, error) || !read_cell_int(&item.as_array()[1], "cell y", cy, error))
                    return CommandResult::fail(error);
                if (item.as_array().size() >= 3) {
                    if (!item.as_array()[2].is_number()) return CommandResult::fail("tile must be a number 0..8191");
                    const std::int64_t raw_tid = item.as_array()[2].as_int();
                    if (raw_tid < 0 || raw_tid > ph::kMaxTileId) return CommandResult::fail("tile id out of range");
                    const std::uint16_t tid = static_cast<std::uint16_t>(raw_tid);
                    if (!validate_tile_id_in_set(*ts_doc, tid, error)) return CommandResult::fail(error);
                    std::uint8_t turn = 0;
                    if (item.as_array().size() >= 4) {
                        if (!item.as_array()[3].is_number()) return CommandResult::fail("turn must be a number 0..7");
                        turn = static_cast<std::uint8_t>(item.as_array()[3].as_int() & 7);
                    }
                    if (++total_writes > kMaxCommandCells) return CommandResult::fail("paint exceeds 1,000,000 cells");
                    ops.push_back({cx, cy, false, ph::pack_tile_cell(tid, turn)});
                } else {
                    if (!validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
                    if (!check_cell_span(static_cast<std::int64_t>(cx) + stamp.w - 1, static_cast<std::int64_t>(cy) + stamp.h - 1, error))
                        return CommandResult::fail(error);
                    total_writes += static_cast<std::int64_t>(stamp.w) * stamp.h;
                    if (total_writes > kMaxCommandCells) return CommandResult::fail("paint exceeds 1,000,000 cells");
                    ops.push_back({cx, cy, true, 0});
                }
            } else if (item.type() == Type::Object) {
                int cx = 0, cy = 0;
                if (!read_cell_int(item.find("x"), "cell x", cx, error) || !read_cell_int(item.find("y"), "cell y", cy, error))
                    return CommandResult::fail(error);
                if (const Value* tv = item.find("tile"); tv != nullptr) {
                    if (!tv->is_number()) return CommandResult::fail("tile must be a number 0..8191");
                    const std::int64_t raw_tid = tv->as_int();
                    if (raw_tid < 0 || raw_tid > ph::kMaxTileId) return CommandResult::fail("tile id out of range");
                    const std::uint16_t tid = static_cast<std::uint16_t>(raw_tid);
                    if (!validate_tile_id_in_set(*ts_doc, tid, error)) return CommandResult::fail(error);
                    std::uint8_t turn = 0;
                    if (const Value* trv = item.find("turn"); trv != nullptr) {
                        if (!trv->is_number()) return CommandResult::fail("turn must be a number 0..7");
                        turn = static_cast<std::uint8_t>(trv->as_int() & 7);
                    }
                    if (++total_writes > kMaxCommandCells) return CommandResult::fail("paint exceeds 1,000,000 cells");
                    ops.push_back({cx, cy, false, ph::pack_tile_cell(tid, turn)});
                } else {
                    if (!validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
                    if (!check_cell_span(static_cast<std::int64_t>(cx) + stamp.w - 1, static_cast<std::int64_t>(cy) + stamp.h - 1, error))
                        return CommandResult::fail(error);
                    total_writes += static_cast<std::int64_t>(stamp.w) * stamp.h;
                    if (total_writes > kMaxCommandCells) return CommandResult::fail("paint exceeds 1,000,000 cells");
                    ops.push_back({cx, cy, true, 0});
                }
            } else {
                return CommandResult::fail("each cell entry must be [x, y, ...] or {x, y, ...}");
            }
        }
    } else if (a.get("x") != nullptr && a.get("y") != nullptr) {
        int cx = 0, cy = 0;
        if (!read_cell_arg(a, "x", cx, error) || !read_cell_arg(a, "y", cy, error)) return CommandResult::fail(error);
        if (!check_cell_span(static_cast<std::int64_t>(cx) + stamp.w - 1, static_cast<std::int64_t>(cy) + stamp.h - 1, error))
            return CommandResult::fail(error);
        ops.push_back({cx, cy, true, 0});
    } else {
        return CommandResult::fail("x and y or cells array is required");
    }

    std::set<std::pair<int, int>> touched_chunks;
    for (const PaintOp& op : ops) {
        if (op.use_stamp) {
            const int cx0 = floor_div16(op.x), cx1 = floor_div16(op.x + static_cast<int>(stamp.w) - 1);
            const int cy0 = floor_div16(op.y), cy1 = floor_div16(op.y + static_cast<int>(stamp.h) - 1);
            for (int cy = cy0; cy <= cy1; ++cy) for (int cx = cx0; cx <= cx1; ++cx) touched_chunks.emplace(cx, cy);
        } else {
            touched_chunks.emplace(floor_div16(op.x), floor_div16(op.y));
        }
    }
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);

    std::uint32_t changed = 0;
    const bool multi = stamp.w > 1 || stamp.h > 1;
    const auto place_stamp = [&](int ox, int oy) {
        for (std::uint32_t dy = 0; dy < stamp.h; ++dy) {
            for (std::uint32_t dx = 0; dx < stamp.w; ++dx) {
                const std::uint16_t val = stamp.cells[static_cast<std::size_t>(dy) * stamp.w + dx];
                if (multi && ph::tile_cell_id(val) == 0) continue;
                if (map.set(ox + static_cast<int>(dx), oy + static_cast<int>(dy), val)) ++changed;
            }
        }
    };
    for (const PaintOp& op : ops) {
        if (op.use_stamp) place_stamp(op.x, op.y);
        else if (map.set(op.x, op.y, op.packed)) ++changed;
    }

    CommitStats cs;
    if (!commit_chunk_map(s, layer_id, map, false, cs, error, &legacy, attach_ts)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"changed", Value(static_cast<std::int64_t>(changed))},
        {"chunks_created", Value(static_cast<std::int64_t>(cs.chunks_created))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

CommandResult cmd_tile_rect(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("tiles.rect", "editor");
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
    if (!read_cell_arg(a, "x0", rx0, error) || !read_cell_arg(a, "y0", ry0, error) ||
        !read_cell_arg(a, "x1", rx1, error) || !read_cell_arg(a, "y1", ry1, error))
        return CommandResult::fail(error);
    const int x0 = std::min(rx0, rx1), x1 = std::max(rx0, rx1);
    const int y0 = std::min(ry0, ry1), y1 = std::max(ry0, ry1);
    if (!check_rect_limit(x0, y0, x1, y1, kMaxCommandCells, "rectangle", error)) return CommandResult::fail(error);
    const TilePalette& tp = tile_palette(s);
    StampData stamp;
    if (!parse_stamp_arg(a, tp, stamp, error)) return CommandResult::fail(error);
    const bool uses_palette_stamp = a.get("tile") == nullptr && a.get("stamp") == nullptr;
    const std::uint64_t check_ts = (uses_palette_stamp && a.str("layer").empty()) ? tp.tileset_id : 0;
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    std::uint64_t attach_ts = 0;
    const auto ts_doc = layer_tileset(s, layer_id, error, &legacy, check_ts, false, &attach_ts);
    if (!ts_doc || !validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
    std::set<std::pair<int, int>> touched_chunks;
    for (int cy = floor_div16(y0); cy <= floor_div16(y1); ++cy)
        for (int cx = floor_div16(x0); cx <= floor_div16(x1); ++cx)
            touched_chunks.emplace(cx, cy);
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);

    std::uint32_t changed = 0;
    const bool multi = stamp.w > 1 || stamp.h > 1;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const std::uint16_t val = stamp.at(x - x0, y - y0);
            if (multi && ph::tile_cell_id(val) == 0) continue;
            if (map.set(x, y, val)) ++changed;
        }

    CommitStats cs;
    if (!commit_chunk_map(s, layer_id, map, false, cs, error, &legacy, attach_ts)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"changed", Value(static_cast<std::int64_t>(changed))},
        {"chunks_created", Value(static_cast<std::int64_t>(cs.chunks_created))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

CommandResult cmd_tile_line(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("tiles.line", "editor");
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!read_cell_arg(a, "x0", x0, error) || !read_cell_arg(a, "y0", y0, error) ||
        !read_cell_arg(a, "x1", x1, error) || !read_cell_arg(a, "y1", y1, error))
        return CommandResult::fail(error);
    const TilePalette& tp = tile_palette(s);
    StampData stamp;
    if (!parse_stamp_arg(a, tp, stamp, error)) return CommandResult::fail(error);
    const std::int64_t steps = std::max(std::llabs(static_cast<std::int64_t>(x1) - x0), std::llabs(static_cast<std::int64_t>(y1) - y0)) + 1;
    const std::int64_t stamp_area = static_cast<std::int64_t>(stamp.w) * stamp.h;
    if (steps > kMaxCommandCells || stamp_area > kMaxCommandCells / steps)
        return CommandResult::fail("line exceeds 1,000,000 cells");
    if (!check_cell_span(static_cast<std::int64_t>(std::max(x0, x1)) + stamp.w - 1,
                         static_cast<std::int64_t>(std::max(y0, y1)) + stamp.h - 1, error))
        return CommandResult::fail(error);
    const bool uses_palette_stamp = a.get("tile") == nullptr && a.get("stamp") == nullptr;
    const std::uint64_t check_ts = (uses_palette_stamp && a.str("layer").empty()) ? tp.tileset_id : 0;
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    std::uint64_t attach_ts = 0;
    const auto ts_doc = layer_tileset(s, layer_id, error, &legacy, check_ts, false, &attach_ts);
    if (!ts_doc || !validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
    std::vector<std::pair<int, int>> pts;
    bresenham_cells(x0, y0, x1, y1, pts);
    std::set<std::pair<int, int>> touched_chunks;
    for (const auto& [cx, cy] : pts) {
        for (int bcy = floor_div16(cy); bcy <= floor_div16(cy + static_cast<int>(stamp.h) - 1); ++bcy)
            for (int bcx = floor_div16(cx); bcx <= floor_div16(cx + static_cast<int>(stamp.w) - 1); ++bcx)
                touched_chunks.emplace(bcx, bcy);
    }
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);

    std::uint32_t changed = 0;
    const bool multi = stamp.w > 1 || stamp.h > 1;
    for (const auto& [cx, cy] : pts) {
        for (std::uint32_t dy = 0; dy < stamp.h; ++dy)
            for (std::uint32_t dx = 0; dx < stamp.w; ++dx) {
                const std::uint16_t val = stamp.cells[static_cast<std::size_t>(dy) * stamp.w + dx];
                if (multi && ph::tile_cell_id(val) == 0) continue;
                if (map.set(cx + static_cast<int>(dx), cy + static_cast<int>(dy), val)) ++changed;
            }
    }

    CommitStats cs;
    if (!commit_chunk_map(s, layer_id, map, false, cs, error, &legacy, attach_ts)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"changed", Value(static_cast<std::int64_t>(changed))},
        {"chunks_created", Value(static_cast<std::int64_t>(cs.chunks_created))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

CommandResult cmd_tile_fill(Session& s, const CommandArgs& a) {
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    int sx = 0, sy = 0;
    if (!read_cell_arg(a, "x", sx, error) || !read_cell_arg(a, "y", sy, error)) return CommandResult::fail(error);
    const TilePalette& tp = tile_palette(s);
    StampData stamp;
    if (!parse_stamp_arg(a, tp, stamp, error)) return CommandResult::fail(error);
    const bool uses_palette_stamp = a.get("tile") == nullptr && a.get("stamp") == nullptr;
    const std::uint64_t check_ts = (uses_palette_stamp && a.str("layer").empty()) ? tp.tileset_id : 0;
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    std::uint64_t attach_ts = 0;
    const auto ts_doc = layer_tileset(s, layer_id, error, &legacy, check_ts, false, &attach_ts);
    if (!ts_doc || !validate_stamp_in_set(*ts_doc, stamp, error)) return CommandResult::fail(error);
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy)) return CommandResult::fail(error);

    const FillResult fr = run_bounded_fill(map, sx, sy, stamp);
    if (fr.refused) return CommandResult::fail(fr.message);
    CommitStats cs;
    if (fr.changed > 0 && !commit_chunk_map(s, layer_id, map, false, cs, error, &legacy, attach_ts)) return CommandResult::fail(error);
    if (!fr.message.empty()) {
        tile_palette(s).status = fr.message;
        s.log(core::Severity::Info, "tiles", fr.message);
    }
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"changed", Value(static_cast<std::int64_t>(fr.changed))},
        {"clamped", Value(fr.clamped)},
        {"bounds", Value(Array{Value(fr.bounds[0]), Value(fr.bounds[1]), Value(fr.bounds[2]), Value(fr.bounds[3])})},
        {"message", Value(fr.message)},
        {"chunks_created", Value(static_cast<std::int64_t>(cs.chunks_created))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

CommandResult cmd_tile_erase(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("tiles.erase", "editor");
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    std::vector<std::pair<int, int>> pts;
    int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
    bool is_rect = false;
    if (const Value* cv = a.get("cells"); cv != nullptr) {
        if (cv->type() != Type::Array) return CommandResult::fail("cells must be an array");
        if (cv->as_array().size() > static_cast<std::size_t>(kMaxCommandCells))
            return CommandResult::fail("erase cells exceeds 1,000,000 entries");
        pts.reserve(cv->as_array().size());
        for (const Value& item : cv->as_array()) {
            if (item.type() != Type::Array || item.as_array().size() < 2)
                return CommandResult::fail("each erase cell must be [x, y]");
            int cx = 0, cy = 0;
            if (!read_cell_int(&item.as_array()[0], "cell x", cx, error) || !read_cell_int(&item.as_array()[1], "cell y", cy, error))
                return CommandResult::fail(error);
            pts.emplace_back(cx, cy);
        }
    } else if (a.get("x0") != nullptr || a.get("y0") != nullptr || a.get("x1") != nullptr || a.get("y1") != nullptr) {
        if (!read_cell_arg(a, "x0", rx0, error) || !read_cell_arg(a, "y0", ry0, error) ||
            !read_cell_arg(a, "x1", rx1, error) || !read_cell_arg(a, "y1", ry1, error))
            return CommandResult::fail(error);
        const int x0 = std::min(rx0, rx1), x1 = std::max(rx0, rx1);
        const int y0 = std::min(ry0, ry1), y1 = std::max(ry0, ry1);
        if (!check_rect_limit(x0, y0, x1, y1, kMaxCommandCells, "erase rectangle", error)) return CommandResult::fail(error);
        rx0 = x0; rx1 = x1; ry0 = y0; ry1 = y1;
        is_rect = true;
    } else if (a.get("x") != nullptr && a.get("y") != nullptr) {
        int cx = 0, cy = 0;
        if (!read_cell_arg(a, "x", cx, error) || !read_cell_arg(a, "y", cy, error)) return CommandResult::fail(error);
        pts.emplace_back(cx, cy);
    } else {
        return CommandResult::fail("x/y, x0/y0/x1/y1 or cells array is required");
    }

    std::set<std::pair<int, int>> touched_chunks;
    if (is_rect) {
        for (int cy = floor_div16(ry0); cy <= floor_div16(ry1); ++cy)
            for (int cx = floor_div16(rx0); cx <= floor_div16(rx1); ++cx)
                touched_chunks.emplace(cx, cy);
    } else {
        for (const auto& [cx, cy] : pts) touched_chunks.emplace(floor_div16(cx), floor_div16(cy));
    }
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);

    std::uint32_t changed = 0;
    if (is_rect) {
        for (int y = ry0; y <= ry1; ++y)
            for (int x = rx0; x <= rx1; ++x)
                if (map.set(x, y, 0)) ++changed;
    } else {
        for (const auto& [cx, cy] : pts) if (map.set(cx, cy, 0)) ++changed;
    }

    CommitStats cs;
    if (!commit_chunk_map(s, layer_id, map, true, cs, error, &legacy)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"changed", Value(static_cast<std::int64_t>(changed))},
        {"chunks_removed", Value(static_cast<std::int64_t>(cs.chunks_removed))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

CommandResult cmd_tile_pick(Session& s, const CommandArgs& a) {
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid()) return CommandResult::fail(error);
    const bool has_rect = a.get("x0") != nullptr || a.get("y0") != nullptr || a.get("x1") != nullptr || a.get("y1") != nullptr;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (has_rect) {
        int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        if (!read_cell_arg(a, "x0", rx0, error) || !read_cell_arg(a, "y0", ry0, error) ||
            !read_cell_arg(a, "x1", rx1, error) || !read_cell_arg(a, "y1", ry1, error))
            return CommandResult::fail(error);
        x0 = std::min(rx0, rx1); x1 = std::max(rx0, rx1);
        y0 = std::min(ry0, ry1); y1 = std::max(ry0, ry1);
    } else if (a.get("x") != nullptr && a.get("y") != nullptr) {
        if (!read_cell_arg(a, "x", x0, error) || !read_cell_arg(a, "y", y0, error)) return CommandResult::fail(error);
        x1 = x0; y1 = y0;
    } else {
        return CommandResult::fail("x and y (or x0, y0, x1, y1) are required");
    }
    const std::int64_t w64 = static_cast<std::int64_t>(x1) - static_cast<std::int64_t>(x0) + 1;
    const std::int64_t h64 = static_cast<std::int64_t>(y1) - static_cast<std::int64_t>(y0) + 1;
    if (w64 <= 0 || h64 <= 0 || w64 > 1024 || h64 > 1024 || w64 * h64 > kMaxCommandCells)
        return CommandResult::fail("pick region exceeds 1024 x 1024");
    std::set<std::pair<int, int>> touched_chunks;
    for (int cy = floor_div16(y0); cy <= floor_div16(y1); ++cy)
        for (int cx = floor_div16(x0); cx <= floor_div16(x1); ++cx)
            touched_chunks.emplace(cx, cy);
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);
    const std::uint32_t w = static_cast<std::uint32_t>(w64);
    const std::uint32_t h = static_cast<std::uint32_t>(h64);
    std::vector<std::uint16_t> cells(static_cast<std::size_t>(w) * h, 0);
    Array cells_arr;
    cells_arr.reserve(cells.size());
    for (std::uint32_t dy = 0; dy < h; ++dy) {
        for (std::uint32_t dx = 0; dx < w; ++dx) {
            const std::uint16_t c = map.get(x0 + static_cast<int>(dx), y0 + static_cast<int>(dy));
            cells[static_cast<std::size_t>(dy) * w + dx] = c;
            cells_arr.emplace_back(Array{Value(static_cast<std::int64_t>(ph::tile_cell_id(c))), Value(static_cast<std::int64_t>(ph::tile_cell_turn(c)))});
        }
    }
    const bool select_brush = a.get("select") == nullptr || a.flag("select");
    if (select_brush) {
        TilePalette& tp = tile_palette(s);
        tp.select_stamp(w, h, cells);
        if (s.camera.mode_2d) tp.set_tool(tp.tool == TileTool::Picker ? TileTool::Brush : tp.tool, true);
    }
    const std::uint16_t first = cells.front();
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"x", Value(static_cast<std::int64_t>(x0))},
        {"y", Value(static_cast<std::int64_t>(y0))},
        {"tile", Value(static_cast<std::int64_t>(ph::tile_cell_id(first)))},
        {"turn", Value(static_cast<std::int64_t>(ph::tile_cell_turn(first)))},
        {"stamp", Value(Object{{"width", Value(static_cast<std::int64_t>(w))}, {"height", Value(static_cast<std::int64_t>(h))}, {"cells", Value(std::move(cells_arr))}})},
    }));
}

CommandResult cmd_tile_move(Session& s, const CommandArgs& a) {
    JAGE_PROFILE_ZONE("tiles.move", "editor");
    std::string error;
    const sc::LocalId layer_id = resolve_layer(s, a, error);
    if (!layer_id.valid() || !check_layer_unlocked(s, layer_id, error)) return CommandResult::fail(error);
    int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0, dx = 0, dy = 0;
    if (!read_cell_arg(a, "x0", rx0, error) || !read_cell_arg(a, "y0", ry0, error) ||
        !read_cell_arg(a, "x1", rx1, error) || !read_cell_arg(a, "y1", ry1, error) ||
        !read_cell_arg(a, "dx", dx, error) || !read_cell_arg(a, "dy", dy, error))
        return CommandResult::fail(error);
    const int x0 = std::min(rx0, rx1), x1 = std::max(rx0, rx1);
    const int y0 = std::min(ry0, ry1), y1 = std::max(ry0, ry1);
    if (!check_rect_limit(x0, y0, x1, y1, kMaxCommandCells, "move region", error)) return CommandResult::fail(error);
    if (!check_cell_span(static_cast<std::int64_t>(x0) + dx, static_cast<std::int64_t>(y0) + dy, error) ||
        !check_cell_span(static_cast<std::int64_t>(x1) + dx, static_cast<std::int64_t>(y1) + dy, error))
        return CommandResult::fail(error);
    std::set<std::pair<int, int>> touched_chunks;
    for (int cy = floor_div16(y0); cy <= floor_div16(y1); ++cy)
        for (int cx = floor_div16(x0); cx <= floor_div16(x1); ++cx)
            touched_chunks.emplace(cx, cy);
    for (int cy = floor_div16(y0 + dy); cy <= floor_div16(y1 + dy); ++cy)
        for (int cx = floor_div16(x0 + dx); cx <= floor_div16(x1 + dx); ++cx)
            touched_chunks.emplace(cx, cy);
    LegacyLayerPlan legacy;
    if (!prepare_legacy_layer(s, layer_id, legacy, error)) return CommandResult::fail(error);
    ChunkMap map;
    if (!read_layer_chunks(*s.active()->doc, layer_id, map, error, &legacy, &touched_chunks)) return CommandResult::fail(error);

    const std::size_t w = static_cast<std::size_t>(static_cast<std::int64_t>(x1) - x0 + 1);
    const std::size_t h = static_cast<std::size_t>(static_cast<std::int64_t>(y1) - y0 + 1);
    std::vector<std::uint16_t> snap(w * h, 0);
    std::uint32_t moved = 0, changed = 0;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const std::uint16_t c = map.get(x, y);
            snap[static_cast<std::size_t>(y - y0) * w + static_cast<std::size_t>(x - x0)] = c;
            if (c != 0) ++moved;
            if (map.set(x, y, 0)) ++changed;
        }
    }
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const std::uint16_t c = snap[static_cast<std::size_t>(y - y0) * w + static_cast<std::size_t>(x - x0)];
            if (c != 0 && map.set(x + dx, y + dy, c)) ++changed;
        }
    }

    CommitStats cs;
    if (!commit_chunk_map(s, layer_id, map, true, cs, error, &legacy)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{
        {"layer", Value(layer_id.str())},
        {"moved", Value(static_cast<std::int64_t>(moved))},
        {"changed", Value(static_cast<std::int64_t>(changed))},
        {"chunks_created", Value(static_cast<std::int64_t>(cs.chunks_created))},
        {"chunks_touched", Value(static_cast<std::int64_t>(cs.chunks_touched))},
    }));
}

void tile_palette_asset_events(Session& s, std::span<const assets::ChangeEvent> events) {
    for (const assets::ChangeEvent& e : events) {
        if (!e.path.ends_with(kTileSetEnding) || !e.id.valid()) continue;
        tile_palette(s).queue_tileset_reload(e.id.value, e.path, e.type == assets::ChangeEvent::Removed);
    }
}

void tile_palette_tick(Session& s) {
    if (s.find_command_state("tile_palette") != nullptr) tile_palette(s).tick();
}

void tile_palette_project_closing(Session& s) {
    if (s.find_command_state("tile_palette") != nullptr) tile_palette(s).reset_project_state();
}

JAGE_EDITOR_SESSION_HOOK(.name = "tile-palette", .asset_events = &tile_palette_asset_events, .tick = &tile_palette_tick, .project_closing = &tile_palette_project_closing);

constexpr CommandParam kTileSetNew[] = {
    {"name", "string", "tileset name (writes assets/tilesets/<name>.tileset.json)", false},
    {"path", "string", "explicit path below assets/ ending in .tileset.json", false},
    {"from_sheet", "string", "sliced texture asset path to populate tiles from", false},
    {"tiles", "array", "explicit array of tile definitions {id, name, sprite, prefab, solid, shape, order}", false},
    {"columns", "number", "palette sheet columns (default 8, or inferred from from_sheet)", false},
    {"solid", "bool", "default solid flag for generated tiles (default true)", false},
    {"overwrite", "bool", "allow overwriting an existing tileset file", false},
};
constexpr CommandParam kTileLayerNew[] = {
    {"name", "string", "entity name for the new TileLayer2D", false},
    {"tileset", "string", "tileset asset id or assets/.../*.tileset.json path", false},
    {"parent", "string", "parent entity local id", false},
    {"origin", "array", "[x, y] lower left corner of cell (0, 0)", false},
    {"cell_size", "number", "world units per cell (default 1.0)", false},
    {"depth", "number", "render depth z (default 0.0)", false},
    {"sorting_layer", "number", "sorting layer index (default 0)", false},
    {"order", "number", "order within sorting layer", false},
};
constexpr CommandParam kTilePaint[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x", "number", "cell x coordinate", false},
    {"y", "number", "cell y coordinate", false},
    {"tile", "number", "tile id 0..8191", false},
    {"turn", "number", "dihedral turn 0..7 (default 0)", false},
    {"cells", "array", "list of [x, y] or [x, y, tile, turn] entries for a single-undo stroke", false},
    {"stamp", "object", "multi-tile stamp {width, height, cells}", false},
};
constexpr CommandParam kTileRect[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x0", "number", "first corner cell x", true},
    {"y0", "number", "first corner cell y", true},
    {"x1", "number", "opposite corner cell x", true},
    {"y1", "number", "opposite corner cell y", true},
    {"tile", "number", "tile id 0..8191", false},
    {"turn", "number", "dihedral turn 0..7 (default 0)", false},
    {"stamp", "object", "multi-tile stamp repeating across the rectangle", false},
};
constexpr CommandParam kTileLine[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x0", "number", "start cell x", true},
    {"y0", "number", "start cell y", true},
    {"x1", "number", "end cell x", true},
    {"y1", "number", "end cell y", true},
    {"tile", "number", "tile id 0..8191", false},
    {"turn", "number", "dihedral turn 0..7 (default 0)", false},
    {"stamp", "object", "multi-tile stamp placed along the line", false},
};
constexpr CommandParam kTileFill[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x", "number", "seed cell x", true},
    {"y", "number", "seed cell y", true},
    {"tile", "number", "tile id 0..8191", false},
    {"turn", "number", "dihedral turn 0..7 (default 0)", false},
    {"stamp", "object", "multi-tile stamp repeating across the filled region", false},
};
constexpr CommandParam kTileErase[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x", "number", "single cell x", false},
    {"y", "number", "single cell y", false},
    {"x0", "number", "rectangle first corner x", false},
    {"y0", "number", "rectangle first corner y", false},
    {"x1", "number", "rectangle opposite corner x", false},
    {"y1", "number", "rectangle opposite corner y", false},
    {"cells", "array", "list of [x, y] cells to clear in one undo step", false},
};
constexpr CommandParam kTilePick[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x", "number", "cell x", false},
    {"y", "number", "cell y", false},
    {"x0", "number", "stamp region first corner x", false},
    {"y0", "number", "stamp region first corner y", false},
    {"x1", "number", "stamp region opposite corner x", false},
    {"y1", "number", "stamp region opposite corner y", false},
    {"select", "bool", "load picked tile or stamp into Tile Palette brush (default true)", false},
};
constexpr CommandParam kTileMove[] = {
    {"layer", "string", "TileLayer2D local id or name (default active palette layer)", false},
    {"x0", "number", "source region first corner x", true},
    {"y0", "number", "source region first corner y", true},
    {"x1", "number", "source region opposite corner x", true},
    {"y1", "number", "source region opposite corner y", true},
    {"dx", "number", "horizontal cell offset", true},
    {"dy", "number", "vertical cell offset", true},
};

constexpr CommandParam kTileStampSave[] = {
    {"tileset", "string", "tileset asset id or assets/.../*.tileset.json path (default active palette tileset)", false},
    {"name", "string", "name for the saved stamp", false},
    {"tile", "number", "single tile id 1..8191 to save as a 1x1 stamp (default current palette stamp)", false},
    {"turn", "number", "orientation 0..7 when saving a single tile (default 0)", false},
    {"stamp", "object", "multi-tile stamp {width, height, cells} (default current palette stamp)", false},
};

JAGE_EDITOR_COMMAND("tile.set.new", "New Tile Set", "Tile Palette", "", "creates a .tileset.json asset from a sliced sprite sheet or explicit tile list in one undo step", kTileSetNew, &cmd_tile_set_new, true, false, false, None);
JAGE_EDITOR_COMMAND("tile.stamp.save", "Save Tile Stamp", "Tile Palette", "", "appends a tile or multi-tile stamp to a .tileset.json asset from its current on-disk state in one undo step", kTileStampSave, &cmd_tile_stamp_save, true, false, false, None);
JAGE_EDITOR_COMMAND("tile.layer.new", "New Tile Layer", "Tile Palette", "", "creates a TileLayer2D entity in the active scene in one undo step", kTileLayerNew, &cmd_tile_layer_new, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.paint", "Paint Tiles", "Tile Palette", "", "paints one or more cells on a TileLayer2D in one undo step, creating needed chunks", kTilePaint, &cmd_tile_paint, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.rect", "Fill Tile Rectangle", "Tile Palette", "", "fills a rectangle of cells on a TileLayer2D with a tile or repeating stamp in one undo step", kTileRect, &cmd_tile_rect, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.line", "Draw Tile Line", "Tile Palette", "", "draws a straight line of cells on a TileLayer2D in one undo step", kTileLine, &cmd_tile_line, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.fill", "Flood Fill Tiles", "Tile Palette", "", "flood fills connected matching cells inside the layer's used area in one undo step", kTileFill, &cmd_tile_fill, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.erase", "Erase Tiles", "Tile Palette", "", "clears cells on a TileLayer2D in one undo step and removes empty chunks", kTileErase, &cmd_tile_erase, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.pick", "Pick Tile", "Tile Palette", "", "reads the tile id and turn (or rectangular stamp) at cell coordinates on a TileLayer2D", kTilePick, &cmd_tile_pick, false, true, false, None);
JAGE_EDITOR_COMMAND("tile.move", "Move Tiles", "Tile Palette", "", "moves a rectangular region of cells on a TileLayer2D by (dx, dy) in one undo step", kTileMove, &cmd_tile_move, false, true, false, None);

}  // namespace

TilePalette& tile_palette(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("tile_palette");
    if (slot == nullptr) slot = std::make_unique<TilePalette>(s);
    return static_cast<TilePalette&>(*slot);
}

const TilePalette* find_tile_palette(const Session& s) noexcept {
    return static_cast<const TilePalette*>(s.find_command_state("tile_palette"));
}

void link_tile_palette_commands() noexcept {}

}  // namespace jage::editor
