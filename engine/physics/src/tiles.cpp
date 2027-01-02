#include "jage/physics/tiles.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/plane.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

using TileLayer2D = jage::physics::TileLayer2D;
using TileChunk2D = jage::physics::TileChunk2D;
using TileRule2D = jage::physics::TileRule2D;
using TileFocus2D = jage::physics::TileFocus2D;
using TileResident2D = jage::physics::TileResident2D;

JAGE_COMPONENT_IMPL(TileLayer2D, 2) {
    b.both_sides();
    JAGE_FIELD(focus).doc("follow this entity's world position; empty and without a TileFocus2D uses center");
    JAGE_FIELD(tileset).doc("legacy entity holding shared TileRule2D children; empty uses this entity");
    JAGE_FIELD(tile_set).doc("tile set file (*.tileset.json); empty uses TileRule2D children on tileset or this entity");
    JAGE_FIELD(origin).doc("lower left corner of cell zero, in the scene's authored frame");
    JAGE_FIELD(center).doc("position to stream around without a focus, in the scene's authored frame");
    JAGE_FIELD(cell_size).min(0.001).doc("world units per square cell");
    JAGE_FIELD(depth).doc("render depth");
    JAGE_FIELD(radius).range(0, 8).doc("resident chunks on either side of each focus");
    JAGE_FIELD(sorting_layer).choices("sorting_layers");
    JAGE_FIELD(order).doc("sprite order within the sorting layer");
}
JAGE_MIGRATION(TileLayer2D, 1)(jage::core::json::Value&) {}
JAGE_COMPONENT_IMPL(TileChunk2D, 2) {
    b.both_sides();
    JAGE_FIELD(x).doc("horizontal chunk index");
    JAGE_FIELD(y).doc("vertical chunk index");
    JAGE_FIELD(cells).doc("legacy 16x16 symbol string from bottom left, dot means empty");
    JAGE_FIELD(rows).doc("16 lines of 16 space-separated tile entries (dot empty, id or id:turn), bottom to top");
}
JAGE_MIGRATION(TileChunk2D, 1)(jage::core::json::Value&) {}
JAGE_COMPONENT_IMPL(TileRule2D, 2) {
    b.both_sides();
    JAGE_FIELD(symbol).doc("one printable ASCII character other than dot");
    JAGE_FIELD(mask).range(0, 256).doc("matching neighbours clockwise from north, 256 is the default");
    JAGE_FIELD(sprite).doc("sprite drawn at the cell center");
    JAGE_FIELD(prefab).doc("template subtree to clone in this cell");
    JAGE_FIELD(solid).doc("merge this cell into the chunk's static XY body");
    JAGE_FIELD(turn).range(0, 7).doc("dihedral turn 0..7 (bits 0..1 CCW 90-deg steps, bit 2 horizontal mirror)");
}
JAGE_MIGRATION(TileRule2D, 1)(jage::core::json::Value&) {}
JAGE_COMPONENT_IMPL(TileFocus2D, 1) {
    b.both_sides();
    b.doc("tile layers stream around this entity too: one per player of a host (manual 26, Streaming a tile layer)");
    JAGE_FIELD(layer).doc("the tile layer that streams around this entity, empty: every tile layer");
}
JAGE_COMPONENT_IMPL(TileResident2D, 1) {
    b.engine_owned();
    b.both_sides();
    JAGE_FIELD(layer);
    JAGE_FIELD(x);
    JAGE_FIELD(y);
    JAGE_FIELD(signature);
}
JAGE_SYSTEM("tiles.stream", "physics") {
    s.group(jage::schema::SystemGroup::Simulation).order(-100000)
        .reads<TileLayer2D, TileChunk2D, TileRule2D, TileFocus2D, jage::ecs::Children, jage::scene::SceneOrigin>()
        .writes<TileResident2D, jage::scene::Transform, jage::physics::Collider>()
        .doc("streams tile chunks, prefab instances and merged XY colliders around each focus; a client adds the chunks' sprites");
}

