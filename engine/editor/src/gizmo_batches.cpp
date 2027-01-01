#include "gizmo_batches.hpp"
#include "in_document.hpp"
#include "scene_2d_overlay.hpp"
#include "jage/editor/scene_handles.hpp"
#include "jage/editor/commands.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <numbers>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor {
namespace {
using Point = schema::Vec3;
std::atomic<std::uint64_t> next_geometry{1};
std::uint32_t pack(ui::Color c) {
    auto byte = [](float x) { return static_cast<std::uint32_t>(std::clamp(x, 0.0f, 1.0f) * 255 + 0.5f); };
    return byte(c.r) | byte(c.g) << 8 | byte(c.b) << 16 | byte(c.a) << 24;
}
std::uint8_t flags_of(Session& s, const scene::Document& doc, scene::LocalId id, const std::unordered_set<std::uint32_t>& selection) {
    if (!id.valid()) return GizmoVisible;
    if (!s.playing() && mark_of(s.edit_marks.hidden, doc, id) != Mark::None) return 0;
    std::uint8_t result = GizmoVisible;
    if (selection.contains(id.value)) result |= GizmoSelected;
    if (!s.playing() && mark_of(s.edit_marks.locked, doc, id) != Mark::None) result |= GizmoLocked;
    return result;
}
float squared(Point a) { return a.x*a.x + a.y*a.y + a.z*a.z; }
}  // namespace

ui::Color gizmo_color(std::uint32_t rgba) {
    auto channel = [rgba](int shift) { return static_cast<float>((rgba >> shift) & 255) / 255; };
    return ui::Color::rgba(channel(0), channel(8), channel(16), channel(24));
}

void GizmoBatch::clear() {
    primitives.clear();
    instances.clear();
    text.clear();
    labels = false;
    revision = next_geometry.fetch_add(1, std::memory_order_relaxed);
}

void GizmoBatch::bounds() {
    culled = pickable = labels = framed = false;
    lines = faces = 0;
    for (auto& i : instances) i.radius = i.padding = 0;
    for (const GizmoPrimitive& p : primitives) {
        auto& i = instances[p.row];
        float radius = squared(p.a);
        if (p.kind == GizmoKind::Line || p.kind == GizmoKind::Triangle) radius = std::max(radius, squared(p.b));
        if (p.kind == GizmoKind::Triangle) radius = std::max(radius, squared(p.c));
        i.radius = std::max(i.radius, radius);
        i.padding = std::max(i.padding, p.kind == GizmoKind::Line ? p.width * 0.5f + 1 : 16.0f);
        lines += p.kind == GizmoKind::Line;
        faces += p.kind == GizmoKind::Triangle;
        pickable |= p.pickable != 0;
        labels |= p.kind == GizmoKind::Label;
        framed |= p.kind == GizmoKind::Marker && p.b.z == 0 && (i.flags & GizmoSelected);
    }
    for (auto& i : instances) i.radius = std::sqrt(i.radius);
    if (lines && lines < primitives.size())
        std::stable_partition(primitives.begin(), primitives.end(), [](const auto& p) { return p.kind == GizmoKind::Line; });
    if (faces && lines + faces < primitives.size())
        std::stable_partition(primitives.begin() + lines, primitives.end(), [](const auto& p) { return p.kind == GizmoKind::Triangle; });
}

