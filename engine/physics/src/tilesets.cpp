// Tile set documents (*.tileset.json), 16-row block codec and bound tileset table.
#include "jage/physics/tiles.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "jage/core/file_format.hpp"
#include "jage/core/json.hpp"

static_assert(jage::core::format_version("jage-tileset") == jage::physics::kTileSetVersion,
              "core/file_format.hpp names the tileset version this file reads and writes");

namespace jage::physics {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::uint64_t kFnvSeed = 14695981039346656037ull;
void fnv_mix(std::uint64_t& h, std::uint64_t v) noexcept { h = (h ^ v) * 1099511628211ull; }
void fnv_str(std::uint64_t& h, std::string_view s) noexcept {
    fnv_mix(h, static_cast<std::uint64_t>(s.size()));
    for (const char c : s) fnv_mix(h, static_cast<std::uint8_t>(c));
}

std::string hex_id(std::uint64_t id) {
    if (id == 0) return {};
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

bool parse_hex_id(std::string_view text, std::uint64_t& out) noexcept {
    out = 0;
    if (text.empty()) return true;
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    for (const char c : text) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        v = (v << 4) | static_cast<std::uint64_t>(d);
    }
    out = v;
    return true;
}

std::uint64_t compute_tileset_hash(const TileSetData& ts) noexcept {
    std::uint64_t h = kFnvSeed;
    fnv_mix(h, ts.columns);
    for (const TileDef& t : ts.tiles) {
        fnv_mix(h, t.id);
        fnv_mix(h, t.sprite);
        fnv_mix(h, t.prefab);
        fnv_str(h, t.prefab_path);
        fnv_mix(h, std::uint64_t{t.solid ? 1u : 0u});
        fnv_mix(h, static_cast<std::uint64_t>(t.shape.kind));
        if (t.shape.kind == TileShapeKind::Box) {
            for (const float v : t.shape.rect) fnv_mix(h, std::uint64_t{std::bit_cast<std::uint32_t>(v)});
        } else if (t.shape.kind == TileShapeKind::Polygon) {
            fnv_mix(h, t.shape.point_count);
            for (std::uint8_t i = 0; i < t.shape.point_count; ++i) {
                fnv_mix(h, std::uint64_t{std::bit_cast<std::uint32_t>(t.shape.points[i].x)});
                fnv_mix(h, std::uint64_t{std::bit_cast<std::uint32_t>(t.shape.points[i].y)});
            }
        }
    }
    return h;
}

struct BoundState {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<const TileSetData>> map;
    std::function<bool(std::uint64_t)> binder;
};
BoundState& bound_state() { static auto* s = new BoundState(); return *s; }
std::atomic<std::uint64_t> g_tileset_rev{1};

}  // namespace

std::string encode_tile_row(std::span<const std::uint16_t, kTileSide> row) {
    std::string out;
    out.reserve(64);
    for (int i = 0; i < kTileSide; ++i) {
        if (i > 0) out += ' ';
        const std::uint16_t cell = row[static_cast<std::size_t>(i)];
        const std::uint16_t id = tile_cell_id(cell);
        if (id == 0) {
            out += '.';
            continue;
        }
        char buf[16];
        const std::uint8_t turn = tile_cell_turn(cell);
        if (turn == 0) std::snprintf(buf, sizeof buf, "%u", static_cast<unsigned>(id));
        else std::snprintf(buf, sizeof buf, "%u:%u", static_cast<unsigned>(id), static_cast<unsigned>(turn));
        out += buf;
    }
    return out;
}