namespace jage::physics {
std::uint8_t tile_mask(const char (&cells)[9]) noexcept {
    constexpr int offsets[] = {7, 8, 5, 2, 1, 0, 3, 6};
    std::uint8_t mask = 0;
    for (unsigned i = 0; i < 8; ++i) if (cells[offsets[i]] == cells[4]) mask |= static_cast<std::uint8_t>(1u << i);
    return mask;
}

namespace {
using scene::Transform;
using Coord = std::pair<int, int>;
using Key = std::tuple<std::uint64_t, int, int>;
using Rules = std::map<std::pair<char, unsigned>, TileRule2D>;
constexpr int side = kTileSide;
struct Page {
    Coord at{};
    schema::StringId cells{};
    std::array<schema::StringId, side> rows{};
    std::uint8_t row_count = 0;
    std::uint64_t row_hash = 0;
    [[nodiscard]] bool empty() const noexcept { return row_count == 0 && cells.empty(); }
    [[nodiscard]] std::uint64_t id_hash() const noexcept { return row_count > 0 ? row_hash : cells.hash; }
};
constexpr int kFarthest = 1000000;  // chunks from the origin on either axis
constexpr std::uint64_t seed = 14695981039346656037ull;
std::atomic<TileDresser> g_dresser{nullptr};
std::atomic<TileDrawn> g_drawn{nullptr};

void mix(std::uint64_t& hash, std::uint64_t v) { hash = (hash ^ v) * 1099511628211ull; }
void mix(std::uint64_t& hash, std::initializer_list<float> values) { for (const float v : values) mix(hash, std::uint64_t{std::bit_cast<std::uint32_t>(v)}); }
double wide(float v) noexcept { return static_cast<double>(v); }
schema::Vec3 narrow(const core::Vec3d& v) noexcept { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
bool same(const core::Vec3d& a, const core::Vec3d& b) noexcept { return std::memcmp(&a, &b, sizeof a) == 0; }

struct Plan {
    std::uint64_t signature = seed;
    std::array<TileRule2D, side * side> tiles{};
    std::array<TileShape, side * side> shapes{};
    std::array<std::shared_ptr<const scene::Document>, side * side> prefab_docs{};
    bool has_custom_shapes = false;
};

// The rigid maps between the frame layers are authored in and the scene's frame of now (manual 18, "The authored frame").
struct Frame {
    core::Vec3d ecef{}, authored_ecef{};
    scene::WorldSpace space = scene::WorldSpace::Geodetic;
    scene::OriginMap to_now{}, to_authored{};
    bool moved = false;
    std::string issue;
};

struct Focus {
    std::uint64_t layer = 0, entity = 0;
    schema::Vec3 at{};
};

struct Row {
    Coord at{};
    std::uint64_t inputs = 0, signature = 0;  // what it was planned from, what it came to
    ecs::Entity root{};
    bool kept = false;
    std::string bad;   // why its page does not read: what stands there stays
    std::string warn;  // per-cell warning (unknown tile id or missing prefab): rest of chunk still spawns
};

// What a copy of a prefab template is made of, 0 when it is none or not whole, and its root's place in the authored frame.
struct Copy {
    std::uint64_t content = 0;
    schema::Vec3 position{};
    schema::Quat rotation{};
};

struct Layer {
    TileLayer2D value{};                 // what the rows were made with
    std::uint64_t content = 0, pass = 0, rule_hash = 0;
    bool reread = false;                 // read since the rows were made
    bool bare = false;                   // nobody draws its world: no sprites
    bool has_view_box = false;           // rows were planned for view_box (Edit Mode)
    std::array<int, 4> view_box{0, 0, -1, -1};  // min_x, min_y, max_x, max_y chunk coords
    std::vector<Coord> want_view_coords; // visible non-empty pages sorted nearest to view center first
    std::shared_ptr<const TileSetData> tileset_doc;
    std::shared_ptr<const Layer> snapshot;  // immutable copy shared by background view planning jobs
    Rules rules;
    std::vector<Page> pages;             // in coordinate order, each coordinate once
    std::map<std::uint64_t, Copy> copies;  // of the templates its rules name
    std::map<std::uint64_t, std::uint64_t> prefab_sprites;  // preview sprite ids for prefab rules in view mode
    std::vector<Coord> blocks;           // where its focuses stood when the rows were made
    std::vector<Row> rows;               // the chunks around them, in coordinate order
    std::uint32_t sources = 0;
    std::string unread, unstood;         // why its rules or all of its focuses do not read: its chunks stay as they are
    std::string left_out, lost_focus;    // a page and a focus it streams on without
    [[nodiscard]] Row* find(Coord at) {
        const auto it = std::lower_bound(rows.begin(), rows.end(), at, [](const Row& r, Coord c) { return r.at < c; });
        return it != rows.end() && it->at == at ? &*it : nullptr;
    }
    [[nodiscard]] const Page* find_page(Coord at) const {
        const auto it = std::lower_bound(pages.begin(), pages.end(), at, [](const Page& p, Coord c) { return p.at < c; });
        return it != pages.end() && it->at == at ? &*it : nullptr;
    }
    [[nodiscard]] schema::StringId page(Coord at) const {
        const Page* p = find_page(at);
        return p != nullptr && p->row_count == 0 ? p->cells : schema::StringId{};
    }
    [[nodiscard]] bool stands() const { return !unread.empty() || !unstood.empty(); }  // nothing of it comes or goes
    [[nodiscard]] const std::string& issue() const {
        for (const std::string* why : {&unread, &unstood, &left_out}) if (!why->empty()) return *why;
        for (const Row& r : rows) if (!r.bad.empty()) return r.bad;
        for (const Row& r : rows) if (!r.warn.empty()) return r.warn;
        return lost_focus;
    }
};

std::string named(Coord at) { return "tile chunk " + std::to_string(at.first) + ", " + std::to_string(at.second); }

// Marked whole: a clone's part without the marker would keep the template's disabled state.
bool is_template(const ecs::World& world, std::uint64_t id) {
    const auto e = ecs::Entity::from_id(id);
    const auto marked = [&](const auto& self, ecs::Entity part) -> bool {
        if (!world.alive(part) || !world.has<scene::PrefabTemplate>(part)) return false;
        const auto parts = ecs::children_of(world, part);
        return std::all_of(parts.begin(), parts.end(), [&](schema::EntityRef c) { return self(self, ecs::Entity::from_id(c.id)); });
    };
    return marked(marked, e) && world.has<Transform>(e);
}

// A column whose values make a copy what it is: not the tree above it, the composed matrix or the markers.
bool copied(ecs::TypeId type) noexcept { return type != ecs::type_id<ecs::Parent>() && type != ecs::type_id<scene::LocalToWorld>() && !ecs::is_prefab_component(type); }

void mix_place(std::uint64_t& hash, const Transform& t) { mix(hash, {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w}); }

// What a copy of the entity and its parts is made of; the root's place goes into `place`.
void read_values(const ecs::World& world, ecs::Entity e, std::uint64_t& hash, std::uint64_t* place) {
    const ecs::Archetype& archetype = *world.archetype_of(e);
    for (const ecs::Archetype::Column& c : archetype.columns()) {
        if (ecs::is_prefab_disabled_component(c.type)) mix(hash, c.type);
        if (c.schema == nullptr || !copied(c.type)) continue;
        mix(hash, c.type);
        mix(hash, std::uint64_t{world.component_enabled(e, c.type)});
        if (place != nullptr && c.type == ecs::type_id<Transform>()) {
            const Transform& t = *world.get_read<Transform>(e);
            mix_place(*place, t);
            mix(hash, {t.scale.x, t.scale.y, t.scale.z});
        } else {
            hash = ecs::value_hash(*c.schema, world.get_read(e, c.type), hash);
        }
    }
    for (const ecs::SharedValue& s : archetype.shared()) { mix(hash, s.type); mix(hash, s.value); }
    for (const schema::EntityRef part : ecs::children_of(world, e)) read_values(world, ecs::Entity::from_id(part.id), hash, nullptr);
}

// The prefab templates the rules name, each read once and again only after a write to a template.
class Templates {
public:
    explicit Templates(ecs::World& world) : world_(world), rows_(world, ecs::QueryDesc{{ecs::type_id<scene::PrefabTemplate>()}, {}, {}, {}, true}) {}

    // At the start of an update.
    void look() {
        read = 0;
        if (known_.empty()) return;
        const std::uint64_t now = written();
        if (now != seen_) ++pass_;
        seen_ = now;
    }

    const Copy& copy(std::uint64_t id) {
        if (known_.empty()) seen_ = written();
        Known& t = known_[id];
        if (t.pass == pass_) return t.copy;
        t.pass = pass_;
        ++read;
        const auto e = ecs::Entity::from_id(id);
        if (!is_template(world_, id)) { t.copy = {}; return t.copy; }
        std::uint64_t values = seed, place = seed;
        read_values(world_, e, values, &place);
        const bool stands = t.copy.content != 0 && t.place == place, same_values = t.values == values;
        t.values = values;
        t.place = place;
        if (stands && same_values) return t.copy;
        if (!stands) {
            const Transform& root = *world_.get_read<Transform>(e);
            // no move of the origin writes a template's root: its Transform is the authored offset
            t.copy.position = root.position;
            t.copy.rotation = root.rotation;
        }
        mix_place(values, Transform::from_position_rotation(t.copy.position, t.copy.rotation));
        t.copy.content = std::max(values, std::uint64_t{1});
        return t.copy;
    }

    std::uint32_t read = 0;  // since the last look

private:
    struct Known {
        std::uint64_t pass = 0, values = 0, place = 0;
        Copy copy;
    };

    // Moves with every write to a column a copy takes, and with every template row that comes or goes.
    std::uint64_t written() {
        std::uint64_t hash = seed;
        for (const ecs::ChunkView& chunk : rows_.chunks()) {
            mix(hash, chunk.chunk_serial());
            mix(hash, chunk.enabled_stamp());
            mix(hash, std::uint64_t{chunk.count});
            for (const ecs::Archetype::Column& c : chunk.archetype->columns()) if (copied(c.type)) mix(hash, chunk.write_stamp(c.type));
        }
        return hash;
    }

    ecs::World& world_;
    ecs::Query rows_;
    std::map<std::uint64_t, Known> known_;
    std::uint64_t seen_ = 0, pass_ = 1;
};

// Moves when a row of the query came, went, changed a column of `types` or its enable bit.
std::uint64_t stamps(ecs::Query& query, std::initializer_list<ecs::TypeId> types) {
    std::uint64_t hash = seed;
    for (const ecs::ChunkView& chunk : query.chunks()) {
        mix(hash, chunk.chunk_serial());
        mix(hash, chunk.enabled_stamp());
        mix(hash, std::uint64_t{chunk.count});
        for (const ecs::TypeId type : types) mix(hash, chunk.write_stamp(type));
    }
    return hash;
}

bool read_rules(ecs::World& world, ecs::Entity root, Templates& templates, Rules& rules, std::map<std::uint64_t, Copy>& copies, std::map<std::uint64_t, std::uint64_t>* prefab_sprites, TilePrefabSprite lookup_sprite, bool visual_only, std::string& error) {
    if (!world.alive(root)) { error = "missing tile set"; return false; }
    for (auto ref : ecs::children_of(world, root)) {
        const auto e = ecs::Entity::from_id(ref.id);
        const auto* rule = world.get_read<TileRule2D>(e);
        if (!rule || !world.enabled(e)) continue;
        const auto text = schema::intern_text(rule->symbol);
        if (text.size() != 1 || text.front() < '!' || text.front() > '~' || text.front() == '.' || rule->mask > 256) {
            error = "invalid tile symbol or neighbour mask"; return false;
        }
        if (rule->prefab.id) {
            const Copy& copy = copies[rule->prefab.id] = templates.copy(rule->prefab.id);
            if (!visual_only && copy.content == 0) { error = "scene tile needs a prefab template with a Transform, every entity of it marked PrefabTemplate"; return false; }
            if (visual_only && prefab_sprites != nullptr) {
                const ecs::Entity pe = ecs::Entity::from_id(rule->prefab.id);
                (*prefab_sprites)[rule->prefab.id] = (lookup_sprite != nullptr && world.alive(pe)) ? lookup_sprite(world, pe) : 0;
            }
        }
        if (!rules.emplace(std::pair{text.front(), rule->mask}, *rule).second) { error = "duplicate tile rule"; return false; }
    }
    return true;
}

struct Stand {
    std::vector<Coord> blocks;  // where the layer's focuses stand, sorted, each once
    std::string issue, lost;    // none of them reads; one of them does not
};

void find_blocks(const ecs::World& world, std::uint64_t id, const TileLayer2D& layer, const Frame& frame, const std::vector<Focus>& focuses, Stand& out) {
    out.blocks.clear();
    out.issue = frame.issue;
    out.lost.clear();
    if (!out.issue.empty()) return;
    const float span = layer.cell_size * side;
    if (!(layer.cell_size >= 0.001f) || !std::isfinite(span) || layer.radius > 8 || !std::isfinite(layer.depth) || !std::isfinite(layer.origin.x) || !std::isfinite(layer.origin.y)) {
        out.issue = "invalid tile grid";
        return;
    }
    const auto add = [&](float x, float y) {
        const float dx = x - layer.origin.x, dy = y - layer.origin.y;
        if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
        out.blocks.emplace_back(core::saturate_cast<int>(std::floor(dx / span)), core::saturate_cast<int>(std::floor(dy / span)));
        return true;
    };
    const auto stand = [&](std::uint64_t entity, schema::Vec3 at) {
        if (frame.moved) at = frame.to_authored.point(at);
        if (!add(at.x, at.y) && out.lost.empty()) out.lost = "the tile focus entity " + std::to_string(ecs::Entity::from_id(entity).index) + " has no finite position";
    };
    bool focused = false;
    for (const Focus& f : focuses) {
        if (f.layer != 0 && f.layer != id) continue;
        focused = true;
        stand(f.entity, f.at);
    }
    if (layer.focus.id) {
        const auto e = ecs::Entity::from_id(layer.focus.id);
        focused = true;
        if (world.alive(e)) { const auto m = scene::world_matrix(world, e); stand(layer.focus.id, {m.m[12], m.m[13], m.m[14]}); }
        else if (out.lost.empty()) out.lost = "missing tile focus";
    }
    if (!focused && !add(layer.center.x, layer.center.y)) out.lost = "the tile layer's center is not finite";
    if (out.blocks.empty()) { out.issue = std::move(out.lost); return; }
    std::sort(out.blocks.begin(), out.blocks.end());
    out.blocks.erase(std::unique(out.blocks.begin(), out.blocks.end()), out.blocks.end());
}

// The rules, tileset asset and pages of the layer; without the rules or tileset nothing reads, a page with no place is left out.
void read_layer(ecs::World& world, ecs::Entity root, schema::AssetRef<TileSetAssetTag> tileset_asset, schema::EntityRef rule_library, Templates& templates, Layer& out, bool visual_only = false, TilePrefabSprite lookup_sprite = nullptr) {
    out.reread = true;
    out.tileset_doc.reset();
    out.rules.clear();
    out.pages.clear();
    out.copies.clear();
    out.prefab_sprites.clear();
    out.sources = 0;
    for (std::string* s : {&out.unread, &out.left_out}) s->clear();
    if (tileset_asset.id != 0) {
        out.tileset_doc = tileset_data(tileset_asset.id);
        if (!out.tileset_doc) { out.unread = "missing tile set asset"; return; }
    }
    if (!read_rules(world, rule_library.id ? ecs::Entity::from_id(rule_library.id) : root, templates, out.rules, out.copies, visual_only ? &out.prefab_sprites : nullptr, lookup_sprite, visual_only, out.unread)) return;
    out.rule_hash = seed;
    mix(out.rule_hash, std::uint64_t{out.bare});
    if (out.tileset_doc) {
        mix(out.rule_hash, out.tileset_doc->content_hash);
        for (const TileDef& td : out.tileset_doc->tiles) {
            if (td.prefab_hash != 0) mix(out.rule_hash, td.prefab_hash);
            if (visual_only && td.prefab_preview_sprite != 0) mix(out.rule_hash, td.prefab_preview_sprite);
        }
    }
    if (visual_only) {
        mix(out.rule_hash, std::uint64_t{0x56494557ull});
        for (const auto& [id, sprite] : out.prefab_sprites) { mix(out.rule_hash, id); mix(out.rule_hash, sprite); }
    }
    for (const auto& [id, copy] : out.copies) { mix(out.rule_hash, id); mix(out.rule_hash, copy.content); }
    for (const auto& [key, rule] : out.rules) {
        mix(out.rule_hash, std::uint64_t{static_cast<std::uint8_t>(key.first)}); mix(out.rule_hash, std::uint64_t{key.second});
        mix(out.rule_hash, rule.sprite.id); mix(out.rule_hash, rule.prefab.id); mix(out.rule_hash, std::uint64_t{rule.solid});
        if (rule.turn != 0) mix(out.rule_hash, std::uint64_t{rule.turn});
    }
    for (auto ref : ecs::children_of(world, root)) {
        const auto e = ecs::Entity::from_id(ref.id);
        const auto* chunk = world.get_read<TileChunk2D>(e);
        if (!chunk || !world.enabled(e)) continue;
        if (std::abs(static_cast<std::int64_t>(chunk->x)) > kFarthest || std::abs(static_cast<std::int64_t>(chunk->y)) > kFarthest) {
            if (out.left_out.empty()) out.left_out = named({chunk->x, chunk->y}) + " is outside the grid";
            continue;
        }
        Page pg;
        pg.at = Coord{chunk->x, chunk->y};
        pg.cells = chunk->cells;
        if (!chunk->rows.empty()) {
            pg.row_count = static_cast<std::uint8_t>(std::min<std::size_t>(chunk->rows.size(), side));
            pg.row_hash = seed;
            mix(pg.row_hash, static_cast<std::uint64_t>(chunk->rows.size()));
            for (std::uint8_t ri = 0; ri < pg.row_count; ++ri) {
                pg.rows[ri] = chunk->rows[ri];
                mix(pg.row_hash, pg.rows[ri].hash);
            }
            if (chunk->rows.size() != side) pg.row_count = static_cast<std::uint8_t>(std::min<std::size_t>(chunk->rows.size(), 255));
        }
        out.pages.push_back(pg);
    }
    std::stable_sort(out.pages.begin(), out.pages.end(), [](const Page& a, const Page& b) { return a.at < b.at; });
    const auto twice = std::unique(out.pages.begin(), out.pages.end(), [&](const Page& a, const Page& b) {
        if (a.at == b.at && out.left_out.empty()) out.left_out = named(a.at) + " is there twice";
        return a.at == b.at;
    });
    out.pages.erase(twice, out.pages.end());
    out.sources = static_cast<std::uint32_t>(out.pages.size());
}

// Everything a block's plan reads: the grid, the rules and the nine pages around it.
std::uint64_t block_inputs(const Layer& layer, Coord at) {
    std::uint64_t hash = layer.rule_hash;
    const TileLayer2D& v = layer.value;
    mix(hash, {v.origin.x, v.origin.y, v.cell_size, v.depth});
    mix(hash, std::uint64_t{v.sorting_layer}); mix(hash, std::uint64_t{static_cast<std::uint16_t>(v.order)});
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        const Page* pg = layer.find_page({at.first + i, at.second + j});
        mix(hash, pg != nullptr ? pg->id_hash() : 0);
    }
    return hash;
}

// The block's cells and their signature, or the reason it has none.
void plan_block(const Layer& layer, Row& row, Plan& plan, bool visual_only = false) {
    const auto [x, y] = row.at;
    const Page* center_pg = layer.find_page(row.at);
    if (center_pg != nullptr && center_pg->row_count > 0) {
        if (center_pg->row_count != side) { row.bad = named(row.at) + " needs 16 tile rows"; return; }
        if (!layer.tileset_doc) { row.bad = named(row.at) + ": missing tile set asset"; return; }
        TileBlockCells block{};
        std::string dec_err;
        if (!decode_tile_rows(std::span<const schema::StringId>(center_pg->rows.data(), side), block, dec_err)) {
            row.bad = named(row.at) + ": " + dec_err;
            return;
        }
        const TileLayer2D& value = layer.value;
        auto& hash = plan.signature;
        mix(hash, {value.origin.x, value.origin.y, value.cell_size, value.depth});
        mix(hash, std::uint64_t{value.sorting_layer}); mix(hash, std::uint64_t{static_cast<std::uint16_t>(value.order)});
        mix(hash, center_pg->row_hash);
        mix(hash, layer.tileset_doc->content_hash);
        if (layer.bare) mix(hash, std::uint64_t{1});
        if (visual_only) mix(hash, std::uint64_t{0x56494557ull});
        row.warn.clear();
        for (int idx = 0; idx < side * side; ++idx) {
            const std::uint16_t packed = block[static_cast<std::size_t>(idx)];
            const std::uint16_t tid = tile_cell_id(packed);
            if (tid == 0) continue;
            const TileDef* def = layer.tileset_doc->find(tid);
            if (def == nullptr) {
                if (row.warn.empty()) row.warn = named(row.at) + ": unknown tile id " + std::to_string(tid);
                continue;
            }
            TileRule2D rule{};
            rule.sprite.id = def->sprite;
            rule.solid = def->solid && def->shape.kind != TileShapeKind::None;
            rule.turn = tile_cell_turn(packed);
            if (def->prefab_doc) {
                plan.prefab_docs[static_cast<std::size_t>(idx)] = def->prefab_doc;
                if (visual_only && rule.sprite.id == 0 && def->prefab_preview_sprite != 0) rule.sprite.id = def->prefab_preview_sprite;
            } else if (def->prefab != 0 || !def->prefab_path.empty()) {
                if (row.warn.empty()) {
                    row.warn = named(row.at) + ": " + (def->prefab_error.empty() ? "missing prefab on tile " + std::to_string(def->id) : def->prefab_error);
                }
            }
            plan.tiles[static_cast<std::size_t>(idx)] = rule;
            if (rule.solid && def->shape.kind != TileShapeKind::Full) {
                plan.shapes[static_cast<std::size_t>(idx)] = def->shape;
                plan.has_custom_shapes = true;
            }
            mix(hash, rule.sprite.id); mix(hash, def->prefab_hash);
            mix(hash, std::uint64_t{rule.solid}); mix(hash, std::uint64_t{rule.turn});
            mix(hash, static_cast<std::uint64_t>(def->shape.kind));
        }
        row.signature = hash;
        return;
    }
    std::string_view pages[3][3]{};
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        const auto page = schema::intern_text(layer.page({x + i, y + j}));
        if (page.size() == side * side) pages[j + 1][i + 1] = page;
    }
    if (pages[1][1].empty()) { row.bad = named(row.at) + " needs 256 cells"; return; }
    const TileLayer2D& value = layer.value;
    auto& hash = plan.signature;
    mix(hash, {value.origin.x, value.origin.y, value.cell_size, value.depth});
    mix(hash, std::uint64_t{value.sorting_layer}); mix(hash, std::uint64_t{static_cast<std::uint16_t>(value.order)});
    const auto at = [&](int u, int v) {
        const auto page = pages[(v + side) / side][(u + side) / side];
        const auto offset = ((v + side) % side) * side + (u + side) % side;
        return page.empty() ? '.' : page[static_cast<std::size_t>(offset)];
    };
    mix(hash, layer.page(row.at).hash);
    if (layer.bare) mix(hash, std::uint64_t{1});
    if (visual_only) mix(hash, std::uint64_t{0x56494557ull});
    for (int v = 0; v < side; ++v) for (int u = 0; u < side; ++u) {
        const char symbol = at(u, v);
        if (symbol == '.') continue;
        char cells[9];
        for (int n = 0; n < 9; ++n) cells[n] = at(u + n % 3 - 1, v + n / 3 - 1);
        auto it = layer.rules.find({symbol, tile_mask(cells)});
        if (it == layer.rules.end()) it = layer.rules.find({symbol, 256});
        if (it == layer.rules.end()) { row.bad = named(row.at) + ": missing tile rule for " + symbol; return; }
        TileRule2D rule = it->second;
        if (visual_only && rule.sprite.id == 0 && rule.prefab.id != 0) {
            if (const auto ps = layer.prefab_sprites.find(rule.prefab.id); ps != layer.prefab_sprites.end()) rule.sprite.id = ps->second;
        }
        plan.tiles[static_cast<std::size_t>(v * side + u)] = rule;
        mix(hash, rule.sprite.id); mix(hash, rule.prefab.id); mix(hash, std::uint64_t{rule.solid});
        if (rule.turn != 0) mix(hash, std::uint64_t{rule.turn});
        if (const auto copy = layer.copies.find(rule.prefab.id); copy != layer.copies.end()) mix(hash, copy->second.content);
    }
    row.signature = hash;
}

// The rows around the layer's blocks; one that was there and reads the same is taken over, only the others are planned.
void plan_rows(std::uint64_t id, Layer& layer, std::map<Key, Plan>& plans, TileStats& stats) {
    JAGE_PROFILE_ZONE("tiles.plan", "physics");
    ++stats.planned;
    const bool same_content = !std::exchange(layer.reread, false);
    std::vector<Coord> wanted;
    const int reach = static_cast<int>(layer.value.radius);
    for (const Coord b : layer.blocks) {
        if (std::abs(static_cast<std::int64_t>(b.first)) > kFarthest + reach || std::abs(static_cast<std::int64_t>(b.second)) > kFarthest + reach) continue;
        for (int i = -reach; i <= reach; ++i) for (int j = -reach; j <= reach; ++j) wanted.emplace_back(b.first + i, b.second + j);
    }
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    std::vector<Row> rows;
    rows.reserve(wanted.size());
    for (const Coord at : wanted) {
        Row* old = layer.find(at);
        if (old != nullptr && same_content) { rows.push_back(std::move(*old)); continue; }
        const Page* pg = layer.find_page(at);
        if (pg == nullptr || pg->empty()) continue;
        const std::uint64_t inputs = block_inputs(layer, at);
        if (old != nullptr && old->inputs == inputs) { rows.push_back(std::move(*old)); continue; }
        Row& row = rows.emplace_back();
        row.at = at;
        row.inputs = inputs;
        plan_block(layer, row, plans[{id, at.first, at.second}]);
        ++stats.blocks;
    }
    layer.rows = std::move(rows);
}

Transform placed(const Frame& frame, const TileLayer2D& layer, Coord at) {
    Transform t;
    t.scale = {layer.cell_size, layer.cell_size, 1};
    t.position = {layer.origin.x + static_cast<float>(at.first * side) * layer.cell_size, layer.origin.y + static_cast<float>(at.second * side) * layer.cell_size, layer.depth};
    if (!frame.moved) return t;
    const auto corner = [&](float origin, int block) { return wide(origin) + static_cast<double>(block * side) * wide(layer.cell_size); };
    t.position = narrow(frame.to_now.point(core::Vec3d{corner(layer.origin.x, at.first), corner(layer.origin.y, at.second), wide(layer.depth)}));
    t.rotation = frame.to_now.rotation(t.rotation);
    return t;
}

schema::Quat mul_quat(schema::Quat a, schema::Quat b) noexcept {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

void apply_cell_turn(Transform& t, std::uint8_t turn) noexcept {
    if (turn == 0) return;
    const schema::Vec2 p = tile_turn_point(turn, t.position.x, t.position.y);
    t.position.x = p.x;
    t.position.y = p.y;
    t.rotation = mul_quat(tile_turn_quat(turn), t.rotation);
    if ((turn & 4u) != 0) t.scale.x = -t.scale.x;
}

ecs::Entity spawn(ecs::World& world, std::uint64_t owner, const Layer& layer, const Frame& frame, const Row& row, const Plan& plan, TileStats& stats, bool visual_only = false) {
    if (visual_only) {
        const auto root = world.create<Transform, TileResident2D>();
        if (!root.valid()) return {};
        *world.get<TileResident2D>(root) = {{owner}, row.at.first, row.at.second, row.signature};
        *world.get<Transform>(root) = placed(frame, layer.value, row.at);
        if (const TileDresser dress = g_dresser.load(); dress != nullptr && !layer.bare && !dress(world, root, layer.value, plan.tiles, stats)) { ecs::destroy_subtree(world, root); return {}; }
        return root;
    }
    const auto root = world.create<Transform, TileResident2D, Body2D, RigidBody>();
    if (!root.valid()) return {};
    *world.get<TileResident2D>(root) = {{owner}, row.at.first, row.at.second, row.signature};
    world.get<RigidBody>(root)->motion = MotionType::Static;
    *world.get<Transform>(root) = placed(frame, layer.value, row.at);
    const auto attach = [&](ecs::Entity child, float px, float py) {
        if (!child.valid()) return false;
        auto& p = world.get<Transform>(child)->position;
        p.x += px; p.y += py;
        if (ecs::set_parent(world, child, root)) return true;
        ecs::destroy_subtree(world, child);
        return false;
    };
    if (const TileDresser dress = g_dresser.load(); dress != nullptr && !layer.bare && !dress(world, root, layer.value, plan.tiles, stats)) { ecs::destroy_subtree(world, root); return {}; }
    bool solid[side][side]{};
    for (int v = 0; v < side; ++v) for (int u = 0; u < side; ++u) {
        const std::size_t idx = static_cast<std::size_t>(v * side + u);
        const auto& cell = plan.tiles[idx];
        const TileShape& shape = plan.has_custom_shapes ? plan.shapes[idx] : TileShape{};
        solid[v][u] = cell.solid && shape.kind == TileShapeKind::Full;
        if (cell.solid && shape.kind == TileShapeKind::Box) {
            const schema::Vec2 cs[4] = {
                tile_turn_point(cell.turn, shape.rect[0], shape.rect[1]),
                tile_turn_point(cell.turn, shape.rect[2], shape.rect[1]),
                tile_turn_point(cell.turn, shape.rect[2], shape.rect[3]),
                tile_turn_point(cell.turn, shape.rect[0], shape.rect[3]),
            };
            float x0 = cs[0].x, x1 = cs[0].x, y0 = cs[0].y, y1 = cs[0].y;
            for (int c = 1; c < 4; ++c) {
                x0 = std::min(x0, cs[c].x); x1 = std::max(x1, cs[c].x);
                y0 = std::min(y0, cs[c].y); y1 = std::max(y1, cs[c].y);
            }
            const auto box = world.create<Transform, Collider>();
            if (!box.valid()) { ecs::destroy_subtree(world, root); return {}; }
            *world.get<Collider>(box) = collider_2d(Shape2D::Box, {std::max(1e-3f, x1 - x0), std::max(1e-3f, y1 - y0)});
            if (!attach(box, static_cast<float>(u) + 0.5f + (x0 + x1) * 0.5f, static_cast<float>(v) + 0.5f + (y0 + y1) * 0.5f)) { ecs::destroy_subtree(world, root); return {}; }
            ++stats.boxes;
        } else if (cell.solid && shape.kind == TileShapeKind::Polygon && shape.point_count >= 3) {
            ShapeData sd;
            sd.points.reserve(static_cast<std::size_t>(shape.point_count) * 2);
            for (std::uint8_t p = 0; p < shape.point_count; ++p) {
                const schema::Vec2 tp = tile_turn_point(cell.turn, shape.points[p].x, shape.points[p].y);
                sd.points.push_back({tp.x, tp.y, -0.5f});
                sd.points.push_back({tp.x, tp.y, 0.5f});
            }
            const auto poly = world.create<Transform, Collider>();
            if (!poly.valid()) { ecs::destroy_subtree(world, root); return {}; }
            Collider col{};
            col.shape = ShapeKind::Convex;
            *world.get<Collider>(poly) = col;
            set_shape_data(world, poly, std::move(sd));
            if (!attach(poly, static_cast<float>(u) + 0.5f, static_cast<float>(v) + 0.5f)) { ecs::destroy_subtree(world, root); return {}; }
            ++stats.boxes;
        }
        if (const auto& pdoc = plan.prefab_docs[idx]) {
            const scene::Instantiated made = scene::instantiate(*pdoc, world);
            for (const ecs::Entity pe : made.order) {
                if (!world.alive(pe) || world.has<ecs::Parent>(pe)) continue;
                if (!world.has<Transform>(pe)) world.add(pe, ecs::type_id<Transform>());
                apply_cell_turn(*world.get<Transform>(pe), cell.turn);
                if (!attach(pe, static_cast<float>(u) + 0.5f, static_cast<float>(v) + 0.5f)) continue;
                ++stats.instances;
            }
            continue;
        }
        if (!cell.prefab.id) continue;
        const auto e = ecs::instantiate_subtree(world, ecs::Entity::from_id(cell.prefab.id));
        if (!e.valid()) {
            core::emit(core::Severity::Warning, "physics", named(row.at) + ": could not instantiate tile prefab");
            continue;
        }
        if (const auto copy = layer.copies.find(cell.prefab.id); frame.moved && copy != layer.copies.end()) {
            Transform& t = *world.get<Transform>(e);
            t.position = copy->second.position;
            t.rotation = copy->second.rotation;
        }
        apply_cell_turn(*world.get<Transform>(e), cell.turn);
        if (!attach(e, static_cast<float>(u) + 0.5f, static_cast<float>(v) + 0.5f)) continue;
        ++stats.instances;
    }
    for (int v = 0; v < side; ++v) for (int u = 0; u < side; ++u) {
        if (!solid[v][u]) continue;
        int width = 1, height = 1;
        while (u + width < side && solid[v][u + width]) ++width;
        while (v + height < side && std::all_of(&solid[v + height][u], &solid[v + height][0] + u + width, [](bool b) { return b; })) ++height;
        for (int j = 0; j < height; ++j) std::fill_n(&solid[v + j][u], width, false);
        const auto box = world.create<Transform, Collider>();
        if (!box.valid()) { ecs::destroy_subtree(world, root); return {}; }
        const float w = static_cast<float>(width), h = static_cast<float>(height);
        *world.get<Collider>(box) = collider_2d(Shape2D::Box, {w, h});
        if (!attach(box, static_cast<float>(u) + w * 0.5f, static_cast<float>(v) + h * 0.5f)) { ecs::destroy_subtree(world, root); return {}; }
        ++stats.boxes;
    }
    return root;
}
}  // namespace

void set_tile_dresser(TileDresser dresser, TileDrawn drawn) noexcept {
    g_drawn.store(drawn);
    g_dresser.store(dresser);
}

struct TileStreamer::State {
    explicit State(ecs::World& w)
        : world(w), origin(w), layer_rows(w, ecs::QueryDesc{{ecs::type_id<TileLayer2D>()}, {}, {}, {}, false}), residents(w, ecs::QueryDesc{{ecs::type_id<TileResident2D>()}, {}, {}, {}, false}),
          rules(w, ecs::QueryDesc{{ecs::type_id<TileRule2D>()}, {}, {}, {}, false}), pages(w, ecs::QueryDesc{{ecs::type_id<TileChunk2D>()}, {}, {}, {}, false}),
          focus_rows(w, ecs::QueryDesc{{ecs::type_id<TileFocus2D>()}, {}, {}, {}, false}), templates(w) {}

