#include "terrain_tool.hpp"
#include "cells_view.hpp"
#include "corridor_follow.hpp"
#include "corridor_live.hpp"
#include "jage/core/saturate.hpp"
#include "terrain_unsaved.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/profiler.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "streamed_world.hpp"
#include "terrain_panel.hpp"

namespace jage::editor {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace {
constexpr float kReach = 40000;                 // metres a cursor ray goes
constexpr std::size_t kMaxDabs = 65536;         // of one drag
constexpr std::uint32_t kMaxDabsPerFrame = 32;  // the way left over waits for the next frame, and the release paints all of it

bool share(tr::Brush b) { return b == tr::Brush::Smooth || b == tr::Brush::Flatten || b == tr::Brush::Ramp || b == tr::Brush::Stamp || b == tr::Brush::Restore || terrain_quad_brush(b); }
// a 64th of a sample: a path's numbers are short and read back as the same doubles
double grid64(double v) { return std::round(v * 64) / 64; }
std::string_view name_of(tr::Brush b) { return kTerrainBrushNames[static_cast<std::size_t>(b)]; }
}  // namespace

TerrainBrush& terrain_brush(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("terrain.brush");
    if (!slot) slot = std::make_unique<TerrainBrush>();
    return *static_cast<TerrainBrush*>(slot.get());
}

TerrainGround::~TerrainGround() {
    for (auto& [chunk, u] : units_) if (u->build) jobs::wait(u->build->done);
}

bool TerrainGround::read_package(std::uint32_t unit, std::vector<std::uint8_t>& bytes, streaming::ClientPackage& package, std::string& error) const {
    return w_.read_package(unit, bytes, error) && streaming::decode_client_package(bytes, package, error);
}

TerrainGround::Unit* TerrainGround::unit(std::uint32_t chunk, std::string& error) {
    if (const auto it = units_.find(chunk); it != units_.end()) return it->second.get();
    if (chunk >= w_.paths.size() || w_.paths[chunk].empty()) return nullptr;
    JAGE_PROFILE_ZONE("editor.terrain.read", "editor");
    std::vector<std::uint8_t> bytes;
    streaming::ClientPackage p;
    if (!read_package(chunk, bytes, p, error) || p.terrain.head == nullptr) return nullptr;
    auto u = std::make_unique<Unit>();
    u->head = *p.terrain.head;
    u->codes.assign(p.terrain.codes.begin(), p.terrain.codes.end());
    u->quads.assign(p.terrain.quads.begin(), p.terrain.quads.end());
    u->blend.assign(p.terrain.blend.begin(), p.terrain.blend.end());
    u->apron_holes.assign(p.terrain.apron_holes.begin(), p.terrain.apron_holes.end());
    u->layers.assign(p.terrain.layers.begin(), p.terrain.layers.end());
    return units_.emplace(chunk, std::move(u)).first->second.get();
}

bool TerrainGround::tile_ready(std::uint32_t chunk) {
    return w_.renderer_->device().takes_work() && w_.terrain.terrain->settle(chunk);
}

bool TerrainGround::show(const tr::GlobalRect& rect, const HeightAt& height, std::string& error) {
    if (rect.empty()) return true;
    JAGE_PROFILE_ZONE("editor.terrain.show", "editor");
    const scene::WorldTerrain& t = w_.terrain_block;
    const scene::WorldGrid& g = w_.grid;
    const std::uint32_t q = t.samples - 1, last_x = tr::last_sample_x(t, g), last_z = tr::last_sample_z(t, g);
    const std::uint32_t width = rect.x1 - rect.x0 + 1, depth = rect.z1 - rect.z0 + 1;
    std::vector<std::uint16_t> codes(static_cast<std::size_t>(width) * depth);
    for (std::uint32_t z = 0; z < depth; ++z)
        for (std::uint32_t x = 0; x < width; ++x) {
            float h = 0;
            if (!height(rect.x0 + x, rect.z0 + z, h, error)) return false;
            codes[static_cast<std::size_t>(z) * width + x] = tr::height_code(t, h);
        }
    shown_.grow(rect);
    if (std::none_of(units_.begin(), units_.end(), [](const auto& u) { return u.second->package_due; })) shown_at_ = w_.residency.counters().transitions;
    const auto below = [](std::uint32_t v) { return v > tr::kApron ? v - tr::kApron : 0u; };
    const std::uint32_t cx0 = below(rect.x0) == 0 ? 0 : (below(rect.x0) - 1) / q, cx1 = std::min((rect.x1 + tr::kApron) / q, g.count_x - 1);
    const std::uint32_t cz0 = below(rect.z0) == 0 ? 0 : (below(rect.z0) - 1) / q, cz1 = std::min((rect.z1 + tr::kApron) / q, g.count_z - 1);
    const auto wide = static_cast<std::int64_t>(t.samples) + 2 * tr::kApron;
    // the columns of a tile's apron grid that hold global samples lo to hi; the world's edge repeats its last sample
    const auto columns = [&](std::uint32_t cell, std::uint32_t lo, std::uint32_t hi, std::uint32_t last, std::int64_t& a, std::int64_t& b) {
        const std::int64_t first = static_cast<std::int64_t>(cell) * q - tr::kApron;
        a = lo == 0 ? 0 : std::max<std::int64_t>(0, static_cast<std::int64_t>(lo) - first);
        b = hi == last ? wide - 1 : std::min(wide - 1, static_cast<std::int64_t>(hi) - first);
        return a <= b;
    };
    for (std::uint32_t cz = cz0; cz <= cz1; ++cz)
        for (std::uint32_t cx = cx0; cx <= cx1; ++cx) {
            std::int64_t x0 = 0, x1 = 0, z0 = 0, z1 = 0;
            if (!columns(cx, rect.x0, rect.x1, last_x, x0, x1) || !columns(cz, rect.z0, rect.z1, last_z, z0, z1)) continue;
            const std::uint32_t chunk = cz * g.count_x + cx;
            std::string why;
            Unit* u = unit(chunk, why);
            if (u == nullptr) { if (!why.empty()) { error = why; return false; } continue; }
            const auto global = [](std::int64_t i, std::uint32_t cell, std::uint32_t quads, std::uint32_t last) {
                return static_cast<std::uint32_t>(std::clamp<std::int64_t>(static_cast<std::int64_t>(cell) * quads - tr::kApron + i, 0, last));
            };
            for (std::int64_t z = z0; z <= z1; ++z) {
                const std::uint32_t gz = global(z, cz, q, last_z);
                for (std::int64_t x = x0; x <= x1; ++x)
                    u->codes[static_cast<std::size_t>(z * wide + x)] = codes[static_cast<std::size_t>(gz - rect.z0) * width + (global(x, cx, q, last_x) - rect.x0)];
            }
            u->ground_due = u->package_due = true;
            if (!w_.terrain.terrain) continue;
            if (!tile_ready(chunk)) { u->tile_due = true; continue; }
            tr::TerrainRenderer& near = w_.terrain.terrain->near_terrain();
            const auto tile = [](std::int64_t i) { return static_cast<std::int32_t>(i) - static_cast<std::int32_t>(tr::kApron); };
            if (near.resident(cx, cz) && !near.update(cx, cz, tr::TileRect{tile(x0), tile(z0), tile(x1), tile(z1)}, u->codes, tr::kApron, error)) return false;
        }
    ++w_.revision;
    return true;
}

bool TerrainGround::show_quads(const tr::GlobalRect& rect, bool holes, const QuadAt& quad, std::string& error) {
    if (rect.empty()) return true;
    JAGE_PROFILE_ZONE("editor.terrain.show-quads", "editor");
    const scene::WorldTerrain& t = w_.terrain_block;
    const scene::WorldGrid& g = w_.grid;
    const std::uint32_t q = t.samples - 1, last_x = g.count_x * q - 1, last_z = g.count_z * q - 1;
    if (std::none_of(units_.begin(), units_.end(), [](const auto& u) { return u.second->package_due; })) shown_at_ = w_.residency.counters().transitions;
    // a cut reaches three quads into a neighbour's shape, a layer one quad into its surface map
    const std::uint32_t reach = holes ? 3 : 1;
    const auto below = [reach](std::uint32_t v) { return v > reach ? v - reach : 0u; };
    const std::int64_t wide = static_cast<std::int64_t>(q) + 2;
    for (std::uint32_t cz = below(rect.z0) / q; cz <= std::min((rect.z1 + reach) / q, g.count_z - 1); ++cz)
        for (std::uint32_t cx = below(rect.x0) / q; cx <= std::min((rect.x1 + reach) / q, g.count_x - 1); ++cx) {
            const std::uint32_t chunk = cz * g.count_x + cx;
            std::string why;
            Unit* u = unit(chunk, why);
            if (u == nullptr) { if (!why.empty()) { error = why; return false; } continue; }
            if (u->quads.size() != static_cast<std::size_t>(wide * wide)) { error = "chunk " + w_.index.unit_name(chunk) + ": its package holds another surface map"; return false; }
            // the world's edge repeats its own quad in the ring
            const auto global = [q](std::int64_t i, std::uint32_t cell, std::uint32_t last) { return static_cast<std::uint32_t>(std::clamp<std::int64_t>(static_cast<std::int64_t>(cell) * q - 1 + i, 0, last)); };
            std::int64_t x0 = wide, x1 = -1, z0 = wide, z1 = -1;
            for (std::int64_t z = 0; z < wide; ++z) {
                const std::uint32_t gz = global(z, cz, last_z);
                if (gz < rect.z0 || gz > rect.z1) continue;
                for (std::int64_t x = 0; x < wide; ++x) {
                    const std::uint32_t gx = global(x, cx, last_x);
                    if (gx < rect.x0 || gx > rect.x1) continue;
                    const auto at = static_cast<std::size_t>(z * wide + x);
                    std::uint16_t blend = 0;
                    if (!quad(gx, gz, u->quads[at], blend, error)) return false;
                    if (u->quads[at] == tr::kCutQuad) blend = 0;
                    if (blend != 0 && u->blend.empty()) u->blend.assign(u->quads.size(), 0);
                    if (!u->blend.empty()) u->blend[at] = blend;
                    x0 = std::min(x0, x); x1 = std::max(x1, x); z0 = std::min(z0, z); z1 = std::max(z1, z);
                }
            }
            u->package_due = true;
            if (holes) {
                u->ground_due = u->holes_due = true;
                u->head.hole_quads = 0;
                for (std::int64_t z = 1; z <= q; ++z) for (std::int64_t x = 1; x <= q; ++x) u->head.hole_quads += u->quads[static_cast<std::size_t>(z * wide + x)] == tr::kCutQuad ? 1u : 0u;
            }
            if (x0 > x1 || !w_.terrain.terrain) continue;
            if (!tile_ready(chunk)) { u->tile_due = true; continue; }
            tr::TerrainRenderer& near = w_.terrain.terrain->near_terrain();
            const auto tile = [](std::int64_t i) { return static_cast<std::int32_t>(i) - 1; };
            if (near.resident(cx, cz) && !near.update_surface(cx, cz, tr::TileRect{tile(x0), tile(z0), tile(x1), tile(z1)}, u->quads, error, u->blend)) return false;
        }
    ++w_.revision;
    return true;
}

// The whole of a unit's ground into its tile.
bool TerrainGround::write_tile(std::uint32_t chunk, const Unit& u, std::string& error) {
    tr::TerrainRenderer& near = w_.terrain.terrain->near_terrain();
    const std::uint32_t cx = chunk % w_.grid.count_x, cz = chunk / w_.grid.count_x;
    const auto last = static_cast<std::int32_t>(w_.terrain_block.samples);
    if (!near.resident(cx, cz)) return true;
    const bool heights = near.update(cx, cz, tr::TileRect{-1, -1, last, last}, u.codes, tr::kApron, error);
    return near.update_surface(cx, cz, tr::TileRect{-1, -1, last, last}, u.quads, error, u.blend) && heights;
}

void TerrainGround::frame(ecs::World& world) {
    if (!far_due_.empty()) {
        if (std::string error; !update_far({}, error)) core::emit(core::Severity::Warning, "editor", "far terrain: " + error);
        if (far_due_.empty()) ++w_.revision;
    }
    for (auto& [chunk, u] : units_) {
        // the dabs that came while the tile was still in the making
        if (u->tile_due && w_.terrain.terrain && tile_ready(chunk)) {
            u->tile_due = false;
            if (std::string error; !write_tile(chunk, *u, error)) core::emit(core::Severity::Warning, "editor", "the ground of chunk " + w_.index.unit_name(chunk) + ": " + error);
            ++w_.revision;
        }
        if (u->build && u->build->done.done()) {
            const std::unique_ptr<Build> b = std::move(u->build);
            std::string error = b->error;
            if (physics::static_block_resident(world, chunk) && (!b->ok || !physics::replace_static_block_terrain(world, std::move(b->block), error)))
                core::emit(core::Severity::Warning, "editor", "the ground of chunk " + w_.index.unit_name(chunk) + ": " + error);
        }
        physics::Vec3 origin{};
        if (!u->ground_due || u->build || !physics::static_block_origin(world, chunk, origin)) continue;
        u->ground_due = false;
        u->build = std::make_unique<Build>();
        Build* b = u->build.get();
        b->head = u->head;
        b->codes = u->codes;
        b->quads = u->quads;
        b->apron_holes = u->apron_holes;
        b->layers = u->layers;
        jobs::JobDesc job;
        job.name = "editor.terrain.ground";
        job.subsystem = "editor";
        job.signal = &b->done;
        job.fn = [b, chunk, origin] {
            physics::StaticBlockDesc d;
            d.chunk = chunk;
            d.origin = origin;
            d.relative = true;
            if (!b->layers.empty()) tr::field_paint(b->quads, b->head.samples, b->paint);
            streaming::client_terrain_desc(streaming::ClientTerrain{&b->head, b->codes, b->quads, b->apron_holes, b->layers, b->paint}, b->heights, b->holes, d.terrain);
            const double* c = b->head.heights.corner;
            d.terrain.origin = physics::Vec3{static_cast<float>(c[0] - static_cast<double>(origin.x)), static_cast<float>(c[1] - static_cast<double>(origin.y)), static_cast<float>(c[2] - static_cast<double>(origin.z))};
            b->ok = physics::prepare_static_block(d, b->block, b->error);
        };
        jobs::run(std::move(job));
    }
    // what paint, holes or an entity edit bakes next is read again
    if (far_due_.empty()) std::erase_if(units_, [](const auto& u) { return u.second->build == nullptr && !u.second->ground_due && !u.second->package_due && !u.second->tile_due; });
}

bool TerrainGround::settled() const noexcept {
    return std::none_of(units_.begin(), units_.end(), [this](const auto& u) { return u.second->build != nullptr || (u.second->ground_due && w_.residency.activated(u.first)); });
}

void TerrainGround::catch_up(ecs::World& world) {
    do {
        frame(world);
        for (auto& [chunk, u] : units_) if (u->build) jobs::wait(u->build->done);
        frame(world);
    } while (!settled());
}

bool TerrainGround::keep(ecs::World& world, std::string& error) {
    JAGE_PROFILE_ZONE("editor.terrain.keep", "editor");
    bool ok = true;
    const bool moved = shown_at_ != w_.residency.counters().transitions;
    for (auto& [chunk, u] : units_) {
        if (!u->package_due) continue;
        u->package_due = false;
        std::vector<std::uint8_t> bytes;
        streaming::ClientPackage p;
        // a hole changes the neighbours' ring bits and their size: the whole package again, from the files the command wrote
        if (std::exchange(u->holes_due, false) && !w_.rebake_chunk(chunk, error)) { ok = false; continue; }
        if (!read_package(chunk, bytes, p, error)) { ok = false; continue; }
        if (p.terrain.codes.size() != u->codes.size()) { error = "chunk " + w_.index.unit_name(chunk) + ": its package holds another tile size"; ok = false; continue; }
        if (std::all_of(u->blend.begin(), u->blend.end(), [](std::uint16_t v) { return v == 0; })) u->blend.clear();
        if (!std::equal(u->blend.begin(), u->blend.end(), p.terrain.blend.begin(), p.terrain.blend.end()) && (!streaming::set_client_blend(bytes, u->blend, error) || !streaming::decode_client_package(bytes, p, error))) { ok = false; continue; }
        const auto at = static_cast<std::size_t>(reinterpret_cast<const std::uint8_t*>(p.terrain.codes.data()) - bytes.data());
        std::memcpy(bytes.data() + at, u->codes.data(), u->codes.size() * sizeof(std::uint16_t));
        if (p.terrain.quads.size() != u->quads.size()) { error = "chunk " + w_.index.unit_name(chunk) + ": its package holds another surface map"; ok = false; continue; }
        std::memcpy(bytes.data() + static_cast<std::size_t>(p.terrain.quads.data() - bytes.data()), u->quads.data(), u->quads.size());
        // the physics paint follows the surface map, as the bake derives it
        if (!p.terrain.paint.empty()) {
            std::vector<std::uint8_t> paint;
            tr::field_paint(u->quads, p.terrain.head->samples, paint);
            if (paint.size() == p.terrain.paint.size()) std::memcpy(bytes.data() + static_cast<std::size_t>(p.terrain.paint.data() - bytes.data()), paint.data(), paint.size());
        }
        u->head = *p.terrain.head;
        if (!std::equal(u->apron_holes.begin(), u->apron_holes.end(), p.terrain.apron_holes.begin(), p.terrain.apron_holes.end())) {
            u->apron_holes.assign(p.terrain.apron_holes.begin(), p.terrain.apron_holes.end());
            u->ground_due = true;
        }
        w_.keep_package(chunk, std::move(bytes));
        const streaming::ChunkState state = w_.residency.state(chunk);
        if (state != streaming::ChunkState::Activated && state != streaming::ChunkState::Unloaded) { if (!w_.residency.refresh(world, chunk, w_.tick, error)) ok = false; continue; }
        // a chunk that came in during the drag read its package from before it
        if (!moved || state != streaming::ChunkState::Activated || !w_.terrain.terrain) continue;
        u->ground_due = true;
        if (!tile_ready(chunk)) u->tile_due = true;
        else if (!write_tile(chunk, *u, error)) ok = false;
    }
    if (!shown_.empty() && !update_far(shown_, error)) ok = false;
    shown_ = {};
    ++w_.revision;
    return ok;
}

// The far terrain takes every 16th sample. Keep the changed area and its units until the copy can go out.
bool TerrainGround::update_far(const tr::GlobalRect& changed, std::string& error) {
    const std::uint32_t q = w_.terrain_block.samples - 1, wide = w_.terrain_block.samples + 2 * tr::kApron;
    const auto code = [&](std::uint32_t x, std::uint32_t z, std::uint16_t& c) {
        const std::uint32_t cx = std::min(x / q, w_.grid.count_x - 1), cz = std::min(z / q, w_.grid.count_z - 1);
        const auto it = units_.find(cz * w_.grid.count_x + cx);
        if (it == units_.end()) return false;
        c = it->second->codes[static_cast<std::size_t>(z - cz * q + tr::kApron) * wide + (x - cx * q + tr::kApron)];
        return true;
    };
    if (!changed.empty()) w_.clouds_land.edit(changed.x0, changed.z0, changed.x1, changed.z1, code);
    if (!w_.terrain.terrain || !w_.terrain.terrain->far_terrain()) { far_due_ = {}; return true; }
    far_due_.grow(changed);
    if (!w_.renderer_->device().takes_work()) return true;
    const auto rect = std::exchange(far_due_, {});
    return w_.terrain.terrain->update_far(rect.x0, rect.z0, rect.x1, rect.z1, code, error);
}

TerrainEditing::TerrainEditing(Session& s, StreamedWorld& w, ecs::World& world) : s_(s), w_(w), world_(world), ground_(w), corridor_(std::make_unique<CorridorLive>()) {
    hook_ = s.add_view_hook([this](Session::ViewEvent e) { if (e == Session::ViewEvent::PlayPressed || e == Session::ViewEvent::ProjectClosing) lose_release(); });
}
TerrainEditing::~TerrainEditing() { s_.remove_view_hook(hook_); }

double TerrainEditing::to_sample_x(double x) const noexcept { return (x - w_.grid.origin_x) * (w_.terrain_block.samples - 1) / w_.grid.cell; }
double TerrainEditing::to_sample_z(double z) const noexcept { return (z - w_.grid.origin_z) * (w_.terrain_block.samples - 1) / w_.grid.cell; }

namespace {
bool terrain_ray(ecs::World& world, const physics::Vec3& from, const physics::Vec3& along, TerrainPoint& out) {
    physics::QueryFilter filter;
    filter.dynamics = filter.kinematics = false;
    physics::Hit first;
    if (!physics::raycast(world, from, along, kReach, first, filter)) return false;
    const auto take = [&](const physics::Hit& h) { out = TerrainPoint{h.point.x, h.point.y, h.point.z, h.chunk}; return true; };
    if (physics::is_terrain_hit(world, first)) return take(first);
    // a building stands before the ground: the brush works on the ground behind it
    for (const physics::Hit& h : physics::raycast_all(world, from, along, kReach, filter)) if (physics::is_terrain_hit(world, h)) return take(h);
    return false;
}
}  // namespace

bool TerrainEditing::point_at(float px, float py, float width, float height, TerrainPoint& out) const {
    if (!(width > 0) || !(height > 0)) return false;
    const Camera& c = s_.camera;
    float right[3], up[3], forward[3];
    camera_axes(c, right, up, forward);
    const float f = (height / 2) / std::tan(c.fov * 3.14159265f / 360);
    const float u = (px - width / 2) / f, v = (height / 2 - py) / f;
    physics::Vec3 d{forward[0] + right[0] * u + up[0] * v, forward[1] + right[1] * u + up[1] * v, forward[2] + right[2] * u + up[2] * v};
    const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    return terrain_ray(world_, physics::Vec3{c.x, c.y, c.z}, physics::Vec3{d.x / l, d.y / l, d.z / l}, out);
}

bool TerrainEditing::ground_height(float x, float z, float& y) const {
    const scene::WorldTerrain& t = w_.terrain_block;
    TerrainPoint p;
    if (!terrain_ray(world_, physics::Vec3{x, static_cast<float>(t.base + t.quantum * 65535.0) + 10, z}, physics::Vec3{0, -1, 0}, p)) return false;
    y = p.y;
    return true;
}

bool TerrainEditing::begin_drag(const TerrainPoint& at, bool inverse, std::string& error, float width) {
    corridor_follow_finish(s_);  // a river's ground written under the stroke would refuse it
    cancel();
    before_frame();  // an edit not shown yet would come over the first dabs
    if (s_.playing()) { error = "terrain edits write chunk files: stop play first"; return false; }
    if (error = s_.edit_refusal(); !error.empty()) return false;
    const OpenDocument* world = s_.document(w_.name);
    if (world == nullptr) { error = "the world document " + w_.name + " is not open"; return false; }
    if (!w_.terrain_block.set) { error = "the world has no terrain block"; return false; }
    const TerrainBrush& b = terrain_brush(s_);
    tr::Brush brush = b.brush;
    if (inverse && (brush == tr::Brush::Raise || brush == tr::Brush::Lower)) brush = brush == tr::Brush::Raise ? tr::Brush::Lower : tr::Brush::Raise;
    if (!terrain_drag_brush(brush)) { error = "no drag paints with " + std::string(name_of(brush)) + ": run terrain." + std::string(name_of(brush)); return false; }
    std::string directory;
    if (!s_.project()->scene_path(w_.name, "", directory, error)) return false;
    if (TerrainUnsaved* kept = terrain_unsaved(s_); kept != nullptr) {
        const std::uint32_t q = w_.terrain_block.samples - 1;
        const std::uint32_t cx = std::min(static_cast<std::uint32_t>(std::clamp(to_sample_x(static_cast<double>(at.x)), 0.0, static_cast<double>(tr::last_sample_x(w_.terrain_block, w_.grid)))) / q, w_.grid.count_x - 1);
        const std::uint32_t cz = std::min(static_cast<std::uint32_t>(std::clamp(to_sample_z(static_cast<double>(at.z)), 0.0, static_cast<double>(tr::last_sample_z(w_.terrain_block, w_.grid)))) / q, w_.grid.count_z - 1);
        const std::string key = w_.grid.key_of(cx, cz);
        std::string chunk_dir, why;
        if (platform::checked_child(s_.project()->resolved_root().get(), platform::join(directory, "chunks"), key, chunk_dir, why) && kept->failed_chunk(chunk_dir, why)) {
            error = "chunk " + key + " has a failed terrain write (" + why + "): undo it, retry, or save copies first";
            return false;
        }
    }
    dab_ = tr::Stroke{};
    dab_.brush = brush;
    dab_.falloff = b.falloff;
    dab_.radius = b.radius;
    dab_.seed = b.seed;
    if (brush == tr::Brush::Noise) { dab_.scale = b.noise_scale; dab_.octaves = b.noise_octaves; }
    const float strength = b.strength[static_cast<std::size_t>(brush)];
    dab_.strength = share(brush) ? std::clamp(strength, 0.0f, 1.0f) : strength / static_cast<float>(kTerrainDabsPerSecond);
    dab_.height = b.height_from_ground || brush != tr::Brush::Flatten ? at.y : b.height;
    dab_.x = grid64(to_sample_x(static_cast<double>(at.x)));
    dab_.z = grid64(to_sample_z(static_cast<double>(at.z)));
    width_ = brush == tr::Brush::Ramp ? 1 : width;
    aim_ = {dab_.x, dab_.z, width_};
    aims_.clear();
    command_ = "terrain." + std::string(name_of(brush));
    if (terrain_quad_brush(brush)) {
        dab_.cut = !inverse;
        dab_.layer = terrain_layer_choice(s_).layer;
        // Shift paints with the layer the drag starts on, which wipes a patch back into the ground beside it
        if (brush == tr::Brush::Paint && inverse && !layer_at(at, dab_.layer, error)) return false;
        quads_ = std::make_unique<tr::LiveQuads>(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
    } else {
        live_ = std::make_unique<tr::LiveStroke>(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
    }
    path_.clear();
    clock_ns_ = platform::monotonic_ns();
    refusal_.clear();
    warned_failed_chunk_ = false;
    if (brush == tr::Brush::Ramp) return true;
    tr::Stroke first = dab_;
    first.radius *= width_;
    if (!add_dab(first)) { error = refusal_; live_.reset(); quads_.reset(); return false; }
    path_.push_back({dab_.x, dab_.z, width_});
    show_live();
    return true;
}

void TerrainEditing::aim(const TerrainPoint& at, float width) {
    const Aim next{grid64(to_sample_x(static_cast<double>(at.x))), grid64(to_sample_z(static_cast<double>(at.z))), width};
    if (dragging() && dab_.brush != tr::Brush::Ramp && (next.x != aim_.x || next.z != aim_.z || next.width != aim_.width)) aims_.push_back(next);
    aim_ = next;
    if (dragging() && dab_.brush == tr::Brush::Ramp) dab_.end_height = at.y;
}

void TerrainEditing::advance(std::uint32_t timed_dabs, bool all) {
    if (!dragging()) return;
    JAGE_PROFILE_ZONE("editor.terrain.drag", "editor");
    if (dab_.brush == tr::Brush::Ramp) {
        if (dab_.end_x == aim_.x && dab_.end_z == aim_.z) return;
        dab_.end_x = aim_.x; dab_.end_z = aim_.z;
        live_->reset();
        path_.clear();
        // the ends lie on the ground as it was, not on the ramp shown over it
        std::string why;
        float h = 0;
        const auto sample = [](double v) { return static_cast<std::uint32_t>(std::max(0.0, std::round(v))); };
        if (live_->height(sample(dab_.end_x), sample(dab_.end_z), h, why)) dab_.end_height = h;
        refusal_.clear();
        if ((dab_.end_x != dab_.x || dab_.end_z != dab_.z) && !failed_chunk_in_dab(dab_, refusal_) && live_->add(dab_, refusal_)) path_.push_back({dab_.x, dab_.z, 1});
        show_live();
        return;
    }
    // the way through every point since the last dab, by its length: a fast circle stays round however few frames it has
    if (aims_.empty()) aims_.push_back({dab_.x, dab_.z, width_});
    double length = 0, x = dab_.x, z = dab_.z;
    float least = width_;
    for (const Aim& a : aims_) { length += std::hypot(a.x - x, a.z - z); x = a.x; z = a.z; least = std::min(least, a.width); }
    const double step = std::max(1.0, static_cast<double>(dab_.radius * least) * (w_.terrain_block.samples - 1) / w_.grid.cell * 0.25);
    const auto travelled = static_cast<std::uint32_t>(std::min(1e6, std::ceil(length / step)));
    const std::uint32_t whole = std::max(timed_dabs, travelled), n = all ? whole : std::min(whole, kMaxDabsPerFrame);
    if (n == 0) { if (width_ == aims_.back().width) aims_.clear(); return; }
    std::size_t leg = 0;
    Aim from{dab_.x, dab_.z, width_};
    double before = 0, leg_length = std::hypot(aims_[0].x - from.x, aims_[0].z - from.z);
    for (std::uint32_t i = 1; i <= n && path_.size() < kMaxDabs; ++i) {
        const double at = length * i / whole;
        while (leg + 1 < aims_.size() && (i == whole || before + leg_length < at)) {
            before += leg_length;
            from = aims_[leg++];
            leg_length = std::hypot(aims_[leg].x - from.x, aims_[leg].z - from.z);
        }
        const Aim& to = aims_[leg];
        const double t = i == whole || leg_length <= 0 ? 1 : std::clamp((at - before) / leg_length, 0.0, 1.0);
        tr::Stroke d = dab_;
        d.x = t == 1 ? to.x : grid64(from.x + (to.x - from.x) * t);
        d.z = t == 1 ? to.z : grid64(from.z + (to.z - from.z) * t);
        width_ = t == 1 ? to.width : from.width + (to.width - from.width) * static_cast<float>(t);
        d.radius = dab_.radius * width_;
        refusal_.clear();
        dab_.x = d.x; dab_.z = d.z;
        if (add_dab(d)) path_.push_back({d.x, d.z, width_});
    }
    if (n == whole || path_.size() >= kMaxDabs) aims_.clear();
    else aims_.erase(aims_.begin(), aims_.begin() + static_cast<std::ptrdiff_t>(leg));
    show_live();
}

bool TerrainEditing::failed_chunk_in_dab(const tr::Stroke& dab, std::string& reason) const {
    const TerrainUnsaved* kept = terrain_unsaved(s_);
    if (kept == nullptr || !kept->has_failures() || s_.project() == nullptr) return false;
    std::string directory, ignored;
    if (!s_.project()->scene_path(w_.name, "", directory, ignored)) return false;
    const std::uint32_t q = w_.terrain_block.samples - 1;
    const double spacing = w_.grid.cell / static_cast<double>(q);
    const double r_samples = spacing > 0.0 ? static_cast<double>(dab.radius) / spacing : 0.0;
    const double pad = r_samples + (dab.brush == tr::Brush::Smooth ? 1.0 : 0.0) + 1e-6;
    const double max_sx = static_cast<double>(tr::last_sample_x(w_.terrain_block, w_.grid));
    const double max_sz = static_cast<double>(tr::last_sample_z(w_.terrain_block, w_.grid));
    const double lo_x = dab.brush == tr::Brush::Ramp ? std::min(dab.x, dab.end_x) : dab.x;
    const double hi_x = dab.brush == tr::Brush::Ramp ? std::max(dab.x, dab.end_x) : dab.x;
    const double lo_z = dab.brush == tr::Brush::Ramp ? std::min(dab.z, dab.end_z) : dab.z;
    const double hi_z = dab.brush == tr::Brush::Ramp ? std::max(dab.z, dab.end_z) : dab.z;
    const std::uint32_t sx0 = core::saturate_cast<std::uint32_t>(std::floor(std::clamp(lo_x - pad, 0.0, max_sx)));
    const std::uint32_t sx1 = core::saturate_cast<std::uint32_t>(std::ceil(std::clamp(hi_x + pad, 0.0, max_sx)));
    const std::uint32_t sz0 = core::saturate_cast<std::uint32_t>(std::floor(std::clamp(lo_z - pad, 0.0, max_sz)));
    const std::uint32_t sz1 = core::saturate_cast<std::uint32_t>(std::ceil(std::clamp(hi_z + pad, 0.0, max_sz)));
    const bool quad = terrain_quad_brush(dab.brush);
    const std::uint32_t cx0 = std::min(!quad && sx0 > 0 && sx0 % q == 0 ? sx0 / q - 1 : sx0 / q, w_.grid.count_x - 1);
    const std::uint32_t cx1 = std::min(sx1 / q, w_.grid.count_x - 1);
    const std::uint32_t cz0 = std::min(!quad && sz0 > 0 && sz0 % q == 0 ? sz0 / q - 1 : sz0 / q, w_.grid.count_z - 1);
    const std::uint32_t cz1 = std::min(sz1 / q, w_.grid.count_z - 1);
    const std::string chunks_dir = platform::join(directory, "chunks");
    for (std::uint32_t cz = cz0; cz <= cz1; ++cz) {
        for (std::uint32_t cx = cx0; cx <= cx1; ++cx) {
            const std::string key = w_.grid.key_of(cx, cz);
            std::string chunk_dir, why;
            if (platform::checked_child(s_.project()->resolved_root().get(), chunks_dir, key, chunk_dir, why) && kept->failed_chunk(chunk_dir, why)) {
                reason = "chunk " + key + " has a failed terrain write (" + why + "): undo it, retry, or save copies first";
                return true;
            }
        }
    }
    return false;
}

bool TerrainEditing::add_dab(const tr::Stroke& dab) {
    if (std::string why; failed_chunk_in_dab(dab, why)) {
        refusal_ = why;
        if (!warned_failed_chunk_) {
            warned_failed_chunk_ = true;
            s_.log(core::Severity::Warning, "editor", "terrain: " + why);
        }
        return false;
    }
    return quads_ != nullptr ? quads_->add(dab, refusal_) : live_->add(dab, refusal_);
}

bool TerrainEditing::layer_at(const TerrainPoint& at, std::uint32_t& layer, std::string& error) const {
    if (read_ == nullptr) {
        std::string directory;
        if (!s_.project()->scene_path(w_.name, "", directory, error)) return false;
        read_ = std::make_unique<tr::LiveQuads>(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
    }
    const double x = std::floor(to_sample_x(static_cast<double>(at.x))), z = std::floor(to_sample_z(static_cast<double>(at.z)));
    const double quads_x = static_cast<double>(w_.grid.count_x) * (w_.terrain_block.samples - 1), quads_z = static_cast<double>(w_.grid.count_z) * (w_.terrain_block.samples - 1);
    if (!(x >= 0) || !(z >= 0) || x > quads_x || z > quads_z) { error = "the point lies beyond the world's grid"; return false; }
    std::uint8_t held = 0;
    if (!read_->layer(static_cast<std::uint32_t>(std::min(x, quads_x - 1)), static_cast<std::uint32_t>(std::min(z, quads_z - 1)), held, error)) return false;
    layer = held;
    return true;
}

void TerrainEditing::show_live() {
    std::string error;
    if (quads_ != nullptr) {
        if (!ground_.show_quads(quads_->take_dirty(), dab_.brush == tr::Brush::Hole, [this](std::uint32_t x, std::uint32_t z, std::uint8_t& v, std::uint16_t& b, std::string& e) { return quads_->quad(x, z, v, e) && quads_->blend(x, z, b, e); }, error))
            s_.log(core::Severity::Warning, "editor", "terrain: " + error);
        return;
    }
    if (!ground_.show(live_->take_dirty(), [this](std::uint32_t x, std::uint32_t z, float& h, std::string& e) { return live_->height(x, z, h, e); }, error))
        s_.log(core::Severity::Warning, "editor", "terrain: " + error);
}

Value TerrainEditing::params() const {
    Object o;
    const auto number = [&](const char* key, double v) { o.emplace_back(key, Value(v)); };
    number("x", path_.front().x);
    number("z", path_.front().z);
    if (path_.front().width != 1) number("width", static_cast<double>(path_.front().width));
    number("radius", static_cast<double>(dab_.radius));
    number("strength", static_cast<double>(dab_.strength));
    o.emplace_back("falloff", Value(std::string(kTerrainFalloffNames[static_cast<std::size_t>(dab_.falloff)])));
    if (dab_.brush == tr::Brush::Flatten || dab_.brush == tr::Brush::Ramp) number("height", static_cast<double>(dab_.height));
    if (dab_.brush == tr::Brush::Ramp) { number("end_x", dab_.end_x); number("end_z", dab_.end_z); number("end_height", static_cast<double>(dab_.end_height)); }
    if (dab_.brush == tr::Brush::Noise) { number("seed", static_cast<double>(dab_.seed)); number("scale", static_cast<double>(dab_.scale)); number("octaves", static_cast<double>(dab_.octaves)); }
    if (terrain_quad_brush(dab_.brush)) number("seed", static_cast<double>(dab_.seed));
    if (dab_.brush == tr::Brush::Paint) number("layer", static_cast<double>(dab_.layer));
    if (dab_.brush == tr::Brush::Hole) o.emplace_back("cut", Value(dab_.cut));
    if (path_.size() > 1) {
        Array path;
        for (std::size_t i = 1; i < path_.size(); ++i) {
            Array at{Value(path_[i].x), Value(path_[i].z)};
            if (path_[i].width != 1) at.emplace_back(static_cast<double>(path_[i].width));
            path.emplace_back(std::move(at));
        }
        o.emplace_back("path", Value(std::move(path)));
    }
    return Value(std::move(o));
}

CommandResult TerrainEditing::end_drag() {
    if (!dragging()) return CommandResult::fail("no terrain drag is running");
    advance(0, true);
    if (path_.empty()) { const std::string why = refusal_; cancel(); return CommandResult::fail(why.empty() ? "the drag painted nothing" : why); }
    const Value p = params();
    std::string error;
    tr::StrokeEdit edit;
    std::int64_t at = platform::monotonic_ns();
    const auto part = [&](std::size_t i) { const std::int64_t now = platform::monotonic_ns(); end_ms_[i] = static_cast<double>(now - at) / 1e6; at = now; };
    if (!(quads_ != nullptr ? quads_->finish(edit, error) : live_->finish(edit, error))) { cancel(); return CommandResult::fail(error); }
    terrain_brush(s_).finished.emplace(core::json::write_line(p), std::move(edit));
    before_frame();
    part(0);
    struct BehindGuard { TerrainUnsaved* k; bool was; ~BehindGuard() { if (k != nullptr) k->behind = was; } };
    TerrainUnsaved* kept = terrain_unsaved(s_);
    const BehindGuard guard{kept, kept != nullptr && std::exchange(kept->behind, true)};
    const CommandResult r = s_.run(command_, p);
    part(1);
    terrain_brush(s_).finished.reset();
    if (!r.ok) { cancel(); return r; }
    if (dab_.brush == tr::Brush::Paint) note_painted_layer(s_, dab_.layer);
    live_.reset();
    quads_.reset();
    read_.reset();
    // the tiles show this drag already, only its packages are due
    (void)s_.take_terrain_edits();
    if (!ground_.keep(world_, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + error);
    part(2);
    return r;
}

void TerrainEditing::follow_corridor(CorridorStep step) { corridor_->ask(std::move(step)); }
bool TerrainEditing::corridor_busy() const noexcept { return corridor_->busy(); }
const CorridorLiveStats& TerrainEditing::corridor_stats() const noexcept { return corridor_->stats(); }
void TerrainEditing::end_corridor() {
    const ShownRect shown[] = {{corridor_->end(), corridor_->showed_quads() ? static_cast<std::uint8_t>(kTerrainSculptEdit | kTerrainPaintEdit) : kTerrainSculptEdit}};
    if (shown[0].rect.empty()) return;
    std::string error;
    if (const std::uint32_t q = w_.terrain_block.samples - 1; corridor_->showed_plants() && w_.cells != nullptr)
        for (std::uint32_t z = shown[0].rect.z0 / q; z <= std::min(shown[0].rect.z1 / q, w_.grid.count_z - 1); ++z)
            for (std::uint32_t x = shown[0].rect.x0 / q; x <= std::min(shown[0].rect.x1 / q, w_.grid.count_x - 1); ++x) w_.cells->reload(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z));
    if (!show_files(shown, error) || !ground_.keep(world_, error)) s_.log(core::Severity::Warning, "editor", "corridor: " + error);
}

void TerrainEditing::settle() {
    if (!due_.empty()) before_frame();
    ground_.catch_up(world_);
    std::string ignored;
    if (TerrainUnsaved* kept = terrain_unsaved(s_); kept != nullptr) (void)kept->settle(w_.name, ignored);
}

void TerrainEditing::lose_release() {
    TerrainOutline& o = terrain_brush(s_).outline;
    if (std::exchange(o.pressed, false) && o.lasso) (void)outline_close();
    terrain_brush(s_).copy.handle = GizmoHandle::None;
    if (dragging()) (void)end_drag();
}

bool TerrainEditing::show_files(std::span<const ShownRect> rects, std::string& error) {
    if (s_.document(w_.name) == nullptr || s_.project() == nullptr) return true;
    std::string directory;
    if (!s_.project()->scene_path(w_.name, "", directory, error)) return false;
    tr::LiveStroke disk(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
    tr::LiveQuads disk_quads(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
    const std::uint32_t q = w_.terrain_block.samples - 1;
    for (const ShownRect& r : rects) {
        if (r.rect.empty()) continue;
        // a rectangle merged from samples and quads may end one past the last quad
        const tr::GlobalRect quads{r.rect.x0, r.rect.z0, std::min(r.rect.x1, w_.grid.count_x * q - 1), std::min(r.rect.z1, w_.grid.count_z * q - 1)};
        if ((r.layers & (kTerrainPaintEdit | kTerrainHoleEdit)) != 0 &&
            !ground_.show_quads(quads, (r.layers & kTerrainHoleEdit) != 0, [&](std::uint32_t x, std::uint32_t z, std::uint8_t& v, std::uint16_t& b, std::string& why) { return disk_quads.quad(x, z, v, why) && disk_quads.blend(x, z, b, why); }, error)) return false;
        if ((r.layers & kTerrainSculptEdit) != 0 && !ground_.show(r.rect, [&](std::uint32_t x, std::uint32_t z, float& h, std::string& why) { return disk.height(x, z, h, why); }, error)) return false;
    }
    return true;
}

void TerrainEditing::cancel() {
    if (!dragging()) return;
    // the files, not what the drag read at its start: another client may have edited them since
    const bool quads = quads_ != nullptr;
    const ShownRect touched[] = {{quads ? quads_->touched() : live_->touched(), !quads ? kTerrainSculptEdit : dab_.brush == tr::Brush::Hole ? kTerrainHoleEdit : kTerrainPaintEdit}};
    live_.reset();
    quads_.reset();
    path_.clear();
    std::string error;
    if (!show_files(touched, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + error);
    if (!ground_.keep(world_, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + error);
}

void TerrainEditing::drape(TerrainRing& ring, bool closed) const {
    ring.drape.clear();
    const std::size_t n = ring.points.size(), edges = n < 2 ? 0 : closed ? n : n - 1;
    const double spacing = w_.grid.cell / (w_.terrain_block.samples - 1);
    const auto put = [&](double x, double z) {
        TerrainPoint p;
        p.x = static_cast<float>(w_.grid.origin_x + x * spacing);
        p.z = static_cast<float>(w_.grid.origin_z + z * spacing);
        if (!ground_height(p.x, p.z, p.y)) p.y = ring.drape.empty() ? 0 : ring.drape.back().y;
        ring.drape.push_back(p);
    };
    if (n != 0) put(ring.points[0][0], ring.points[0][1]);
    for (std::size_t i = 0; i < edges; ++i) {
        const std::array<double, 2>&a = ring.points[i], &b = ring.points[(i + 1) % n];
        const double length = std::hypot(b[0] - a[0], b[1] - a[1]) * spacing;
        const int steps = std::clamp(static_cast<int>(length / 4), 1, 64);
        for (int k = 1; k <= steps; ++k) put(a[0] + (b[0] - a[0]) * k / steps, a[1] + (b[1] - a[1]) * k / steps);
    }
}

tr::Polygon outline_polygon(const TerrainOutline& o) {
    tr::Polygon p;
    const auto ring = [](const TerrainRing& r) { std::vector<tr::Point2> out; for (const auto& c : r.points) out.push_back(tr::Point2{c[0], c[1]}); return out; };
    if (!o.rings.empty()) p.outline = ring(o.rings.front());
    for (std::size_t i = 1; i < o.rings.size(); ++i) p.holes.push_back(ring(o.rings[i]));
    p.falloff_in = o.falloff_in;
    p.falloff_out = o.falloff_out;
    return p;
}

namespace {
// Ramer, Douglas and Peucker: the corners of an open line further than `tolerance` from the line through their neighbours kept.
void keep_corners(const std::vector<std::array<double, 2>>& p, std::size_t a, std::size_t b, double tolerance, std::vector<bool>& keep) {
    if (b <= a + 1) return;
    const double dx = p[b][0] - p[a][0], dz = p[b][1] - p[a][1], l2 = dx * dx + dz * dz;
    double worst = -1;
    std::size_t at = a;
    for (std::size_t i = a + 1; i < b; ++i) {
        const double t = l2 > 0 ? std::clamp(((p[i][0] - p[a][0]) * dx + (p[i][1] - p[a][1]) * dz) / l2, 0.0, 1.0) : 0;
        const double d = std::hypot(p[i][0] - p[a][0] - dx * t, p[i][1] - p[a][1] - dz * t);
        if (d > worst) { worst = d; at = i; }
    }
    if (worst <= tolerance) return;
    keep[at] = true;
    keep_corners(p, a, at, tolerance, keep);
    keep_corners(p, at, b, tolerance, keep);
}
std::vector<std::array<double, 2>> simplified(const std::vector<std::array<double, 2>>& p, std::size_t most) {
    std::vector<std::array<double, 2>> out = p;
    for (double tolerance = 0.5; out.size() > most; tolerance *= 1.5) {
        std::vector<bool> keep(p.size(), false);
        keep.front() = keep.back() = true;
        keep_corners(p, 0, p.size() - 1, tolerance, keep);
        out.clear();
        for (std::size_t i = 0; i < p.size(); ++i) if (keep[i]) out.push_back(p[i]);
    }
    return out;
}
}  // namespace

void TerrainEditing::check_outline() {
    TerrainOutline& o = terrain_brush(s_).outline;
    o.issue.clear();
    o.issue_ring = o.issue_edge = -1;
    if (o.rings.empty()) return;
    tr::PolygonIssue issue;
    if (tr::check_polygon(outline_polygon(o), issue)) return;
    o.issue = issue.message;
    o.issue_ring = issue.ring + 1;
    o.issue_edge = issue.edge;
}

void TerrainEditing::outline_add(const TerrainPoint& at) {
    TerrainOutline& o = terrain_brush(s_).outline;
    const std::array<double, 2> p{grid64(to_sample_x(static_cast<double>(at.x))), grid64(to_sample_z(static_cast<double>(at.z)))};
    if (!o.open.points.empty() && o.open.points.back() == p) return;
    o.open.points.push_back(p);
    drape(o.open, false);
    s_.touch("tool");
}

bool TerrainEditing::outline_close() {
    TerrainOutline& o = terrain_brush(s_).outline;
    if (o.open.points.size() < 3 || o.rings.size() > tr::kMaxPolygonHoles) return false;
    TerrainRing ring;
    ring.points = simplified(o.open.points, tr::kMaxPolygonPoints);
    if (ring.points.size() > 3 && ring.points.front() == ring.points.back()) ring.points.pop_back();
    drape(ring, true);
    o.rings.push_back(std::move(ring));
    o.open = {};
    check_outline();
    s_.touch("tool");
    return true;
}

void TerrainEditing::outline_back() {
    TerrainOutline& o = terrain_brush(s_).outline;
    if (o.open.points.empty()) {
        if (o.rings.empty()) return;
        o.open = std::move(o.rings.back());
        o.rings.pop_back();
        check_outline();
    } else {
        o.open.points.pop_back();
    }
    drape(o.open, false);
    s_.touch("tool");
}

void TerrainEditing::outline_drop_open() {
    terrain_brush(s_).outline.open = {};
    s_.touch("tool");
}

void TerrainEditing::outline_clear() {
    TerrainOutline& o = terrain_brush(s_).outline;
    o.rings.clear();
    o.open = {};
    check_outline();
    s_.touch("tool");
}

bool TerrainEditing::outline_set(std::vector<std::vector<std::array<double, 2>>> rings, std::string& error) {
    TerrainOutline& o = terrain_brush(s_).outline;
    std::vector<TerrainRing> fresh;
    for (std::vector<std::array<double, 2>>& r : rings) {
        TerrainRing ring;
        ring.points = std::move(r);
        drape(ring, true);
        fresh.push_back(std::move(ring));
    }
    std::swap(o.rings, fresh);
    check_outline();
    if (!o.issue.empty()) { error = o.issue; std::swap(o.rings, fresh); check_outline(); return false; }
    o.open = {};
    s_.touch("tool");
    return true;
}

CommandResult TerrainEditing::outline_apply() {
    TerrainBrush& b = terrain_brush(s_);
    TerrainOutline& o = b.outline;
    if (!o.open.points.empty() && !outline_close()) return CommandResult::fail("the open ring needs at least 3 corners");
    if (o.rings.empty()) return CommandResult::fail("no outline is drawn");
    if (!o.issue.empty()) return CommandResult::fail(o.issue);
    if (b.brush == tr::Brush::Ramp) return CommandResult::fail("a region ramps with flatten and the plane through its outline");
    if (!terrain_drag_brush(b.brush) || b.brush == tr::Brush::Paint || b.brush == tr::Brush::Hole) return CommandResult::fail("no region paints with " + std::string(name_of(b.brush)));
    const tr::Polygon polygon = outline_polygon(o);
    const auto ring = [](const std::vector<tr::Point2>& r) { Array a; for (const tr::Point2& p : r) a.emplace_back(Value(Array{Value(p.x), Value(p.z)})); return Value(std::move(a)); };
    Array holes;
    for (const std::vector<tr::Point2>& h : polygon.holes) holes.push_back(ring(h));
    Object p;
    p.emplace_back("region", Value(Object{{"outline", ring(polygon.outline)}, {"holes", Value(std::move(holes))}, {"falloff_in", Value(static_cast<double>(o.falloff_in))}, {"falloff_out", Value(static_cast<double>(o.falloff_out))}}));
    p.emplace_back("strength", Value(static_cast<double>(b.brush == tr::Brush::Flatten || b.brush == tr::Brush::Restore ? 1.0f : b.strength[static_cast<std::size_t>(b.brush)])));
    p.emplace_back("falloff", Value(std::string(kTerrainFalloffNames[static_cast<std::size_t>(b.falloff)])));
    if (b.brush == tr::Brush::Smooth) p.emplace_back("passes", Value(static_cast<std::int64_t>(o.passes)));
    if (b.brush == tr::Brush::Noise) {
        p.emplace_back("seed", Value(static_cast<std::int64_t>(b.seed)));
        p.emplace_back("scale", Value(static_cast<double>(b.noise_scale)));
        p.emplace_back("octaves", Value(static_cast<std::int64_t>(b.noise_octaves)));
    }
    if (b.brush == tr::Brush::Flatten) {
        static constexpr const char* kModes[] = {"both", "cut", "fill"};
        p.emplace_back("mode", Value(std::string(kModes[static_cast<std::size_t>(o.mode)])));
        if (!o.plane && !b.height_from_ground) {
            p.emplace_back("height", Value(static_cast<double>(b.height)));
        } else {
            // the ground under the corners: its mean, or the plane closest to it
            const double spacing = w_.grid.cell / (w_.terrain_block.samples - 1);
            std::string directory, error;
            if (!s_.project()->scene_path(w_.name, "", directory, error)) return CommandResult::fail(error);
            tr::LiveStroke disk(directory, w_.terrain_block, w_.grid, s_.project()->resolved_root());
            std::vector<std::array<double, 3>> at;
            double mx = 0, mz = 0, mh = 0;
            for (const tr::Point2& c : polygon.outline) {
                float h = 0;
                const auto near = [](double v, std::uint32_t last) { return static_cast<std::uint32_t>(std::clamp(std::round(v), 0.0, static_cast<double>(last))); };
                if (!disk.height(near(c.x, tr::last_sample_x(w_.terrain_block, w_.grid)), near(c.z, tr::last_sample_z(w_.terrain_block, w_.grid)), h, error)) return CommandResult::fail(error);
                at.push_back({c.x, c.z, static_cast<double>(h)});
                mx += c.x; mz += c.z; mh += static_cast<double>(h);
            }
            const double n = static_cast<double>(at.size());
            mx = grid64(mx / n); mz = grid64(mz / n); mh /= n;
            if (!o.plane) {
                p.emplace_back("height", Value(static_cast<double>(static_cast<float>(mh))));
            } else {
                double xx = 0, xz = 0, zz = 0, xh = 0, zh = 0;
                for (const std::array<double, 3>& c : at) {
                    const double x = (c[0] - mx) * spacing, z = (c[1] - mz) * spacing, h = c[2] - mh;
                    xx += x * x; xz += x * z; zz += z * z; xh += x * h; zh += z * h;
                }
                const double det = xx * zz - xz * xz;
                if (!(std::abs(det) > 1e-9)) return CommandResult::fail("the outline's corners span no plane");
                const auto number = [](double v) { return Value(static_cast<double>(static_cast<float>(v))); };
                p.emplace_back("plane", Value(Object{{"x", Value(mx)}, {"z", Value(mz)}, {"height", number(mh)}, {"slope_x", number((xh * zz - zh * xz) / det)}, {"slope_z", number((zh * xx - xh * xz) / det)}}));
            }
        }
    }
    struct BehindGuard { TerrainUnsaved* k; bool was; ~BehindGuard() { if (k != nullptr) k->behind = was; } };
    TerrainUnsaved* kept = terrain_unsaved(s_);
    const BehindGuard guard{kept, kept != nullptr && std::exchange(kept->behind, true)};
    const CommandResult r = s_.run("terrain." + std::string(name_of(b.brush)), Value(std::move(p)));
    if (!r.ok) return r;
    before_frame();
    ground_.catch_up(world_);
    drape_again();
    return r;
}

void TerrainEditing::drape_again() {
    drape_due_ = false;
    for (TerrainRing& ring : terrain_brush(s_).outline.rings) drape(ring, true);
    copy_place();
    s_.touch("tool");
}

bool TerrainEditing::copy_enter(std::string& error) {
    TerrainBrush& b = terrain_brush(s_);
    TerrainOutline& o = b.outline;
    TerrainCopyMode& c = b.copy;
    if (c.active) return true;
    if (!o.open.points.empty() && !outline_close()) { error = "the open ring needs at least 3 corners"; return false; }
    if (o.rings.empty()) { error = "no outline is drawn: it is the source of a copy"; return false; }
    if (!o.issue.empty()) { error = o.issue; return false; }
    tr::CopySpec spec = c.spec;
    spec.polygon = outline_polygon(o);
    spec.polygon.falloff_in = spec.polygon.falloff_out = 0;
    spec.angle = 0;
    spec.scale = 1;
    spec.height_offset = 0;
    tr::CopyTransform pose;
    if (!tr::check_copy(w_.terrain_block, w_.grid, spec, pose, error)) return false;
    c.spec = spec;
    c.spec.polygon = {};
    c.spec.target_x = pose.src_x;
    c.spec.target_z = pose.src_z;
    c.active = true;
    o.pressed = false;
    c.hot = c.handle = GizmoHandle::None;
    copy_place();
    s_.touch("tool");
    return true;
}

void TerrainEditing::copy_back() {
    TerrainCopyMode& c = terrain_brush(s_).copy;
    if (c.handle == GizmoHandle::None) { copy_leave(); return; }
    c.handle = GizmoHandle::None;
    c.spec = c.from;
    copy_place();
    s_.touch("tool");
}

void TerrainEditing::copy_leave() {
    TerrainCopyMode& c = terrain_brush(s_).copy;
    if (!std::exchange(c.active, false)) return;
    c.hot = c.handle = GizmoHandle::None;
    c.preview.clear();
    c.issue.clear();
    s_.touch("tool");
}

void TerrainEditing::copy_place() {
    TerrainBrush& b = terrain_brush(s_);
    TerrainCopyMode& c = b.copy;
    c.preview.clear();
    c.issue.clear();
    if (!c.active) return;
    tr::CopySpec spec = c.spec;
    spec.polygon = outline_polygon(b.outline);
    spec.polygon.falloff_in = spec.polygon.falloff_out = 0;
    tr::CopyTransform pose;
    if (b.outline.rings.empty()) { c.issue = "no outline is drawn: it is the source of a copy"; return; }
    if (!tr::check_copy(w_.terrain_block, w_.grid, spec, pose, c.issue)) return;
    const tr::Point2 at = tr::copy_target_on_samples(pose);
    c.spec.target_x = pose.dst_x = at.x;
    c.spec.target_z = pose.dst_z = at.z;
    std::vector<std::vector<tr::Point2>> rings = std::move(spec.polygon.holes);
    rings.insert(rings.begin(), std::move(spec.polygon.outline));
    for (const std::vector<tr::Point2>& r : rings) {
        TerrainRing ring;
        for (const tr::Point2& p : tr::copied_ring(pose, r)) ring.points.push_back({p.x, p.z});
        drape(ring, true);
        c.preview.push_back(std::move(ring));
    }
}

GizmoFrame TerrainEditing::copy_gizmo(float height) const {
    const TerrainCopyMode& c = terrain_brush(s_).copy;
    if (!c.active || c.preview.empty()) return {};
    const double spacing = w_.grid.cell / (w_.terrain_block.samples - 1);
    float at[3] = {static_cast<float>(w_.grid.origin_x + c.spec.target_x * spacing), 0, static_cast<float>(w_.grid.origin_z + c.spec.target_z * spacing)};
    if (!ground_height(at[0], at[2], at[1])) at[1] = c.preview.front().drape.empty() ? 0 : c.preview.front().drape.front().y;
    at[1] += c.spec.height_offset;
    GizmoFrame f = gizmo_frame_at(s_, at, nullptr, height);
    f.ground = true;
    return f;
}

bool TerrainEditing::copy_pointer(std::string_view kind, float x, float y, float width, float height, bool toggle_snap) {
    TerrainCopyMode& c = terrain_brush(s_).copy;
    if (kind == "down") {
        const GizmoFrame f = copy_gizmo(height);
        c.handle = c.hot = gizmo_pick(s_, f, width, height, x, y);
        c.frame = f;
        c.from = c.spec;
        c.x0 = x; c.y0 = y;
        return c.handle != GizmoHandle::None;
    }
    if (c.handle == GizmoHandle::None) {
        if (kind == "move") c.hot = gizmo_pick(s_, copy_gizmo(height), width, height, x, y);
        return false;
    }
    std::string ignored;  // a view along the plane or the ring keeps the pose it has
    const bool snap = s_.snap.enabled != toggle_snap;
    if (c.handle == GizmoHandle::RotateY) {
        // the gizmo turns about +y, the copy from +x towards +z
        if (float turned = 0; gizmo_turn(s_, c.frame, c.handle, width, height, c.x0, c.y0, x, y, snap, turned, ignored)) c.spec.angle = std::remainder(c.from.angle - static_cast<double>(turned), 360.0);
    } else if (float by[3] = {0, 0, 0}; gizmo_move(s_, c.frame, c.handle, width, height, c.x0, c.y0, x, y, snap, by, ignored)) {
        const double spacing = w_.grid.cell / (w_.terrain_block.samples - 1);
        c.spec.target_x = c.from.target_x + static_cast<double>(by[0]) / spacing;
        c.spec.target_z = c.from.target_z + static_cast<double>(by[2]) / spacing;
        if (c.handle == GizmoHandle::MoveY) { c.spec.height_offset = c.from.height_offset + by[1]; c.spec.fit_edge = false; }
    }
    copy_place();
    if (kind != "up") return true;
    c.handle = GizmoHandle::None;
    s_.touch("tool");
    return true;
}

void TerrainEditing::copy_landed() {
    before_frame();
    ground_.catch_up(world_);
    drape_again();
}

void TerrainEditing::before_frame(core::FrameBudget* budget) {
    constexpr std::size_t kAtOnce = 16;  // tiles: what a brush changes is there with its frame
    constexpr int kPatience = 8;         // frames without a budget left
    const std::vector<TerrainTileEdit> edits = s_.take_terrain_edits();
    due_.insert(due_.end(), edits.begin(), edits.end());
    if (due_.empty()) return;
    if (!edits.empty()) read_.reset();
    const bool spread = budget != nullptr && !dragging() && due_.size() > kAtOnce;
    if (spread && budget->spent() && ++due_waited_ < kPatience) return;
    due_waited_ = 0;
    std::string error;
    std::vector<ShownRect> rects;
    const auto take = [&](const TerrainTileEdit& e) {
        if (e.x0 >= e.x1 || e.z0 >= e.z1) return;
        const std::uint32_t q = w_.terrain_block.samples - 1, gx = e.chunk % w_.grid.count_x * q, gz = e.chunk / w_.grid.count_x * q;
        rects.push_back({tr::GlobalRect{gx + e.x0, gz + e.z0, gx + e.x1 - 1, gz + e.z1 - 1}, e.layers});
    };
    std::optional<core::FrameBudget::Use> used;
    if (!spread) {
        for (const TerrainTileEdit& e : due_) take(e);
        due_.clear();
        if (!show_files(rects, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + error);
    } else {
        used.emplace(*budget);
        const auto away = [&](const TerrainTileEdit& e) {
            const double x = w_.grid.origin_x + (e.chunk % w_.grid.count_x + 0.5) * w_.grid.cell - static_cast<double>(s_.camera.x), z = w_.grid.origin_z + (e.chunk / w_.grid.count_x + 0.5) * w_.grid.cell - static_cast<double>(s_.camera.z);
            return x * x + z * z;
        };
        const std::int64_t began = platform::monotonic_ns();
        do {  // the chunk nearest to the camera as it stands now, with all its layers; the packages take about as long again
            rects.clear();
            const std::uint32_t chunk = std::min_element(due_.begin(), due_.end(), [&](const TerrainTileEdit& a, const TerrainTileEdit& b) { return away(a) < away(b); })->chunk;
            const auto its = std::partition(due_.begin(), due_.end(), [&](const TerrainTileEdit& e) { return e.chunk != chunk; });
            std::for_each(its, due_.end(), take);
            due_.erase(its, due_.end());
            if (!show_files(rects, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + std::exchange(error, {}));
        } while (!due_.empty() && platform::monotonic_ns() - began < spread_ns);
    }
    drape_due_ = !terrain_brush(s_).outline.rings.empty();
    if (!dragging()) { if (!ground_.keep(world_, error)) s_.log(core::Severity::Warning, "editor", "terrain: " + error); return; }
    // a drag that runs stays on top of what came in
    const bool ok = quads_ != nullptr ? ground_.show_quads(quads_->touched(), dab_.brush == tr::Brush::Hole, [this](std::uint32_t x, std::uint32_t z, std::uint8_t& v, std::uint16_t& b, std::string& e) { return quads_->quad(x, z, v, e) && quads_->blend(x, z, b, e); }, error)
                                      : ground_.show(live_->touched(), [this](std::uint32_t x, std::uint32_t z, float& h, std::string& e) { return live_->height(x, z, h, e); }, error);
    if (!ok) s_.log(core::Severity::Warning, "editor", "terrain: " + error);
}

void TerrainEditing::frame() {
    if (dragging()) {
        const std::int64_t now = platform::monotonic_ns();
        const auto due = static_cast<std::int64_t>(static_cast<double>(now - clock_ns_) * kTerrainDabsPerSecond / 1e9);
        clock_ns_ += static_cast<std::int64_t>(static_cast<double>(due) * 1e9 / kTerrainDabsPerSecond);
        advance(static_cast<std::uint32_t>(std::clamp<std::int64_t>(due, 0, 4)));
    }
    std::string error;
    corridor_->frame(ground_, w_.cells != nullptr ? w_.cells->cells.get() : nullptr, error);
    if (!error.empty()) s_.log(core::Severity::Warning, "editor", "corridor: " + error);
    ground_.frame(world_);
    if (drape_due_ && due_.empty() && ground_.settled()) drape_again();
}

}  // namespace jage::editor