bool decode_tile_row(std::string_view text, std::span<std::uint16_t, kTileSide> out, std::string& error) {
    std::size_t pos = 0;
    for (int i = 0; i < kTileSide; ++i) {
        while (pos < text.size() && text[pos] == ' ') ++pos;
        if (pos >= text.size()) { error = "tile row needs 16 entries"; return false; }
        const std::size_t start = pos;
        while (pos < text.size() && text[pos] != ' ') ++pos;
        const std::string_view tok = text.substr(start, pos - start);
        if (tok == ".") {
            out[static_cast<std::size_t>(i)] = 0;
            continue;
        }
        const std::size_t colon = tok.find(':');
        const std::string_view id_part = colon == std::string_view::npos ? tok : tok.substr(0, colon);
        unsigned id = 0, turn = 0;
        const auto r1 = std::from_chars(id_part.data(), id_part.data() + id_part.size(), id);
        if (r1.ec != std::errc() || r1.ptr != id_part.data() + id_part.size() || id > kMaxTileId) {
            error = "invalid tile id in row";
            return false;
        }
        if (colon != std::string_view::npos) {
            const std::string_view t_part = tok.substr(colon + 1);
            const auto r2 = std::from_chars(t_part.data(), t_part.data() + t_part.size(), turn);
            if (r2.ec != std::errc() || r2.ptr != t_part.data() + t_part.size() || turn > 7u) {
                error = "invalid tile turn in row";
                return false;
            }
        }
        out[static_cast<std::size_t>(i)] = pack_tile_cell(static_cast<std::uint16_t>(id), static_cast<std::uint8_t>(turn));
    }
    while (pos < text.size() && text[pos] == ' ') ++pos;
    if (pos != text.size()) { error = "tile row has more than 16 entries"; return false; }
    return true;
}

bool decode_tile_rows(std::span<const schema::StringId> rows, TileBlockCells& out, std::string& error) {
    if (rows.size() != static_cast<std::size_t>(kTileSide)) { error = "tile chunk rows needs 16 lines"; return false; }
    for (int y = 0; y < kTileSide; ++y) {
        const std::string_view line = schema::intern_text(rows[static_cast<std::size_t>(y)]);
        if (!decode_tile_row(line, std::span<std::uint16_t, kTileSide>(out.data() + static_cast<std::size_t>(y * kTileSide), kTileSide), error)) return false;
    }
    return true;
}

bool parse_tile_shape(std::string_view preset, TileShape& out) noexcept {
    out = TileShape{};
    if (preset.empty() || preset == "full") {
        out.kind = TileShapeKind::Full;
        out.preset = "full";
        return true;
    }
    if (preset == "none") {
        out.kind = TileShapeKind::None;
        out.preset = "none";
        return true;
    }
    if (preset == "half_bottom") {
        out.kind = TileShapeKind::Box;
        out.preset = "half_bottom";
        out.rect[0] = -0.5f; out.rect[1] = -0.5f; out.rect[2] = 0.5f; out.rect[3] = 0.0f;
        return true;
    }
    if (preset == "half_top") {
        out.kind = TileShapeKind::Box;
        out.preset = "half_top";
        out.rect[0] = -0.5f; out.rect[1] = 0.0f; out.rect[2] = 0.5f; out.rect[3] = 0.5f;
        return true;
    }
    if (preset == "half_left") {
        out.kind = TileShapeKind::Box;
        out.preset = "half_left";
        out.rect[0] = -0.5f; out.rect[1] = -0.5f; out.rect[2] = 0.0f; out.rect[3] = 0.5f;
        return true;
    }
    if (preset == "half_right") {
        out.kind = TileShapeKind::Box;
        out.preset = "half_right";
        out.rect[0] = 0.0f; out.rect[1] = -0.5f; out.rect[2] = 0.5f; out.rect[3] = 0.5f;
        return true;
    }
    if (preset == "quarter_bl") {
        out.kind = TileShapeKind::Box;
        out.preset = "quarter_bl";
        out.rect[0] = -0.5f; out.rect[1] = -0.5f; out.rect[2] = 0.0f; out.rect[3] = 0.0f;
        return true;
    }
    if (preset == "slope_bl") {
        out.kind = TileShapeKind::Polygon;
        out.preset = "slope_bl";
        out.points[0] = {-0.5f, -0.5f};
        out.points[1] = {0.5f, -0.5f};
        out.points[2] = {-0.5f, 0.5f};
        out.point_count = 3;
        return true;
    }
    if (preset == "slope_br") {
        out.kind = TileShapeKind::Polygon;
        out.preset = "slope_br";
        out.points[0] = {-0.5f, -0.5f};
        out.points[1] = {0.5f, -0.5f};
        out.points[2] = {0.5f, 0.5f};
        out.point_count = 3;
        return true;
    }
    return false;
}