    ecs::World& world;
    scene::OriginWatch origin;
    ecs::Query layer_rows, residents, rules, pages, focus_rows;
    Templates templates;
    std::map<std::uint64_t, Layer> layers;
    std::vector<Focus> focuses;
    Stand stand;
    struct ReadyViewPlan {
        Key key;
        std::uint64_t inputs = 0;
        Row row;
        Plan plan;
    };
    struct AsyncView {
        std::mutex mutex;
        std::atomic<bool> stop{false};
        std::atomic<int> in_flight{0};
        std::vector<ReadyViewPlan> ready;
    };
    std::shared_ptr<AsyncView> async_view = std::make_shared<AsyncView>();
    std::map<Key, ReadyViewPlan> ready_plans;
    std::set<Key> queued_plans;

    ~State() {
        if (async_view) async_view->stop.store(true, std::memory_order_release);
    }

    void reset_async_view() {
        if (async_view) async_view->stop.store(true, std::memory_order_release);
        async_view = std::make_shared<AsyncView>();
        ready_plans.clear();
        queued_plans.clear();
    }
    Frame frame;
    std::uint64_t structure = 0, pass = 0;
    bool framed = false, fresh = true;  // fresh: the residents in the world are not known yet

    // True when the frame layers stand in is another than at the last update.
    bool follow_origin() {
        (void)origin.moved();
        if (!origin.has_origin()) return false;
        const core::Vec3d now = origin.origin(), authored = origin.frame_origin();
        if (framed && frame.space == origin.space() && same(frame.ecef, now) && same(frame.authored_ecef, authored)) return false;
        framed = true;
        frame = {};
        frame.ecef = now;
        frame.authored_ecef = authored;
        frame.space = origin.space();
        if (!scene::authored_frame(frame.space, authored)) {
            frame.issue = "the world's SceneOrigin has no authored frame (WorldOrigin frame_ecef) to place a tile layer in";
            return true;
        }
        frame.moved = !same(now, authored);
        if (!frame.moved) return true;
        frame.to_now = scene::origin_map(frame.space, authored, now);
        frame.to_authored = scene::origin_map(frame.space, now, authored);
        return true;
    }