void GizmoBatch::cull(const Camera& camera, float width, float height) {
    const std::array<float, 10> key{camera.x, camera.y, camera.z, camera.yaw, camera.pitch, camera.fov, camera.ortho_size,
                                    camera.orthographic ? 1.0f : 0.0f, width, height};
    if (culled && key == view) return;
    view = key;
    culled = true;
    float x[3], y[3], z[3], eye[3];
    camera_axes(camera, x, y, z);
    camera_render_eye(camera, eye);
    const float h = camera.orthographic ? camera.ortho_size : std::tan(camera.fov * std::numbers::pi_v<float> / 360);
    const float w = h * width / height;
    const float rx = camera.orthographic ? 1 : std::sqrt(1+w*w), ry = camera.orthographic ? 1 : std::sqrt(1+h*h);
    for (auto& i : instances) {
        i.visible = (i.flags & GizmoVisible) != 0;
        if (!i.visible || (i.flags & GizmoSelected) != 0) continue;
        const float* m = i.world.m;
        const Point d{m[12]-eye[0], m[13]-eye[1], m[14]-eye[2]};
        auto dot = [&](const float* axis) { return d.x*axis[0] + d.y*axis[1] + d.z*axis[2]; };
        const float depth = dot(z);
        const float size = camera.orthographic ? 1 : std::max(0.0f, depth);
        const float radius = i.radius * std::sqrt(squared({m[0],m[1],m[2]}) + squared({m[4],m[5],m[6]}) + squared({m[8],m[9],m[10]}));
        const float pad = i.padding * 2*h*size / height;
        const Point delta{m[12]-camera.x, m[13]-camera.y, m[14]-camera.z};
        i.visible = depth + radius >= 0.05f && depth - radius <= 5000 && std::abs(dot(x)) <= w*size + rx*radius + pad &&
                    std::abs(dot(y)) <= h*size + ry*radius + pad &&
                    (max_distance <= 0 || squared(delta) <= (max_distance+radius)*(max_distance+radius));
    }
}

void GizmoRecorder::begin(scene::LocalId owner, std::string_view component) {
    id = owner;
    type = component;
    row = UINT32_MAX;
}

void GizmoRecorder::add(GizmoKind kind, Point a, Point b, Point c, float width, ui::Color color, std::uint32_t first, std::uint32_t size) {
    if (row == UINT32_MAX) {
        float origin[3]{};
        if (id.valid()) entity_position(s, doc, id, origin);
        row = static_cast<std::uint32_t>(batch.instances.size());
        batch.instances.push_back({scene::Mat4::translation(origin[0], origin[1], origin[2]), id, 0, type, flags_of(s, doc, id, selection)});
    }
    const auto& instance = batch.instances[row];
    const auto local = [&](Point p) { return Point{p.x-instance.world.m[12], p.y-instance.world.m[13], p.z-instance.world.m[14]}; };
    if (kind == GizmoKind::Line || kind == GizmoKind::Triangle) b = local(b);
    if (kind == GizmoKind::Triangle) c = local(c);
    const bool pick = id.valid() && kind != GizmoKind::Outline && (instance.flags & GizmoLocked) == 0;
    batch.primitives.push_back({local(a), width, b, pack(color), c, row, kind, pick ? 1u : 0u, first, size});
}