const TileDef* TileSetData::find(std::uint16_t id) const noexcept {
    if (id == 0) return nullptr;
    const auto it = std::lower_bound(tiles.begin(), tiles.end(), id, [](const TileDef& a, std::uint16_t v) { return a.id < v; });
    return it != tiles.end() && it->id == id ? &*it : nullptr;
}

bool parse_tileset(std::string_view text, TileSetData& out, std::string& error) {
    out = TileSetData{};
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = "invalid tileset JSON: " + pe.message; return false; }
    if (core::newer_format(doc, kTileSetFormat, error)) return false;
    if (doc.type() != Type::Object) { error = "tileset root must be an object"; return false; }
    const Value* fmt = doc.find("format");
    if (fmt == nullptr || fmt->type() != Type::String || fmt->as_string() != kTileSetFormat) {
        error = std::string("format is not ") + kTileSetFormat;
        return false;
    }
    const Value* ver = doc.find("version");
    if (ver == nullptr || !ver->is_number() || ver->as_int() != kTileSetVersion) {
        error = "unsupported tileset version";
        return false;
    }
    if (const Value* n = doc.find("name"); n != nullptr && n->type() == Type::String) out.name = n->as_string();
    if (const Value* cols = doc.find("columns"); cols != nullptr && cols->is_number() && cols->as_int() >= 1 && cols->as_int() <= 256)
        out.columns = static_cast<std::uint32_t>(cols->as_int());

    if (const Value* tiles_v = doc.find("tiles"); tiles_v != nullptr) {
        if (tiles_v->type() != Type::Array) { error = "tiles must be an array"; return false; }
        out.tiles.reserve(tiles_v->as_array().size());
        for (const Value& tv : tiles_v->as_array()) {
            if (tv.type() != Type::Object) { error = "tile entry must be an object"; return false; }
            const Value* idv = tv.find("id");
            if (idv == nullptr || !idv->is_number() || idv->as_int() < 1 || idv->as_int() > kMaxTileId) {
                error = "tile id must be between 1 and 8191";
                return false;
            }
            TileDef d;
            d.id = static_cast<std::uint16_t>(idv->as_int());
            if (const Value* nv = tv.find("name"); nv != nullptr && nv->type() == Type::String) d.name = nv->as_string();
            if (const Value* sv = tv.find("sprite"); sv != nullptr && sv->type() == Type::String) {
                if (!parse_hex_id(sv->as_string(), d.sprite)) { error = "invalid sprite id on tile " + std::to_string(d.id); return false; }
            }
            if (const Value* pv = tv.find("prefab"); pv != nullptr && pv->type() == Type::String && !pv->as_string().empty()) {
                std::uint64_t pid = 0;
                if (parse_hex_id(pv->as_string(), pid)) d.prefab = pid;
                else d.prefab_path = pv->as_string();
            }
            if (const Value* sol = tv.find("solid"); sol != nullptr && sol->type() == Type::Bool) d.solid = sol->as_bool();
            if (const Value* ord = tv.find("order"); ord != nullptr && ord->is_number()) d.order = static_cast<std::int32_t>(ord->as_int());
            else d.order = static_cast<std::int32_t>(out.tiles.size());

            if (const Value* sh = tv.find("shape"); sh != nullptr) {
                if (sh->type() == Type::String) {
                    if (!parse_tile_shape(sh->as_string(), d.shape)) { error = "unknown tile shape " + sh->as_string(); return false; }
                } else if (sh->type() == Type::Object) {
                    if (const Value* rv = sh->find("rect"); rv != nullptr && rv->type() == Type::Array && rv->as_array().size() == 4) {
                        d.shape.kind = TileShapeKind::Box;
                        for (int k = 0; k < 4; ++k) {
                            if (!rv->as_array()[static_cast<std::size_t>(k)].is_number()) { error = "shape rect needs 4 numbers"; return false; }
                            d.shape.rect[k] = std::clamp(static_cast<float>(rv->as_array()[static_cast<std::size_t>(k)].as_double()), -0.5f, 0.5f);
                        }
                        if (!(d.shape.rect[2] > d.shape.rect[0] + 1e-4f && d.shape.rect[3] > d.shape.rect[1] + 1e-4f)) { error = "invalid shape rect extents"; return false; }
                    } else if (const Value* ptv = sh->find("points"); ptv != nullptr && ptv->type() == Type::Array && ptv->as_array().size() >= 3 && ptv->as_array().size() <= 8) {
                        d.shape.kind = TileShapeKind::Polygon;
                        d.shape.point_count = static_cast<std::uint8_t>(ptv->as_array().size());
                        for (std::size_t k = 0; k < ptv->as_array().size(); ++k) {
                            const Value& pt = ptv->as_array()[k];
                            if (pt.type() != Type::Array || pt.as_array().size() != 2 || !pt.as_array()[0].is_number() || !pt.as_array()[1].is_number()) {
                                error = "shape polygon point needs [x, y]";
                                return false;
                            }
                            d.shape.points[k] = {
                                std::clamp(static_cast<float>(pt.as_array()[0].as_double()), -0.5f, 0.5f),
                                std::clamp(static_cast<float>(pt.as_array()[1].as_double()), -0.5f, 0.5f),
                            };
                        }
                    } else {
                        error = "shape object needs rect or points";
                        return false;
                    }
                }
            }
            out.tiles.push_back(std::move(d));
        }
        std::sort(out.tiles.begin(), out.tiles.end(), [](const TileDef& a, const TileDef& b) { return a.id < b.id; });
        for (std::size_t i = 1; i < out.tiles.size(); ++i) {
            if (out.tiles[i].id == out.tiles[i - 1].id) { error = "duplicate tile id " + std::to_string(out.tiles[i].id); return false; }
        }
    }

    if (const Value* st_v = doc.find("stamps"); st_v != nullptr) {
        if (st_v->type() != Type::Array) { error = "stamps must be an array"; return false; }
        for (std::size_t si = 0; si < st_v->as_array().size(); ++si) {
            const Value& sv = st_v->as_array()[si];
            const std::string at = "stamps[" + std::to_string(si) + "]";
            if (sv.type() != Type::Object) { error = at + " must be an object"; return false; }
            TileStamp st;
            if (const Value* nv = sv.find("name"); nv != nullptr) {
                if (nv->type() != Type::String) { error = at + ".name must be a string"; return false; }
                st.name = nv->as_string();
            }
            const Value* wv = sv.find("width"), *hv = sv.find("height"), *cv = sv.find("cells");
            if (!wv || !hv || !cv || !wv->is_number() || !hv->is_number() || cv->type() != Type::Array) {
                error = at + " needs width, height and cells";
                return false;
            }
            if (wv->as_int() < 1 || wv->as_int() > 64 || hv->as_int() < 1 || hv->as_int() > 64) {
                error = at + " width and height must be 1..64";
                return false;
            }
            st.width = static_cast<std::uint32_t>(wv->as_int());
            st.height = static_cast<std::uint32_t>(hv->as_int());
            if (cv->as_array().size() != static_cast<std::size_t>(st.width) * st.height) {
                error = at + ".cells count does not match width * height";
                return false;
            }
            st.cells.resize(cv->as_array().size(), 0);
            for (std::size_t i = 0; i < cv->as_array().size(); ++i) {
                const Value& ce = cv->as_array()[i];
                if (ce.type() == Type::Array && !ce.as_array().empty() && ce.as_array()[0].is_number()) {
                    const std::int64_t raw_id = ce.as_array()[0].as_int();
                    if (raw_id < 0 || raw_id > kMaxTileId) { error = at + ".cells[" + std::to_string(i) + "] id out of range"; return false; }
                    std::uint8_t turn = 0;
                    if (ce.as_array().size() >= 2) {
                        if (!ce.as_array()[1].is_number() || ce.as_array()[1].as_int() < 0 || ce.as_array()[1].as_int() > 7) {
                            error = at + ".cells[" + std::to_string(i) + "] turn must be 0..7";
                            return false;
                        }
                        turn = static_cast<std::uint8_t>(ce.as_array()[1].as_int());
                    }
                    st.cells[i] = pack_tile_cell(static_cast<std::uint16_t>(raw_id), turn);
                } else if (ce.type() == Type::Object) {
                    const Value* idv = ce.find("id"), *tv = ce.find("turn");
                    if (idv == nullptr || !idv->is_number() || idv->as_int() < 0 || idv->as_int() > kMaxTileId) {
                        error = at + ".cells[" + std::to_string(i) + "] id out of range";
                        return false;
                    }
                    std::uint8_t turn = 0;
                    if (tv != nullptr) {
                        if (!tv->is_number() || tv->as_int() < 0 || tv->as_int() > 7) {
                            error = at + ".cells[" + std::to_string(i) + "] turn must be 0..7";
                            return false;
                        }
                        turn = static_cast<std::uint8_t>(tv->as_int());
                    }
                    st.cells[i] = pack_tile_cell(static_cast<std::uint16_t>(idv->as_int()), turn);
                } else {
                    error = at + ".cells[" + std::to_string(i) + "] must be [id, turn] or {id, turn}";
                    return false;
                }
            }
            out.stamps.push_back(std::move(st));
        }
    }

    out.content_hash = compute_tileset_hash(out);
    return true;
}