    void read_focuses() {
        focuses.clear();
        for (const ecs::ChunkView& chunk : focus_rows.chunks()) {
            const auto rows = chunk.get_read<TileFocus2D>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                const auto m = scene::world_matrix(world, chunk.entities()[i]);
                focuses.push_back(Focus{rows[i].layer.id, chunk.entities()[i].id(), {m.m[12], m.m[13], m.m[14]}});
            }
        }
    }

    [[nodiscard]] bool rows_alive(const Layer& layer) const {
        return std::all_of(layer.rows.begin(), layer.rows.end(), [&](const Row& r) { return !r.bad.empty() || world.has<TileResident2D>(r.root); });
    }

    // Reads the layers whose content changed and moves the windows whose focuses did; true when a chunk may have to come or go.
    bool plan(TileStats& stats, std::map<Key, Plan>& plans) {
        const ecs::TypeId parent = ecs::type_id<ecs::Parent>();
        std::uint64_t sources = stamps(rules, {ecs::type_id<TileRule2D>(), parent});
        mix(sources, stamps(pages, {ecs::type_id<TileChunk2D>(), parent}));
        const TileDrawn drawn = g_drawn.load();
        const bool bare = drawn != nullptr && g_dresser.load() != nullptr && !drawn(world);
        bool changed = false;
        ++pass;
        for (const ecs::ChunkView& chunk : layer_rows.chunks()) {
            const auto values = chunk.get_read<TileLayer2D>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                const ecs::Entity e = chunk.entities()[i];
                const TileLayer2D& value = values[i];
                find_blocks(world, e.id(), value, frame, focuses, stand);
                std::uint64_t content = sources;
                mix(content, value.tile_set.id);
                mix(content, value.tileset.id);
                if (value.tile_set.id != 0) mix(content, tileset_revision());
                mix(content, {value.origin.x, value.origin.y, value.cell_size, value.depth});
                mix(content, std::uint64_t{value.radius}); mix(content, std::uint64_t{value.sorting_layer}); mix(content, std::uint64_t{static_cast<std::uint16_t>(value.order)});
                mix(content, std::uint64_t{world.alive(ecs::Entity::from_id(value.tileset.id))}); mix(content, std::uint64_t{bare});
                const auto [it, inserted] = layers.try_emplace(e.id());
                Layer& layer = it->second;
                layer.pass = pass;
                layer.lost_focus = stand.lost;
                const bool same_copies = std::all_of(layer.copies.begin(), layer.copies.end(), [&](const auto& c) { return templates.copy(c.first).content == c.second.content; });
                const bool same_content = !inserted && layer.content == content && same_copies;
                const bool same_blocks = layer.unstood == stand.issue && (!stand.issue.empty() || layer.blocks == stand.blocks);
                if (same_content && same_blocks && rows_alive(layer)) continue;
                changed = true;
                layer.unstood = stand.issue;
                if (!same_content) {
                    layer.content = content;
                    layer.bare = bare;
                    read_layer(world, e, value.tile_set, value.tileset, templates, layer);
                }
                if (!layer.unread.empty() || !layer.unstood.empty()) continue;
                layer.value = value;
                layer.blocks = stand.blocks;
                plan_rows(e.id(), layer, plans, stats);
            }
        }
        return std::erase_if(layers, [&](const auto& row) { return row.second.pass != pass; }) != 0 || changed;
    }

    // Plans visible chunks around a world-space XY rect for Edit Mode incrementally (off-frame jobs + strict frame budget).
    bool update_view_incremental(const TileViewRect& view, TileStats& stats, std::string& error, TilePrefabSprite prefab_sprite, bool reframed) {
        constexpr std::uint32_t kMaxViewSpawnsPerFrame = 8;
        constexpr std::uint32_t kMaxViewUnloadsPerFrame = 16;
        constexpr std::int64_t kViewSpawnBudgetNs = 2'500'000;
        constexpr std::int64_t kViewUnloadBudgetNs = 1'500'000;
        constexpr std::size_t kPlanBatchSize = 16;
        constexpr int kMaxPlanJobsInFlight = 4;

        const ecs::TypeId parent = ecs::type_id<ecs::Parent>();
        std::uint64_t sources = stamps(rules, {ecs::type_id<TileRule2D>(), parent});
        mix(sources, stamps(pages, {ecs::type_id<TileChunk2D>(), parent}));
        const TileDrawn drawn = g_drawn.load();
        const bool bare = drawn != nullptr && g_dresser.load() != nullptr && !drawn(world);
        bool structure_changed = reframed || fresh;
        fresh = false;
        ++pass;

        for (const ecs::ChunkView& chunk : layer_rows.chunks()) {
            const auto values = chunk.get_read<TileLayer2D>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                const ecs::Entity e = chunk.entities()[i];
                const TileLayer2D& value = values[i];
                std::string issue = frame.issue;
                const float span = value.cell_size * side;
                std::array<int, 4> want_box{1, 1, 0, 0};
                if (issue.empty()) {
                    if (!(value.cell_size >= 0.001f) || !std::isfinite(span) || !std::isfinite(value.depth) || !std::isfinite(value.origin.x) || !std::isfinite(value.origin.y)) {
                        issue = "invalid tile grid";
                    } else if (std::isfinite(view.min_x) && std::isfinite(view.min_y) && std::isfinite(view.max_x) && std::isfinite(view.max_y) && view.min_x <= view.max_x && view.min_y <= view.max_y) {
                        float x0 = view.min_x, y0 = view.min_y, x1 = view.max_x, y1 = view.max_y;
                        if (frame.moved) {
                            const schema::Vec3 cs[4] = {
                                frame.to_authored.point(schema::Vec3{x0, y0, value.depth}),
                                frame.to_authored.point(schema::Vec3{x1, y0, value.depth}),
                                frame.to_authored.point(schema::Vec3{x1, y1, value.depth}),
                                frame.to_authored.point(schema::Vec3{x0, y1, value.depth}),
                            };
                            x0 = x1 = cs[0].x; y0 = y1 = cs[0].y;
                            for (int c = 1; c < 4; ++c) {
                                x0 = std::min(x0, cs[c].x); x1 = std::max(x1, cs[c].x);
                                y0 = std::min(y0, cs[c].y); y1 = std::max(y1, cs[c].y);
                            }
                        }
                        want_box[0] = core::saturate_cast<int>(std::floor((x0 - value.origin.x) / span));
                        want_box[1] = core::saturate_cast<int>(std::floor((y0 - value.origin.y) / span));
                        want_box[2] = core::saturate_cast<int>(std::floor((x1 - value.origin.x) / span));
                        want_box[3] = core::saturate_cast<int>(std::floor((y1 - value.origin.y) / span));
                    }
                }
                std::uint64_t content = sources;
                mix(content, value.tile_set.id);
                mix(content, value.tileset.id);
                if (value.tile_set.id != 0) mix(content, tileset_revision());
                mix(content, {value.origin.x, value.origin.y, value.cell_size, value.depth});
                mix(content, std::uint64_t{value.sorting_layer}); mix(content, std::uint64_t{static_cast<std::uint16_t>(value.order)});
                mix(content, std::uint64_t{world.alive(ecs::Entity::from_id(value.tileset.id))}); mix(content, std::uint64_t{bare});
                mix(content, std::uint64_t{0x56494557ull});
                const auto [it, inserted] = layers.try_emplace(e.id());
                Layer& layer = it->second;
                layer.pass = pass;
                layer.lost_focus.clear();
                const bool same_copies = std::all_of(layer.copies.begin(), layer.copies.end(), [&](const auto& c) { return templates.copy(c.first).content == c.second.content; });
                const bool same_prefabs = std::all_of(layer.prefab_sprites.begin(), layer.prefab_sprites.end(), [&](const auto& p) {
                    const ecs::Entity pe = ecs::Entity::from_id(p.first);
                    const std::uint64_t now_s = (prefab_sprite != nullptr && world.alive(pe)) ? prefab_sprite(world, pe) : 0;
                    return now_s == p.second;
                });
                const bool same_content = !inserted && layer.content == content && same_copies && same_prefabs && layer.has_view_box;
                const bool same_blocks = layer.unstood == issue && (!issue.empty() || (layer.has_view_box && layer.view_box == want_box));
                if (same_content && same_blocks && rows_alive(layer)) continue;

                structure_changed = true;
                layer.unstood = issue;
                if (!same_content) {
                    layer.content = content;
                    layer.bare = bare;
                    layer.value = value;
                    read_layer(world, e, value.tile_set, value.tileset, templates, layer, true, prefab_sprite);
                    auto snap = std::make_shared<Layer>();
                    snap->value = layer.value;
                    snap->bare = layer.bare;
                    snap->rule_hash = layer.rule_hash;
                    snap->tileset_doc = layer.tileset_doc;
                    snap->rules = layer.rules;
                    snap->pages = layer.pages;
                    snap->copies = layer.copies;
                    snap->prefab_sprites = layer.prefab_sprites;
                    layer.snapshot = std::move(snap);
                    std::erase_if(ready_plans, [&](const auto& kv) { return std::get<0>(kv.first) == e.id(); });
                    std::erase_if(queued_plans, [&](const Key& k) { return std::get<0>(k) == e.id(); });
                }
                if (!layer.unread.empty() || !layer.unstood.empty()) continue;
                layer.value = value;
                layer.has_view_box = true;
                layer.view_box = want_box;
                ++stats.planned;

                const auto [bx0, by0, bx1, by1] = want_box;
                layer.want_view_coords.clear();
                if (bx0 <= bx1 && by0 <= by1) {
                    for (const Page& p : layer.pages) {
                        if (p.empty()) continue;
                        if (p.at.first < bx0 || p.at.first > bx1 || p.at.second < by0 || p.at.second > by1) continue;
                        layer.want_view_coords.push_back(p.at);
                    }
                    const double cx = (static_cast<double>(bx0) + static_cast<double>(bx1)) * 0.5;
                    const double cy = (static_cast<double>(by0) + static_cast<double>(by1)) * 0.5;
                    std::sort(layer.want_view_coords.begin(), layer.want_view_coords.end(), [cx, cy](Coord a, Coord b) {
                        const double dax = static_cast<double>(a.first) - cx, day = static_cast<double>(a.second) - cy;
                        const double dbx = static_cast<double>(b.first) - cx, dby = static_cast<double>(b.second) - cy;
                        const double da = dax * dax + day * day, db = dbx * dbx + dby * dby;
                        if (da != db) return da < db;
                        return a.second != b.second ? a.second < b.second : a.first < b.first;
                    });
                }
                const bool reread = std::exchange(layer.reread, false);
                std::erase_if(layer.rows, [&](const Row& r) {
                    if (r.at.first < bx0 || r.at.first > bx1 || r.at.second < by0 || r.at.second > by1) return true;
                    const Page* pg = layer.find_page(r.at);
                    if (pg == nullptr || pg->empty()) return true;
                    if (!reread && (r.bad.empty() ? world.has<TileResident2D>(r.root) : true)) return false;
                    return r.inputs != block_inputs(layer, r.at) || (r.bad.empty() && !world.has<TileResident2D>(r.root));
                });
            }
        }
        if (std::erase_if(layers, [&](const auto& row) { return row.second.pass != pass; }) != 0) structure_changed = true;

        // Drain plans finished on background jobs since the last frame.
        {
            std::vector<ReadyViewPlan> arrived;
            {
                const std::lock_guard lock(async_view->mutex);
                arrived.swap(async_view->ready);
            }
            for (ReadyViewPlan& rp : arrived) {
                queued_plans.erase(rp.key);
                const auto lit = layers.find(std::get<0>(rp.key));
                if (lit == layers.end() || lit->second.stands()) continue;
                const Layer& lay = lit->second;
                const Coord at{std::get<1>(rp.key), std::get<2>(rp.key)};
                const auto [bx0, by0, bx1, by1] = lay.view_box;
                if (at.first < bx0 || at.first > bx1 || at.second < by0 || at.second > by1) continue;
                if (block_inputs(lay, at) != rp.inputs) continue;
                ready_plans[rp.key] = std::move(rp);
            }
        }

        // Collect missing wanted blocks (nearest-first per layer) and prune stale ready_plans.
        struct MissingItem {
            std::uint64_t layer_id = 0;
            Coord at{};
            std::uint64_t inputs = 0;
        };
        std::vector<MissingItem> missing;
        for (auto& [id, layer] : layers) {
            if (layer.stands()) continue;
            for (const Coord at : layer.want_view_coords) {
                if (const Row* existing = layer.find(at); existing != nullptr && (!existing->bad.empty() || world.has<TileResident2D>(existing->root))) continue;
                missing.push_back({id, at, block_inputs(layer, at)});
            }
        }

        // Schedule off-frame planning jobs for unqueued missing blocks (or plan a bounded slice when no job pool runs).
        if (jobs::started()) {
            std::map<std::uint64_t, std::vector<MissingItem>> to_queue;
            for (const MissingItem& m : missing) {
                const Key key{m.layer_id, m.at.first, m.at.second};
                if (ready_plans.contains(key) || queued_plans.contains(key)) continue;
                to_queue[m.layer_id].push_back(m);
            }
            for (auto& [id, items] : to_queue) {
                const auto lit = layers.find(id);
                if (lit == layers.end() || !lit->second.snapshot) continue;
                const std::shared_ptr<const Layer> snap = lit->second.snapshot;
                std::size_t off = 0;
                while (off < items.size() && async_view->in_flight.load(std::memory_order_acquire) < kMaxPlanJobsInFlight) {
                    const std::size_t take = std::min(kPlanBatchSize, items.size() - off);
                    std::vector<MissingItem> batch(items.begin() + static_cast<std::ptrdiff_t>(off),
                                                   items.begin() + static_cast<std::ptrdiff_t>(off + take));
                    for (const MissingItem& m : batch) queued_plans.insert({m.layer_id, m.at.first, m.at.second});
                    off += take;
                    std::shared_ptr<AsyncView> av = async_view;
                    av->in_flight.fetch_add(1, std::memory_order_acq_rel);
                    jobs::JobDesc job;
                    job.name = "tile-plan";
                    job.subsystem = "physics";
                    job.top_level = true;
                    job.background = true;
                    job.fn = [av, snap, batch = std::move(batch)]() {
                        std::vector<ReadyViewPlan> out;
                        out.reserve(batch.size());
                        for (const MissingItem& m : batch) {
                            if (av->stop.load(std::memory_order_acquire)) break;
                            ReadyViewPlan rp;
                            rp.key = {m.layer_id, m.at.first, m.at.second};
                            rp.inputs = m.inputs;
                            rp.row.at = m.at;
                            rp.row.inputs = m.inputs;
                            plan_block(*snap, rp.row, rp.plan, true);
                            out.push_back(std::move(rp));
                        }
                        if (!out.empty() && !av->stop.load(std::memory_order_acquire)) {
                            const std::lock_guard lock(av->mutex);
                            for (ReadyViewPlan& rp : out) av->ready.push_back(std::move(rp));
                        }
                        av->in_flight.fetch_sub(1, std::memory_order_acq_rel);
                    };
                    jobs::run(std::move(job));
                }
            }
        } else if (!missing.empty()) {
            const std::int64_t t_plan = platform::monotonic_ns();
            std::uint32_t planned_now = 0;
            for (const MissingItem& m : missing) {
                const Key key{m.layer_id, m.at.first, m.at.second};
                if (ready_plans.contains(key)) continue;
                const auto lit = layers.find(m.layer_id);
                if (lit == layers.end() || lit->second.stands()) continue;
                ReadyViewPlan rp;
                rp.key = key;
                rp.inputs = m.inputs;
                rp.row.at = m.at;
                rp.row.inputs = m.inputs;
                plan_block(lit->second, rp.row, rp.plan, true);
                ready_plans[key] = std::move(rp);
                if (++planned_now >= kMaxViewSpawnsPerFrame || (planned_now >= 2 && platform::monotonic_ns() - t_plan >= kViewSpawnBudgetNs)) break;
            }
        }

        // Reconcile living residents and apply bounded unloads + spawns within the frame budget.
        bool any_ready_missing = false;
        for (const MissingItem& m : missing) {
            if (ready_plans.contains({m.layer_id, m.at.first, m.at.second})) { any_ready_missing = true; break; }
        }
        std::uint32_t unloads_left = 0;
        std::uint32_t spawns_done = 0;
        if (structure_changed || any_ready_missing || has_pending_unloads_) {
            for (auto& [id, layer] : layers) for (Row& row : layer.rows) row.kept = false;
            std::vector<ecs::Entity> gone;
            for (const ecs::ChunkView& chunk : residents.chunks()) {
                const auto roots = chunk.get_read<TileResident2D>();
                for (std::uint32_t i = 0; i < chunk.count; ++i) {
                    const TileResident2D& r = roots[i];
                    const auto it = layers.find(r.layer.id);
                    Row* row = it != layers.end() ? it->second.find({r.x, r.y}) : nullptr;
                    if (row != nullptr && !row->kept && !row->bad.empty()) row->signature = r.signature;
                    if (row == nullptr || row->kept || row->signature != r.signature) {
                        if (it == layers.end() || !it->second.stands()) gone.push_back(chunk.entities()[i]);
                        continue;
                    }
                    row->kept = true;
                    row->root = chunk.entities()[i];
                }
            }
            if (reframed && frame.issue.empty()) {
                for (auto& [id, layer] : layers) {
                    for (Row& row : layer.rows) {
                        if (!row.kept) continue;
                        const Transform want = placed(frame, layer.value, row.at);
                        const auto* have = world.get_read<Transform>(row.root);
                        if (have != nullptr && std::memcmp(have, &want, sizeof want) != 0) *world.get<Transform>(row.root) = want;
                    }
                }
            }

            // Bounded unload pass so zooming back in from 1,024 blocks never stalls a frame.
            const std::int64_t t_unload = platform::monotonic_ns();
            std::uint32_t unloaded_now = 0;
            for (const ecs::Entity e : gone) {
                ecs::destroy_subtree(world, e);
                ++unloaded_now;
                if (unloaded_now >= kMaxViewUnloadsPerFrame || (unloaded_now >= 2 && platform::monotonic_ns() - t_unload >= kViewUnloadBudgetNs)) break;
            }
            unloads_left = static_cast<std::uint32_t>(gone.size() - unloaded_now);
            has_pending_unloads_ = unloads_left > 0;
            stats.unloaded = unloaded_now;

            // Bounded spawn pass, nearest-first.
            const std::int64_t t_spawn = platform::monotonic_ns();
            std::set<std::uint64_t> touched_layers;
            for (const MissingItem& m : missing) {
                if (spawns_done >= kMaxViewSpawnsPerFrame) break;
                if (spawns_done >= 1 && platform::monotonic_ns() - t_spawn >= kViewSpawnBudgetNs) break;
                const Key key{m.layer_id, m.at.first, m.at.second};
                const auto pit = ready_plans.find(key);
                if (pit == ready_plans.end()) continue;
                const auto lit = layers.find(m.layer_id);
                if (lit == layers.end() || lit->second.stands()) { ready_plans.erase(pit); continue; }
                Layer& layer = lit->second;
                ReadyViewPlan rp = std::move(pit->second);
                ready_plans.erase(pit);
                if (rp.inputs != m.inputs) continue;
                if (!rp.row.bad.empty()) {
                    rp.row.root = {};
                    layer.rows.push_back(std::move(rp.row));
                    touched_layers.insert(m.layer_id);
                    ++stats.blocks;
                    continue;
                }
                rp.row.root = spawn(world, m.layer_id, layer, frame, rp.row, rp.plan, stats, true);
                if (!rp.row.root.valid()) {
                    error = "could not instantiate tile chunk";
                    return false;
                }
                layer.rows.push_back(std::move(rp.row));
                touched_layers.insert(m.layer_id);
                ++stats.blocks;
                ++spawns_done;
            }
            for (const std::uint64_t lid : touched_layers) {
                if (const auto lit = layers.find(lid); lit != layers.end()) {
                    std::sort(lit->second.rows.begin(), lit->second.rows.end(), [](const Row& a, const Row& b) { return a.at < b.at; });
                }
            }
            stats.loaded = spawns_done;
        }

        // Count remaining visible blocks not yet resident plus any deferred unloads.
        std::uint32_t still_missing = 0;
        for (const auto& [id, layer] : layers) {
            if (layer.stands()) continue;
            for (const Coord at : layer.want_view_coords) {
                const Row* r = const_cast<Layer&>(layer).find(at);
                if (r == nullptr || (r->bad.empty() && !world.has<TileResident2D>(r->root))) ++still_missing;
            }
        }
        stats.pending = still_missing + unloads_left;
        return true;
    }

    bool has_pending_unloads_ = false;

    // Makes the residents what the layers' rows say: keeps and places what is right, spawns what is missing, destroys the rest.
    bool settle(TileStats& stats, std::map<Key, Plan>& plans, std::string& error, bool visual_only = false) {
        for (auto& [id, layer] : layers) for (Row& row : layer.rows) row.kept = false;
        std::vector<ecs::Entity> gone, made;
        for (const ecs::ChunkView& chunk : residents.chunks()) {
            const auto roots = chunk.get_read<TileResident2D>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                const TileResident2D& r = roots[i];
                const auto it = layers.find(r.layer.id);
                Row* row = it != layers.end() ? it->second.find({r.x, r.y}) : nullptr;
                if (row != nullptr && !row->kept && !row->bad.empty()) row->signature = r.signature;
                if (row == nullptr || row->kept || row->signature != r.signature) {
                    if (it == layers.end() || !it->second.stands()) gone.push_back(chunk.entities()[i]);
                    continue;
                }
                row->kept = true;
                row->root = chunk.entities()[i];
            }
        }
        for (auto& [id, layer] : layers)
            for (Row& row : layer.rows) {
                if (row.kept) {
                    if (!frame.issue.empty()) continue;
                    const Transform want = placed(frame, layer.value, row.at);
                    const auto* have = world.get_read<Transform>(row.root);
                    if (have != nullptr && std::memcmp(have, &want, sizeof want) != 0) *world.get<Transform>(row.root) = want;
                    continue;
                }
                if (!row.bad.empty()) row.root = {};
                if (!row.bad.empty() || layer.stands()) continue;
                const auto [built, missing] = plans.try_emplace({id, row.at.first, row.at.second});
                if (missing) plan_block(layer, row, built->second, visual_only);
                row.root = spawn(world, id, layer, frame, row, built->second, stats, visual_only);
                if (!row.root.valid()) {
                    for (const auto e : made) ecs::destroy_subtree(world, e);
                    layers.clear();
                    fresh = true;
                    error = "could not instantiate tile chunk";
                    return false;
                }
                made.push_back(row.root);
            }
        for (const auto e : gone) ecs::destroy_subtree(world, e);
        stats.loaded = static_cast<std::uint32_t>(made.size());
        stats.unloaded = static_cast<std::uint32_t>(gone.size());
        return true;
    }
};