namespace {
struct ChunkBatch : GizmoBatch {
    std::vector<std::uint8_t> flags;
    bool invalid = false;
    std::uint64_t stamp = 0, enabled = 0, unit = 0, matrices = 0, seen = 0;
    bool build(const GizmoDrawer& drawer_fn, const GizmoChunk& input) {
        drawer = drawer_fn.name;
        transient = drawer_fn.volatile_inputs;
        max_distance = drawer_fn.max_distance;
        revision = next_geometry.fetch_add(1, std::memory_order_relaxed);
        labels = false;
        primitives.resize(std::max<std::size_t>(primitives.size(), input.count * 12));
        for (int attempt = 0; attempt < 2; ++attempt) {
            GizmoWriter w{primitives.data(), text.data(), static_cast<std::uint32_t>(primitives.size()), static_cast<std::uint32_t>(text.size())};
            drawer_fn.draw(input, w);
            if (w.count > 1048576 || w.used > 4194304) return false;
            primitives.resize(w.count);
            text.resize(w.used);
            if (!w.fits()) continue;
            for (const auto& p : primitives) {
                if (p.row >= input.count || p.pickable > 1 || (p.kind == GizmoKind::Outline || p.kind > GizmoKind::Box) || !std::isfinite(p.width) || p.width <= 0 ||
                    !std::isfinite(squared(p.a) + squared(p.b) + squared(p.c)) ||
                    ((p.kind == GizmoKind::Label || p.kind >= GizmoKind::Point) && (p.first > w.used || p.size > w.used - p.first || p.size == 0)) ||
                    ((p.kind == GizmoKind::Label || p.kind >= GizmoKind::Point) && !core::valid_utf8(label(p))) ||
                    (p.kind >= GizmoKind::Axis && std::abs(squared(p.c) - 1) > 0.001f) ||
                    ((p.kind == GizmoKind::Diamond || p.kind == GizmoKind::Marker) && (p.b.x < 0 || p.b.y < p.b.x)) ||
                    (p.kind == GizmoKind::Icon && (p.first == 0 || p.first > static_cast<std::uint32_t>(GizmoIcon::Effect)))) return false;
            }
            bounds();
            return true;
        }
        return false;
    }
};

struct DrawerCache {
    std::unique_ptr<ecs::Query> query;
    bool reported = false;
    std::uint64_t world_id = 0;
    std::unordered_map<std::uint64_t, ChunkBatch> chunks;
};
struct GizmoState final : CommandState {
    GizmoBatches frame;
    GizmoBatch fixed, wires, live;
    std::map<std::string_view, DrawerCache> caches;
    std::vector<GizmoDrawer> unit_drawers;
    std::unordered_map<std::uint64_t, scene::LocalId> streamed_ids;
    scene::TransformSystem transforms;
    std::uint64_t serial = 0, revision = 0, marks = 0, helpers = 0, view_overlays = 0, project = 0, shown = 0;
    const scene::Document* doc = nullptr;
    std::vector<scene::LocalId> selection;
    std::unordered_set<std::uint32_t> selected;
    bool icons = false, follows = false, overlays = false, mode_2d = false;
    float near_x = 0, near_z = 0;
};

void run_drawer(Session& s, const scene::Document& doc, ecs::World& world, GizmoState& state, const GizmoDrawer& drawer, bool changed) {
    if (drawer.failed && *drawer.failed) return;
    const auto first = state.frame.drawn.size();
    auto& cache = state.caches[drawer.name];
    const auto type = core::fnv1a64(drawer.component);
    if (cache.world_id != world.id()) {
        cache.chunks.clear();
        cache.query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{type}});
        cache.world_id = world.id();
    }
    auto* mirror = find_edit_mirror(s);
    const bool edit = mirror && mirror->world() == &world;
    const bool streamed = !edit && !s.playing() && scene_view(s).streamed();
    if (streamed && state.streamed_ids.empty()) {
        for (const auto id : doc.all()) state.streamed_ids.emplace(doc.find(id)->stable, id);
    }
    bool invalid = false;
    for (const auto& chunk : cache.query->chunks()) {
        auto& batch = cache.chunks[chunk.chunk_serial()];
        batch.seen = state.serial;
        const auto stamp = chunk.write_stamp(type), enabled = chunk.enabled_stamp();
        const auto transforms = chunk.write_stamp(ecs::type_id<scene::LocalToWorld>());
        const bool structure = enabled != batch.enabled || chunk.count != batch.instances.size();
        bool rebuild = structure || stamp != batch.stamp || drawer.unit != batch.unit || drawer.volatile_inputs;
        if (changed || structure || stamp != batch.stamp || s.playing()) {
            batch.instances.resize(chunk.count);
            batch.flags.resize(chunk.count);
            const auto entities = chunk.entities();
            const auto stable = chunk.get_read<ecs::StableId>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                auto& row = batch.instances[i];
                row.entity = entities[i].id();
                row.type = drawer.component;
                row.stable = stable.empty() ? 0 : stable[i].value;
                if (streamed) {
                    const auto it = state.streamed_ids.find(row.stable);
                    row.id = it == state.streamed_ids.end() ? scene::LocalId{} : it->second;
                } else row.id = edit ? mirror->owner_of(row.entity) : scene_view(s).owner_of(row.entity);
                row.flags = chunk.matches(i) ? flags_of(s, doc, row.id, state.selected) : 0;
                if (streamed && !row.id.valid() && row.stable) {
                    if (s.edit_marks.hidden.contains(row.stable)) row.flags = 0;
                    if (s.edit_marks.locked.contains(row.stable)) row.flags |= GizmoLocked;
                }
                rebuild |= batch.flags[i] != row.flags;
                batch.flags[i] = row.flags;
            }
        }
        if (rebuild) {
            const auto column = static_cast<std::size_t>(chunk.archetype->column_index(type));
            batch.invalid = !batch.build(drawer, {chunk.column_read(type), batch.flags.data(), chunk.count, chunk.archetype->columns()[column].size, drawer.context});
            if (drawer.failed && *drawer.failed) {
                state.frame.drawn.resize(first);
                cache.chunks.clear();
                return;
            }
            if (batch.invalid) {
                batch.primitives.clear();
                batch.text.clear();
            }
            ++state.frame.rebuilds;
        }
        if (structure || transforms != batch.matrices || transforms == 0 || changed) {
            batch.culled = false;
            const auto poses = chunk.get_read<scene::LocalToWorld>();
            for (std::uint32_t i = 0; i < chunk.count; ++i)
                batch.instances[i].world = poses.empty() ? scene::world_matrix(world, chunk.entities()[i]) : poses[i].value;
        }
        invalid |= batch.invalid;
        batch.matrices = transforms;
        batch.stamp = stamp;
        batch.enabled = enabled;
        batch.unit = drawer.unit;
        if (!batch.primitives.empty()) state.frame.drawn.push_back(&batch);
    }
    if (invalid && !cache.reported)
        s.log(core::Severity::Error, "gizmos", std::string(drawer.name) + " wrote an invalid gizmo batch. Check flags, row indices, coordinates and output size.");
    cache.reported = invalid;
    std::erase_if(cache.chunks, [&](const auto& item) { return item.second.seen != state.serial; });
}