std::string write_tileset_json(const TileSetData& data) {
    Object root;
    root.emplace_back("format", Value(std::string(kTileSetFormat)));
    root.emplace_back("version", Value(kTileSetVersion));
    root.emplace_back("name", Value(data.name));
    root.emplace_back("columns", Value(static_cast<std::int64_t>(std::clamp<std::uint32_t>(data.columns, 1u, 256u))));

    std::vector<const TileDef*> ordered;
    ordered.reserve(data.tiles.size());
    for (const TileDef& t : data.tiles) ordered.push_back(&t);
    std::sort(ordered.begin(), ordered.end(), [](const TileDef* a, const TileDef* b) {
        return a->order != b->order ? a->order < b->order : a->id < b->id;
    });

    Array tiles_arr;
    tiles_arr.reserve(ordered.size());
    for (const TileDef* t : ordered) {
        Object o;
        o.emplace_back("id", Value(static_cast<std::int64_t>(t->id)));
        o.emplace_back("name", Value(t->name));
        o.emplace_back("sprite", Value(hex_id(t->sprite)));
        if (t->prefab != 0) o.emplace_back("prefab", Value(hex_id(t->prefab)));
        else if (!t->prefab_path.empty()) o.emplace_back("prefab", Value(t->prefab_path));
        else o.emplace_back("prefab", Value(std::string()));
        o.emplace_back("solid", Value(t->solid));
        if (!t->shape.preset.empty()) {
            o.emplace_back("shape", Value(t->shape.preset));
        } else if (t->shape.kind == TileShapeKind::Full) {
            o.emplace_back("shape", Value(std::string("full")));
        } else if (t->shape.kind == TileShapeKind::None) {
            o.emplace_back("shape", Value(std::string("none")));
        } else if (t->shape.kind == TileShapeKind::Box) {
            Array r;
            for (const float v : t->shape.rect) r.emplace_back(static_cast<double>(v));
            o.emplace_back("shape", Value(Object{{"rect", Value(std::move(r))}}));
        } else if (t->shape.kind == TileShapeKind::Polygon) {
            Array pts;
            for (std::uint8_t i = 0; i < t->shape.point_count; ++i)
                pts.emplace_back(Array{Value(static_cast<double>(t->shape.points[i].x)), Value(static_cast<double>(t->shape.points[i].y))});
            o.emplace_back("shape", Value(Object{{"points", Value(std::move(pts))}}));
        }
        o.emplace_back("order", Value(static_cast<std::int64_t>(t->order)));
        tiles_arr.emplace_back(std::move(o));
    }
    root.emplace_back("tiles", Value(std::move(tiles_arr)));

    if (!data.stamps.empty()) {
        Array stamps_arr;
        for (const TileStamp& st : data.stamps) {
            Array cells_arr;
            for (const std::uint16_t c : st.cells) {
                cells_arr.emplace_back(Array{Value(static_cast<std::int64_t>(tile_cell_id(c))), Value(static_cast<std::int64_t>(tile_cell_turn(c)))});
            }
            stamps_arr.emplace_back(Object{
                {"name", Value(st.name)},
                {"width", Value(static_cast<std::int64_t>(st.width))},
                {"height", Value(static_cast<std::int64_t>(st.height))},
                {"cells", Value(std::move(cells_arr))},
            });
        }
        root.emplace_back("stamps", Value(std::move(stamps_arr)));
    }

    return core::json::write(Value(std::move(root)));
}