TileStreamer::TileStreamer(ecs::World& world) : state_(std::make_unique<State>(world)) {}
TileStreamer::~TileStreamer() = default;

bool TileStreamer::wanted() { return !state_->layers.empty() || !state_->layer_rows.chunks().empty() || !state_->residents.chunks().empty(); }

bool TileStreamer::update(TileStats& stats, std::string& error) {
    State& s = *state_;
    stats = {};
    error.clear();
    if (!wanted()) return true;
    JAGE_PROFILE_ZONE("tiles.update", "physics");
    if (s.structure != s.world.structure()) {  // a restore brought other residents
        s.structure = s.world.structure();
        s.layers.clear();
        s.fresh = true;
    }
    const bool reframed = s.follow_origin();
    s.read_focuses();
    s.templates.look();
    std::map<Key, Plan> plans;
    if (s.plan(stats, plans) || reframed || s.fresh) {
        s.fresh = false;
        if (!s.settle(stats, plans, error)) return false;
    }
    stats.templates = s.templates.read;
    stats.hash = seed;
    for (const auto& [id, layer] : s.layers) {
        stats.sources += layer.sources;
        for (const Row& row : layer.rows) {
            if (!row.bad.empty() && !row.root.valid()) continue;
            ++stats.resident;
            mix(stats.hash, std::uint64_t{static_cast<std::uint32_t>(row.at.first)});
            mix(stats.hash, std::uint64_t{static_cast<std::uint32_t>(row.at.second)});
            mix(stats.hash, row.signature);
        }
        if (error.empty()) error = layer.issue();
    }
    core::counter("tile-chunks", "physics", stats.resident);
    return error.empty();
}