void record_audio(GizmoRecorder& r, AudioOverlay& audio) {
    audio_overlay(r.s, audio);
    for (const auto& l : audio.lines) {
        if (r.id != l.owner || r.type != l.component) r.begin(l.owner, l.component);
        r.add(GizmoKind::Line, {l.a[0], l.a[1], l.a[2]}, {l.b[0], l.b[1], l.b[2]}, {}, l.width, l.colour);
    }
    for (const auto& l : audio.labels) {
        if (l.text.empty()) continue;
        r.begin(l.owner, l.component);
        auto& bytes = r.batch.text;
        r.add(GizmoKind::Label, {l.at[0], l.at[1], l.at[2]}, {}, {}, 1, ui::Color::rgba(1,1,1,1),
              static_cast<std::uint32_t>(bytes.size()), static_cast<std::uint32_t>(l.text.size()));
        bytes.insert(bytes.end(), l.text.begin(), l.text.end());
    }
}
GizmoState& gizmo_state(Session& s) {
    auto& held = s.command_state("editor.gizmo_batches");
    if (!held) held = std::make_unique<GizmoState>();
    return static_cast<GizmoState&>(*held);
}
}  // namespace

bool set_gizmo_drawers(Session& s, std::span<const GizmoDrawer> drawers, std::uint64_t layout) {
    if (layout != kGizmoLayout) return false;
    std::vector<GizmoDrawer> next(drawers.begin(), drawers.end());
    std::sort(next.begin(), next.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    std::string_view previous;
    for (const auto& d : next) {
        if (!d.draw || d.component.empty() || d.name.empty() || d.name == previous || gizmo_drawers.find(d.name) ||
            !std::isfinite(d.max_distance) || d.max_distance < 0) return false;
        previous = d.name;
    }
    auto& state = gizmo_state(s);
    state.frame.drawn.clear();
    for (const auto& d : state.unit_drawers) state.caches.erase(d.name);
    state.unit_drawers = std::move(next);
    scene_view(s).redraw();
    return true;
}

bool volatile_gizmos(Session& s) {
    if (!s.overlays) return false;
    for (const auto& d : gizmo_drawers.all()) if (d.volatile_inputs && !(d.failed && *d.failed)) return true;
    for (const auto& d : gizmo_state(s).unit_drawers) if (d.volatile_inputs && !(d.failed && *d.failed)) return true;
    return false;
}

namespace {
std::string field_name(const GizmoBatch& batch, const GizmoPrimitive& p) {
    std::string name = "field:" + batch.instances[p.row].id.str() + ":" + std::string(batch.drawer) + ":" + std::string(batch.label(p));
    if (p.kind == GizmoKind::Box) {
        name += p.c.x != 0 ? ":x" : p.c.y != 0 ? ":y" : ":z";
        name += p.c.x + p.c.y + p.c.z > 0 ? "+" : "-";
    }
    return name;
}

bool sync_gizmos(Session& s, std::string& error) {
    if (s.playing() || (scene_view(s).streamed() && s.in_edited_world(s.active()->name))) return true;
    auto& mirror = edit_mirror(s);
    if (!mirror.sync(error)) return false;
    if (auto* world = mirror.world()) gizmo_state(s).transforms.update(*world);
    return true;
}
}  // namespace

std::optional<FieldHandle> field_handle_at(Session& s, float width, float height, float x, float y, std::string_view name) {
    if (!s.overlays || !s.active() || s.playing() || s.selection().empty() || width <= 0 || height <= 0) return {};
    auto& state = gizmo_state(s);
    if (state.unit_drawers.empty() && gizmo_drawers.all().empty()) return {};
    std::string error;
    if (!s.in_window() && !sync_gizmos(s, error)) return {};
    const auto& frame = collect_gizmos(s, width, height);
    const FieldHandle* best = nullptr;
    float distance = kSceneHandlePoints;
    for (const auto& handle : frame.handles) {
        if (!name.empty()) {
            if (name == handle.name) return handle;
            continue;
        }
        const float d = std::hypot(handle.x - x, handle.y - y);
        if (d < distance || (!best && d == distance)) { best = &handle; distance = d; }
    }
    return best ? std::optional(*best) : std::nullopt;
}

const GizmoBatches& collect_gizmos(Session& s, float width, float height, const Camera* from) {
    auto& state = gizmo_state(s);
    auto& frame = state.frame;
    frame.camera = from ? *from : effective_scene_camera(s, width, height);
    frame.drawn.clear();
    frame.handles.clear();
    frame.outline = nullptr;
    frame.live_hash = 0;
    reset_scene_2d_overlay_scan_count(s);
    ++state.serial;
    OpenDocument* active = s.active();
    const auto* doc = s.playing() ? s.play_document() : active ? active->doc.get() : nullptr;
    if (!doc || !active || !s.overlays) { state.caches.clear(); state.doc = nullptr; frame.audio = {}; return frame; }
    const auto& shown = shown_entities(s, *doc);
    const bool icons = scene_gizmo_icons_visible(s);
    const float x = std::round(s.camera.x / 10)*10, z = std::round(s.camera.z / 10)*10;
    const bool changed = s.playing() || doc != state.doc || active->revision != state.revision || state.shown != shown.serial ||
        state.project != s.project_revision() || state.marks != s.edit_marks.revision || state.helpers != s.helpers.revision ||
        state.view_overlays != s.view_overlays.revision || state.mode_2d != s.camera.mode_2d ||
        state.selection != s.selection() || state.icons != icons || state.overlays != s.overlays || (state.follows && (x != state.near_x || z != state.near_z));
    if (changed) {
        state.streamed_ids.clear();
        state.doc = doc;
        state.revision = active->revision;
        state.project = s.project_revision();
        state.marks = s.edit_marks.revision;
        state.helpers = s.helpers.revision;
        state.view_overlays = s.view_overlays.revision;
        state.mode_2d = s.camera.mode_2d;
        if (state.selection != s.selection()) {
            state.selection = s.selection();
            state.selected.clear();
            state.selected.reserve(state.selection.size());
            for (const auto id : state.selection) state.selected.insert(id.value);
        }
        state.shown = shown.serial;
        state.icons = icons;
        state.overlays = s.overlays;
        state.near_x = x;
        state.near_z = z;
        state.follows = false;
        auto& batch = state.fixed;
        batch.clear();
        batch.drawer = "Scene";
        GizmoRecorder r{s, batch, *doc, state.selected};
        record_helpers(r, state.follows);
        record_scene_2d_overlays(r);
        if (icons) {
            for (const auto id : doc->all()) {
                const auto* e = doc->find(id);
                if (!e || shown.ids.contains(id.value) || scene_gizmo_icon_kind(*e) != ComponentIconKind::None) continue;
                float at[3];
                entity_position(s, *doc, id, at);
                const bool selected = state.selected.contains(id.value);
                r.begin(id, e->components.contains("SpriteMask") ? "SpriteMask" : "Empty");
                r.add(GizmoKind::Marker, {at[0],at[1],at[2]}, {3,14,0}, {}, 60, selected ? ui::Color::rgba(1,0.75f,0.2f,1) : ui::Color::rgba(0.45f,0.6f,0.95f,1));
            }
            record_components(r, false, frame.camera);
        }
        for (const auto id : s.selection()) {
            if (!shown.ids.contains(id.value)) continue;
            r.begin(id, "Selection");
            r.add(GizmoKind::Outline, {}, {}, {}, 2, ui::Color::rgba(1,0.75f,0.2f,1));
        }
        batch.bounds();
    }
    if (!s.selection().empty()) {
        const auto color = user_preferences(s).selection_outline;
        for (auto it = state.fixed.primitives.rbegin(); it != state.fixed.primitives.rend() && it->kind == GizmoKind::Outline; ++it) {
            if (!(state.fixed.instances[it->row].flags & GizmoVisible)) continue;
            it->rgba = pack(ui::Color::rgba(color[0], color[1], color[2], 1));
            frame.outline = &*it;
        }
    }
    auto& live = state.live;
    live.clear();
    live.transient = true;
    live.drawer = "Preview";
    GizmoRecorder r{s, live, *doc, state.selected};
    record_brushes(r);
    record_tile_preview(r);
    record_audio(r, frame.audio);
    live.bounds();
    auto& wires = state.wires;
    wires.clear();
    wires.transient = true;
    wires.drawer = "Selection";
    if (!s.selection().empty()) {
        GizmoRecorder selected{s, wires, *doc, state.selected};
        record_components(selected, true, frame.camera);
        wires.bounds();
    }
    for (auto* b : {&state.fixed, &live, &wires}) if (!b->primitives.empty()) frame.drawn.push_back(b);
    if (auto* world = scene_view(s).shown_world()) {
        for (const auto& d : gizmo_drawers.all()) if (d.draw) run_drawer(s, *doc, *world, state, d, changed);
        for (const auto& d : state.unit_drawers) run_drawer(s, *doc, *world, state, d, changed);
    } else state.caches.clear();
    for (auto* batch : frame.drawn) {
        batch->cull(frame.camera, width, height);
        if (!s.playing() && !s.selection().empty()) {
            for (std::size_t n = batch->lines + batch->faces; n < batch->primitives.size(); ++n) {
                const auto& p = batch->primitives[n];
                if (p.kind < GizmoKind::Point) continue;
                const auto& row = batch->instances[p.row];
                if (!row.id.valid() || !row.visible || (row.flags & (GizmoSelected | GizmoLocked)) != GizmoSelected) continue;
                const auto at = row.world.transform_point(p.a);
                const float world[3] = {at.x, at.y, at.z};
                float px, py, depth;
                if (!world_to_view(frame.camera, width, height, world, px, py, depth)) continue;
                frame.handles.push_back({field_name(*batch, p), std::string(row.type), std::string(batch->label(p)), row.id, row.world, p, px, py});
            }
        }
        if (!batch->transient || batch == &wires) continue;
        auto& hash = frame.live_hash;
        hash = core::xxh64(batch->primitives.data(), batch->primitives.size() * sizeof(GizmoPrimitive), hash);
        if (!batch->text.empty()) hash = core::xxh64(batch->text.data(), batch->text.size(), hash);
        for (const auto& row : batch->instances) {
            hash = core::xxh64(row.world.m, sizeof row.world.m, hash);
            hash = core::hash_combine(hash, row.id.value);
            hash = core::hash_combine(hash, row.entity);
            hash = core::hash_combine(hash, row.flags);
        }
    }
    return frame;
}

void paint_gizmo_batches(Session& s, ui::DrawList& out, const ui::Rect& rect, bool gpu, std::vector<PlacedLabel>& labels, std::string_view hot) {
    if (rect.width <= 1 || rect.height <= 1) return;
    const auto& frame = collect_gizmos(s, rect.width, rect.height);
    AudioOverlay mix;
    mix.mix = frame.audio.mix;
    paint_audio_overlay(s, mix, out, rect, &labels);
    struct Badge { const GizmoPrimitive* icon; float x, y, depth; bool selected; };
    std::vector<Badge> badges;
    for (const auto* batch : frame.drawn) {
        if (gpu && !batch->labels && !batch->framed) continue;
        for (const auto& p : batch->primitives) {
            const auto& row = batch->instances[p.row];
            if (gpu && p.kind != GizmoKind::Label && !(p.kind == GizmoKind::Marker && p.b.z == 0 && (row.flags & GizmoSelected))) continue;
            if (!row.visible || p.kind >= GizmoKind::Outline) continue;
            const auto project = [&](Point v, float& x, float& y, float& depth) {
                const Point at = row.world.transform_point(v);
                const float world[3] = {at.x, at.y, at.z};
                if (!world_to_view(frame.camera, rect.width, rect.height, world, x, y, depth)) return false;
                x += rect.x;
                y += rect.y;
                return true;
            };
            float x, y, z, bx, by, cx, cy;
            if (!project(p.a, x, y, z)) continue;
            const bool selected = (row.flags & GizmoSelected) != 0;
            const auto color = gizmo_color(p.rgba);
            if (p.kind == GizmoKind::Icon) badges.push_back({&p, x, y, z, selected});
            else if (p.kind == GizmoKind::Label) {
                if (x >= rect.x && x <= rect.x + rect.width && y >= rect.y && y <= rect.y + rect.height)
                    labels.push_back({std::string(batch->label(p)), x-rect.x, y-rect.y, false, batch->drawer == "Preview" ? std::nullopt : std::optional{p.rgba}});
            } else if (p.kind == GizmoKind::Line) {
                if (project(p.b, bx, by, z)) out.line(x, y, bx, by, p.width, color);
            } else if (p.kind == GizmoKind::Triangle) {
                if (project(p.b, bx, by, z) && project(p.c, cx, cy, z)) {
                    const float triangle[] = {x,y,bx,by,cx,cy};
                    out.polygon(triangle, color);
                }
            } else {
                const float size = std::clamp(p.width / (frame.camera.orthographic ? std::max(0.5f, 2*frame.camera.ortho_size) : z), p.b.x, p.b.y);
                if (p.kind == GizmoKind::Diamond) {
                    const float corners[] = {x-size,y,x,y-size,x+size,y,x,y+size};
                    out.polyline(corners, 1.5f, color, true);
                } else {
                    const float radii[] = {size/2,size/2,size/2,size/2};
                    out.rect({x-size/2,y-size/2,size,size}, color, radii);
                    const float widths[] = {2,2,2,2};
                    if (selected && p.b.z == 0) out.border({x-size,y-size,size*2,size*2}, ui::Color::rgba(color.r, color.g, color.b, color.a*0.8f), widths, nullptr);
                }
            }
        }
    }
    std::stable_sort(badges.begin(), badges.end(), [](const Badge& a, const Badge& b) {
        if (a.selected != b.selected) return !a.selected;
        return a.depth > b.depth;
    });
    for (const auto& b : badges) paint_component_badge(out, *b.icon, b.x, b.y, b.selected);
    for (const auto& handle : frame.handles) {
        const float x = rect.x + handle.x, y = rect.y + handle.y;
        const bool lit = hot == handle.name;
        const float r = lit ? 7 : 5;
        const float diamond[] = {x-r,y, x,y-r, x+r,y, x,y+r};
        out.polygon(diamond, lit ? ui::Color::rgba(1,0.9f,0.45f,1) : gizmo_color(handle.control.rgba));
        out.polyline(diamond, 1.5f, ui::Color::rgba(0.08f,0.09f,0.12f,1), true);
    }
    paint_light_controls(s, out, rect);
}

namespace {
using core::json::Value;
using core::json::Object;
using core::json::Array;

Value point_value(Point p) { return Value(Array{Value(double(p.x)), Value(double(p.y)), Value(double(p.z))}); }

CommandResult list_gizmos(Session& s, const CommandArgs& args) {
    const std::string scene = args.str("scene"), type = args.str("type"), entity = args.str("entity");
    if (scene.empty() && !s.active()) return CommandResult::fail("Open a scene to list its gizmos.");
    if (!scene.empty() && !s.document(scene)) return CommandResult::fail("Open scene " + scene + " before listing its gizmos.");
    const auto id = scene::LocalId::parse(entity);
    const InDocument in(s, scene.empty() ? s.active()->name : scene);
    if (!entity.empty() && (!id.valid() || !s.active()->doc->find(id))) return CommandResult::fail("Give the local id of an entity in this scene.");
    auto& view = scene_view(s);
    std::string error;
    if (!sync_gizmos(s, error)) return CommandResult::fail(error);
    std::uint64_t w = 0, h = 0;
    if (!args.whole("width", view.width(), 8, 8192, w, error) || !args.whole("height", view.height(), 8, 8192, h, error)) return CommandResult::fail(error);
    const auto& frame = collect_gizmos(s, static_cast<float>(w)/view.scale(), static_cast<float>(h)/view.scale());
    constexpr const char* names[] = {"line", "triangle", "icon", "label", "marker", "diamond", "outline", "point", "axis", "radius", "box"};
    Array rows;
    for (const auto* batch : frame.drawn) for (const auto& p : batch->primitives) {
        const auto& row = batch->instances[p.row];
        if (!row.visible || (id.valid() && row.id != id) || (!type.empty() && row.type != type)) continue;
        Object item;
        item.emplace_back("entity", row.id.valid() ? row.id.str() : std::string());
        if (row.stable) item.emplace_back("stable", scene::stable_ref_text(row.stable));
        item.emplace_back("type", std::string(row.type));
        item.emplace_back("drawer", std::string(batch->drawer));
        item.emplace_back("kind", names[static_cast<std::uint32_t>(p.kind)]);
        item.emplace_back("selected", (row.flags & GizmoSelected) != 0);
        if (p.kind >= GizmoKind::Point) {
            if (s.playing() || !row.id.valid() || (row.flags & (GizmoSelected | GizmoLocked)) != GizmoSelected) continue;
            item.emplace_back("handle", field_name(*batch, p));
            item.emplace_back("field", std::string(batch->label(p)));
            item.emplace_back("axis", point_value(p.c));
        }
        item.emplace_back("pickable", (p.kind >= GizmoKind::Point || p.pickable != 0) && (row.flags & GizmoLocked) == 0);
        item.emplace_back("rgba", static_cast<double>(p.rgba));
        item.emplace_back("width", static_cast<double>(p.width));
        if (p.kind != GizmoKind::Outline) item.emplace_back("a", point_value(row.world.transform_point(p.a)));
        if (p.kind == GizmoKind::Line || p.kind == GizmoKind::Triangle) item.emplace_back("b", point_value(row.world.transform_point(p.b)));
        if (p.kind == GizmoKind::Triangle) item.emplace_back("c", point_value(row.world.transform_point(p.c)));
        if (p.kind == GizmoKind::Label) item.emplace_back("text", std::string(batch->label(p)));
        if (p.kind == GizmoKind::Icon) item.emplace_back("icon", static_cast<double>(p.first));
        if (p.kind == GizmoKind::Marker || p.kind == GizmoKind::Diamond) {
            item.emplace_back("min", static_cast<double>(p.b.x));
            item.emplace_back("max", static_cast<double>(p.b.y));
        }
        rows.emplace_back(std::move(item));
    }
    Object result;
    result.emplace_back("scene", s.active()->name);
    result.emplace_back("primitives", std::move(rows));
    return CommandResult::success(Value(std::move(result)));
}

constexpr CommandParam kListGizmos[] = {
    {"entity", "string", "only this local entity id", false}, {"type", "string", "only this component type", false},
    {"scene", "string", "open scene name, active by default", false},
    {"width", "number", "view width in pixels", false}, {"height", "number", "view height in pixels", false},
};
}  // namespace

JAGE_EDITOR_COMMAND("gizmo.list", "List Scene Gizmos", "View", "", "lists the Scene view primitives, owners and pickability before rasterisation", kListGizmos, &list_gizmos, true, true, false, None);

}  // namespace jage::editor