void bind_tileset(std::uint64_t asset_id, std::shared_ptr<const TileSetData> data) {
    if (asset_id == 0 || !data) return;
    BoundState& s = bound_state();
    const std::lock_guard lock(s.mutex);
    s.map[asset_id] = std::move(data);
    g_tileset_rev.fetch_add(1, std::memory_order_release);
}

void unbind_tileset(std::uint64_t asset_id) {
    if (asset_id == 0) return;
    BoundState& s = bound_state();
    const std::lock_guard lock(s.mutex);
    if (s.map.erase(asset_id) != 0) g_tileset_rev.fetch_add(1, std::memory_order_release);
}

void clear_bound_tilesets() {
    BoundState& s = bound_state();
    const std::lock_guard lock(s.mutex);
    if (!s.map.empty()) {
        s.map.clear();
        g_tileset_rev.fetch_add(1, std::memory_order_release);
    }
}

void set_tileset_binder(std::function<bool(std::uint64_t asset_id)> binder) {
    BoundState& s = bound_state();
    const std::lock_guard lock(s.mutex);
    s.binder = std::move(binder);
}

bool tileset_bound(std::uint64_t asset_id) {
    if (asset_id == 0) return false;
    BoundState& s = bound_state();
    const std::lock_guard lock(s.mutex);
    return s.map.contains(asset_id);
}

std::shared_ptr<const TileSetData> tileset_data(std::uint64_t asset_id) {
    if (asset_id == 0) return nullptr;
    std::function<bool(std::uint64_t)> binder;
    {
        BoundState& s = bound_state();
        const std::lock_guard lock(s.mutex);
        if (const auto it = s.map.find(asset_id); it != s.map.end()) return it->second;
        binder = s.binder;
    }
    if (binder && binder(asset_id)) {
        BoundState& s = bound_state();
        const std::lock_guard lock(s.mutex);
        if (const auto it = s.map.find(asset_id); it != s.map.end()) return it->second;
    }
    return nullptr;
}

std::uint64_t tileset_revision() noexcept {
    return g_tileset_rev.load(std::memory_order_acquire);
}

}  // namespace jage::physics