bool TileStreamer::update_view(const TileViewRect& view, TileStats& stats, std::string& error, TilePrefabSprite prefab_sprite) {
    State& s = *state_;
    stats = {};
    error.clear();
    if (!wanted()) return true;
    JAGE_PROFILE_ZONE("tiles.update_view", "physics");
    if (s.structure != s.world.structure()) {
        s.structure = s.world.structure();
        s.layers.clear();
        s.reset_async_view();
        s.has_pending_unloads_ = false;
        s.fresh = true;
    }
    const bool reframed = s.follow_origin();
    s.templates.look();
    if (!s.update_view_incremental(view, stats, error, prefab_sprite, reframed)) return false;
    stats.templates = s.templates.read;
    stats.hash = seed;
    for (const auto& [id, layer] : s.layers) {
        stats.sources += layer.sources;
        for (const Row& row : layer.rows) {
            if (!row.bad.empty() && !row.root.valid()) continue;
            ++stats.resident;
            mix(stats.hash, std::uint64_t{static_cast<std::uint32_t>(row.at.first)});
            mix(stats.hash, std::uint64_t{static_cast<std::uint32_t>(row.at.second)});
            mix(stats.hash, row.signature);
        }
        if (error.empty()) error = layer.issue();
    }
    core::counter("tile-chunks-edit", "physics", stats.resident);
    return error.empty();
}

void TileStreamer::clear_view(TileStats& stats) {
    State& s = *state_;
    stats = {};
    s.reset_async_view();
    s.has_pending_unloads_ = false;
    std::vector<ecs::Entity> gone;
    for (const ecs::ChunkView& chunk : s.residents.chunks()) {
        for (std::uint32_t i = 0; i < chunk.count; ++i) gone.push_back(chunk.entities()[i]);
    }
    for (const ecs::Entity e : gone) ecs::destroy_subtree(s.world, e);
    s.layers.clear();
    s.fresh = true;
    stats.unloaded = static_cast<std::uint32_t>(gone.size());
}

bool stream_tiles(ecs::World& world, TileStats& stats, std::string& error) { return TileStreamer(world).update(stats, error); }

namespace {
struct Attached {
    explicit Attached(ecs::World& world) : tiles(world) {}
    TileStreamer tiles;
    std::string last;
};

std::shared_ptr<void> attach_tiles(sim::Simulation& sim) {
    auto state = std::make_shared<Attached>(sim.world());
    auto system = sim::declared("tiles.stream");
    system.user = state.get();
    system.should_run = [](void* user) { return static_cast<Attached*>(user)->tiles.wanted(); };
    system.main = [](ecs::World&, const sim::Tick&, void* user) {
        auto& a = *static_cast<Attached*>(user);
        TileStats stats;
        std::string error;
        if (!a.tiles.update(stats, error) && error != a.last) core::emit(core::Severity::Error, "physics", error);
        a.last = std::move(error);
    };
    std::string error;
    if (sim.add(std::move(system), &error) == sim::kNoSystem) core::emit(core::Severity::Error, "physics", "tiles.stream: " + error);
    return state;
}
const schema::Registration registered{[] { sim::register_world_systems(&attach_tiles); }};

bool probe_tiles() {
    ecs::World world;
    const auto layer = world.create<TileLayer2D>();
    const auto page = world.create<TileChunk2D>(), rule = world.create<TileRule2D>();
    if (!ecs::set_parent(world, page, layer) || !ecs::set_parent(world, rule, layer)) return false;
    world.get<TileChunk2D>(page)->cells = schema::intern(std::string(side * side, 'x'));
    world.get<TileRule2D>(rule)->symbol = schema::intern("x");
    world.get<TileRule2D>(rule)->solid = true;
    TileStats stats;
    std::string error;
    if (!stream_tiles(world, stats, error) || stats.boxes != 1) return false;
    sync(world);
    Hit hit;
    const bool found = raycast_2d(world, {4, 17}, {0, -1}, 3, hit);
    release(world);
    return found && std::fabs(hit.distance - 1) < 0.001f;
}
}  // namespace
}  // namespace jage::physics
JAGE_TEST_SCENE_PROBE("tiles", "physics", &jage::physics::probe_tiles);
