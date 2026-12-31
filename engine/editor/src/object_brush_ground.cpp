// What the object brush asks of the open scenes and the Scene view: objects, prefabs, the ground, water, the chunks a stroke needs.
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/water/water.hpp"

#include "object_brush.hpp"
#include "object_brush_set.hpp"
#include "object_brush_state.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::Mat4;
using schema::Vec3;

constexpr std::int64_t kAskNs = 3'000'000;           // of ground a tick, about
constexpr std::uint32_t kMostAsks = 4096;
constexpr std::size_t kChunksAtOnce = 2;
constexpr const char* kNoGroundSeen = "the ground a stroke was painted on is not to be seen there, so it stays as it is";
constexpr float kSky = 60;                           // how far above the brush a ceiling matters
constexpr double wide(float v) noexcept { return static_cast<double>(v); }

bool plain(const Mat4& m, const Vec3& origin) noexcept {
    const Mat4 at = Mat4::translation(origin.x, origin.y, origin.z);
    for (int i = 0; i < 12; ++i) if (std::fabs(m.m[i] - at.m[i]) > 1e-4f) return false;
    return std::hypot(m.m[12] - origin.x, m.m[13] - origin.y, m.m[14] - origin.z) < 0.01f;
}
template <typename T> bool read_component(const Value& v, std::string_view type, T& out) {
    const schema::Type* t = schema::find_type(type);
    std::vector<schema::Issue> issues;
    return t != nullptr && v.type() == core::json::Type::Object && schema::from_json(*t, v, &out, issues, scene::scene_ref_codec());
}
bool is_rock(brush::Kind k) noexcept { return k == brush::Kind::Rock; }

bool has_water(ecs::World& world) {
    if (water::ocean_at(world, 0, 60, false).present) return true;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<water::Water>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) if (v.count != 0) return true;
    return false;
}
}  // namespace

// ---- the prefabs ---------------------------------------------------------------------------------------------------------------

struct ObjectBrush::ShapeRead {
    std::string folder;
    std::vector<std::string> paths;
    std::map<std::string, std::vector<Value>, std::less<>> open;  // unsaved ones, as their files would read
    std::vector<std::shared_ptr<const Shape>> shapes;
    std::uint64_t of = 0;
    jobs::Counter done;
    void run();
    [[nodiscard]] static std::shared_ptr<const Shape> read(const std::string& path, const scene::PrefabLoader& load, const scene::PrefabCache& cache);
};

std::shared_ptr<const ObjectBrush::Shape> ObjectBrush::ShapeRead::read(const std::string& path, const scene::PrefabLoader& load, const scene::PrefabCache& cache) {
    auto shape = std::make_shared<Shape>();
    std::vector<scene::Issue> issues;
    scene::Document one, all;
    scene::Entity& e = one.create("Painted", {});
    const scene::LocalId id = e.id;
    e.prefab = std::make_unique<scene::PrefabInstance>();
    e.prefab->path = path;
    if (load(path) == nullptr || !scene::expand_entity(one, id, load, all, issues, &cache)) {
        shape->failed = path + (issues.empty() ? std::string(" does not load") : ": " + issues.front().text());
        return shape;
    }
    const std::vector<scene::LocalId> roots = all.roots();
    if (roots.empty()) { shape->failed = path + " holds nothing"; return shape; }
    const scene::Entity& root = *all.find(roots.front());
    if (root.components.contains("WorldPosition") || root.components.contains("AffineTransform")) {
        shape->failed = path + " stands by a " + (root.components.contains("WorldPosition") ? "WorldPosition" : "AffineTransform") + ": the brush places a Transform alone";
        return shape;
    }
    if (const auto it = root.components.find("Transform"); it != root.components.end()) (void)read_component(it->second, "Transform", shape->root);
    shape->root.position = {};
    std::map<scene::LocalId, int> lods;
    struct Walk { scene::LocalId id; Mat4 to_root; };
    std::vector<Walk> walk{{root.id, Mat4::identity()}};
    std::vector<std::pair<std::size_t, std::string>> members;  // a part and the text that names its group
    while (!walk.empty()) {
        const Walk at = walk.back();
        walk.pop_back();
        const scene::Entity& o = *all.find(at.id);
        if (const auto on = o.components.find("Enabled"); on != o.components.end())
            if (const Value* v = on->second.find("value"); v != nullptr && v->type() == core::json::Type::Bool && !v->as_bool()) continue;
        if (const auto it = o.components.find("LodGroup"); it != o.components.end()) {
            renderer::LodGroup g;
            if (read_component(it->second, "LodGroup", g)) {
                Shape::Lod lod;
                lod.size = g.size * std::cbrt(std::fabs(at.to_root.m[0] * at.to_root.m[5] * at.to_root.m[10]) + 1e-12f);
                lod.point = at.to_root.transform_point(g.reference_point);
                for (const renderer::LodLevel& l : g.levels) lod.heights.push_back(l.screen_height);
                lods.emplace(at.id, static_cast<int>(shape->lods.size()));
                shape->lods.push_back(std::move(lod));
            }
        }
        if (const auto it = o.components.find("MeshRenderer"); it != o.components.end()) {
            renderer::MeshRenderer mr;
            if (read_component(it->second, "MeshRenderer", mr) && mr.mesh.id != 0) {
                Shape::Part part;
                part.local = at.to_root;
                part.mesh = mr.mesh.id;
                for (std::size_t k = 0; k < std::min<std::size_t>(renderer::material_count(mr), 64); ++k) part.materials.push_back(renderer::material_of(mr, k));
                part.layers = mr.layers;
                part.shadows = static_cast<int>(mr.shadow_casting_mode);
                if (const auto lod = o.components.find("LodMember"); lod != o.components.end()) {
                    renderer::LodMember m;
                    (void)read_component(lod->second, "LodMember", m);
                    part.level = m.level;
                    if (const Value* g = lod->second.find("group"); g != nullptr && g->type() == core::json::Type::String) members.emplace_back(shape->parts.size(), g->as_string());
                }
                shape->parts.push_back(std::move(part));
            }
        }
        for (const scene::LocalId c : o.children) walk.push_back({c, at.to_root * scene::components_local_matrix(all.find(c)->components)});
    }
    for (const auto& [part, text] : members) {
        std::uint64_t stable = 0;
        scene::LocalId group;
        if (scene::parse_stable_ref(text, stable)) { for (const auto& [id_of, index] : lods) if (all.find(id_of)->stable == stable) group = id_of; }
        else group = scene::LocalId::parse(text);
        if (const auto it = lods.find(group); it != lods.end()) shape->parts[part].lod = it->second;
    }
    return shape;
}

void ObjectBrush::ShapeRead::run() {
    JAGE_PROFILE_ZONE("editor.paint.prefabs", "editor");
    const schema::ReadScope reads("editor");
    scene::Project project;
    std::string error;
    if (!project.open(folder, error)) {
        for (std::size_t i = 0; i < paths.size(); ++i) { auto s = std::make_shared<Shape>(); s->failed = error; shapes.push_back(std::move(s)); }
        return;
    }
    scene::PrefabCache cache;
    std::vector<scene::Issue> issues;
    std::map<std::string, scene::Document, std::less<>> unsaved;
    for (const auto& [path, values] : open) {
        scene::Document& d = unsaved[path];
        d.set_prefab(true);
        for (const Value& v : values) (void)d.entity_from_json(v, {}, path, issues);
    }
    const scene::PrefabLoader load = [&](std::string_view path) -> const scene::Document* {
        const auto it = unsaved.find(path);
        return it != unsaved.end() ? &it->second : cache.get(project, path);
    };
    for (const std::string& path : paths) shapes.push_back(read(path, load, cache));
}

jobs::Counter& ObjectBrush::reading_done() { return reading_->done; }

bool ObjectBrush::shapes_ready(const brush::PaintSet& of, bool whole) {
    if (shapes_of_ != s_.prefab_revision()) { shapes_of_ = s_.prefab_revision(); shapes_.clear(); }
    if (reading_ != nullptr) {
        if (whole) jobs::wait(reading_->done);
        if (!reading_->done.done()) return false;
        if (reading_->of == shapes_of_) for (std::size_t i = 0; i < reading_->shapes.size(); ++i) shapes_[reading_->paths[i]] = reading_->shapes[i];
        reading_ = nullptr;
        ++revision_;
    }
    std::set<std::string> missing;
    for (const brush::Entry& e : of.entries) if (!shapes_.contains(e.prefab)) missing.insert(e.prefab);
    if (missing.empty()) return true;
    if (s_.project() == nullptr) return false;
    auto r = std::make_shared<ShapeRead>();
    r->folder = s_.project_folder();
    r->paths.assign(missing.begin(), missing.end());
    r->of = shapes_of_;
    for (const auto& d : s_.documents()) {
        const scene::DocumentEntry* entry = d->dirty && d->doc != nullptr && d->doc->is_prefab() ? s_.project()->document(d->name) : nullptr;
        if (entry == nullptr) continue;
        std::vector<Value>& values = r->open[entry->path];
        for (const scene::LocalId root : d->doc->roots()) values.push_back(d->doc->entity_json(root));
    }
    reading_ = r;
    if (whole || !jobs::started()) r->run();
    else jobs::run(jobs::JobDesc{.name = "editor.paint-prefabs", .subsystem = "editor", .fn = [r] { r->run(); }, .signal = &r->done, .top_level = true, .background = true, .ahead = true});
    return (whole || !jobs::started()) && shapes_ready(of, whole);
}

// ---- the objects of a scene ----------------------------------------------------------------------------------------------------

ObjectBrush::Held* ObjectBrush::hold(const std::string& document, bool whole) {
    OpenDocument* d = s_.document(document);
    const auto over = [&] { return !whole && platform::monotonic_ns() > reads_until_; };
    Held& h = held_[document];
    if (d == nullptr) {
        h = {};
        if (over() || (!whole && s_.in_window() && !s_.read_scene_beside(document))) return nullptr;
        d = s_.load_scene(document, false, h.failed);
        if (d == nullptr) { if (h.failed.empty()) h.failed = document + " does not load"; return &h; }
    }
    if (d->doc->is_prefab()) { h.failed = document + " is a prefab: the brush paints in scenes"; return &h; }
    const std::shared_ptr<const brush::PaintSet> now = set_at_work();
    if (std::exchange(stamped_, now) != now) ++set_stamp_;
    const EditMarks& marks = s_.edit_marks;
    const bool stale = !h.begun || h.revision != d->revision || h.sets != set_stamp_ || h.marks != marks.revision;
    if (!stale && h.ready) return &h;
    if (over()) return nullptr;
    if (stale) {
        std::vector<scene::LocalId> ids = d->doc->all();
        h = {};
        h.begun = true;
        h.revision = d->revision;
        h.sets = set_stamp_;
        h.marks = marks.revision;
        h.ids = std::move(ids);
        h.making = std::make_shared<brush::Things>();
    }
    JAGE_PROFILE_ZONE("editor.paint.objects", "editor");
    const scene::Document& doc = *d->doc;
    std::map<std::uint64_t, const brush::Entry*> prefabs;
    if (now != nullptr) for (const brush::Entry& e : now->entries) prefabs.emplace(brush::prefab_hash(e.prefab), &e);
    const std::uint64_t home = core::fnv1a64(document);
    const bool some_marked = !marks.hidden.empty() || !marks.locked.empty();
    const auto fixed = [&](scene::LocalId id) { return some_marked && (mark_of(marks.hidden, doc, id) != Mark::None || mark_of(marks.locked, doc, id) != Mark::None); };
    const auto parent_of = [&](scene::LocalId id) -> const Parent& {
        const auto [it, first] = h.parents.try_emplace(id.value);
        if (!first) return it->second;
        if (const scene::Entity* p = doc.find(id); p != nullptr) {
            it->second.to_world = document_matrix(s_, doc, id);
            brush::Group g;
            if (const auto c = p->components.find("PaintedObjects"); c != p->components.end() && brush::read_group(c->second, g)) it->second.set = g.set;
        }
        return it->second;
    };
    for (; h.at < h.ids.size(); ++h.at) {
        if ((h.at & 63) == 63 && over()) return nullptr;
        const scene::Entity* e = doc.find(h.ids[h.at]);
        if (e == nullptr) continue;
        if (const auto c = e->components.find("PaintedObjects"); c != e->components.end()) {
            brush::Group g;
            if (!brush::read_group(c->second, g)) continue;
            g.id = e->id;
            g.moved = !plain(document_matrix(s_, doc, e->id), g.origin);
            g.children = static_cast<std::uint32_t>(e->children.size());
            g.fixed = fixed(e->id);
            h.groups.push_back(std::move(g));
            continue;
        }
        if (e->prefab == nullptr) continue;
        brush::Thing t;
        t.id = e->id;
        t.stable = e->stable;
        t.prefab = brush::prefab_hash(e->prefab->path);
        if (const auto c = e->components.find("PaintedBy"); c != e->components.end()) {
            scene::PaintedBy by;
            scene::Transform at;
            const auto place = e->components.find("Transform");
            const bool placed = place != e->components.end() && read_component(place->second, "Transform", at);
            if (!read_component(c->second, "PaintedBy", by)) continue;
            const Parent& p = parent_of(e->parent);
            const Vec3 w = e->parent.valid() ? p.to_world.transform_point(at.position) : at.position;
            t.group = p.set.empty() ? scene::LocalId{} : e->parent;
            t.set = p.set;
            t.seed = by.seed;
            t.entry = by.entry;
            t.place = by.place;
            t.spacing = by.spacing;
            t.kind = static_cast<brush::Kind>(by.place >> 48 & 3);
            t.now = brush::made_hash(at, t.prefab);
            t.x = wide(w.x); t.y = w.y; t.z = wide(w.z);
            const bool as_made = placed && !p.set.empty() && t.now == by.made && e->components.size() == 2 && e->prefab->overrides.empty() && e->children.empty() && e->name == schema::intern_text(by.entry);
            t.whose = as_made ? brush::Whose::Painted : brush::Whose::Changed;
        } else {
            const auto known = prefabs.find(t.prefab);
            if (known == prefabs.end()) continue;
            const Vec3 w = document_matrix(s_, doc, e->id).transform_point({});
            t.x = wide(w.x); t.y = w.y; t.z = wide(w.z);
            t.kind = known->second->kind;
            t.entry = schema::intern(known->second->name);
            t.whose = brush::Whose::Loose;
        }
        t.fixed = fixed(e->id);
        h.stables.emplace(t.stable, Under{t.group, is_rock(t.kind), home});
        h.making->push_back(std::move(t));
    }
    h.things = std::exchange(h.making, nullptr);
    h.ids = {};
    h.parents = {};
    h.ready = true;
    ++held_stamp_;
    return &h;
}

void ObjectBrush::patch(const std::string& document, std::span<brush::Mind::Edit* const> edits, std::uint64_t from) {
    const auto it = held_.find(document);
    const OpenDocument* d = s_.document(document);
    if (it == held_.end() || d == nullptr) return;
    Held& h = it->second;
    if (!h.ready || h.revision != from || h.sets != set_stamp_ || h.marks != s_.edit_marks.revision) { h = {}; return; }
    const std::uint64_t home = core::fnv1a64(document);
    std::vector<scene::LocalId> gone;
    for (const brush::Mind::Edit* e : edits) {
        gone.insert(gone.end(), e->gone.begin(), e->gone.end());
        const auto g = std::find_if(h.groups.begin(), h.groups.end(), [&](const brush::Group& o) { return o.id == e->group.id; });
        if (e->removed) { if (g != h.groups.end()) h.groups.erase(g); }
        else if (e->group.id.valid()) { if (g != h.groups.end()) *g = e->group; else h.groups.push_back(e->group); }
    }
    std::sort(gone.begin(), gone.end());
    auto things = std::make_shared<brush::Things>();
    things->reserve(h.things->size());
    for (const brush::Thing& t : *h.things) if (!std::binary_search(gone.begin(), gone.end(), t.id)) things->push_back(t); else h.stables.erase(t.stable);
    for (const brush::Mind::Edit* e : edits) for (const brush::Thing& t : e->things) { things->push_back(t); h.stables.insert_or_assign(t.stable, Under{t.group, is_rock(t.kind), home}); }
    h.things = std::move(things);
    h.revision = d->revision;
    ++held_stamp_;
}

ObjectBrush::Count ObjectBrush::count(const std::string& name) {
    Count c;
    const schema::StringId id = schema::intern(name);
    for (const auto& [document, h] : held_) {
        if (!h.ready || s_.document(document) == nullptr) continue;
        // the objects that share a set's strokes in a scene are one place
        bool counted = false;
        for (const brush::Group& g : h.groups) if (g.set == id) { if (g.moved) ++c.moved; if (g.moved || !std::exchange(counted, true)) ++c.groups; }
        for (const brush::Thing& t : *h.things) if (t.whose != brush::Whose::Loose && t.set == id) { ++c.objects; if (t.whose == brush::Whose::Changed) ++c.changed; }
    }
    return c;
}

// ---- the ground ----------------------------------------------------------------------------------------------------------------

bool ObjectBrush::ignored(std::uint64_t entity, const Part* p) {
    SceneView& view = scene_view(s_);
    ecs::World* world = view.shown_world();
    if (world == nullptr) return false;
    const std::uint64_t content = view.streamed() != nullptr ? view.streamed()->revision : edit_mirror(s_).structure();
    if (const std::uint64_t of = brush::mix(brush::mix(world->id(), content), held_stamp_); of != known_of_) { known_of_ = of; known_.clear(); }
    const auto [it, first] = known_.try_emplace(entity);
    Known& k = it->second;
    if (first) {
        ecs::Entity e = ecs::Entity::from_id(entity);
        for (int hops = 0; hops < 64 && e.valid() && world->alive(e) && !k.ours; ++hops, e = ecs::parent_of(*world, e)) {
            const ecs::StableId* stable = world->get_read<ecs::StableId>(e);
            if (stable == nullptr) continue;
            for (const auto& [name, h] : held_) if (const auto known = h.stables.find(stable->value); known != h.stables.end()) { k.ours = true; k.under = known->second; break; }
        }
        k.leaves = draws_foliage(s_, entity);
    }
    if (!k.ours) return k.leaves;
    // a rock carries what is painted on it, unless it goes itself
    if (!k.under.ground) return true;
    return p != nullptr && std::find(p->groups.begin(), p->groups.end(), k.under.group) != p->groups.end() && k.under.home == core::fnv1a64(p->areas.front().document);
}

brush::Dab ObjectBrush::dab_at(const Vec3& at, const Vec3& normal, float radius, bool joined, bool open_sky) {
    brush::Dab d;
    d.x = wide(at.x); d.y = wide(at.y); d.z = wide(at.z);
    // a wall under the brush says nothing of the ground beside it
    if (normal.y > 0.3f) { d.nx = normal.x; d.ny = normal.y; d.nz = normal.z; }
    d.radius = radius;
    d.joined = joined;
    d.lift = kSky;
    const LeftOut leave = left_out(nullptr);
    SurfaceHit above;
    if (!open_sky && surface_ray(s_, {at.x, at.y + 0.3f, at.z}, {0, 1, 0}, kSky, {}, above, false, false, &leave)) d.lift = std::max(0.5f, (above.distance + 0.3f) * 0.9f);
    return d;
}

std::uint32_t ObjectBrush::cell_at(const Work& w, double x, double z) {
    const StreamedWorld* sw = w.bring && w.world ? scene_view(s_).streamed() : nullptr;
    if (sw == nullptr || sw->index.grid().nx <= 0) return ~0u;
    const std::uint32_t cell = sw->index.grid().cell_of(x, z);
    return cell == streaming::kNoChunk ? ~0u : cell;
}

std::string ObjectBrush::ground_of(std::uint32_t cell) const {
    const StreamedWorld* sw = scene_view(s_).streamed();
    if (sw == nullptr) return {};
    return cell < sw->index.chunk_count() && !sw->index.name(cell).empty() ? sw->unit_document(cell) : sw->name;
}

void ObjectBrush::say_left(Work& w, const std::string& line) {
    if (std::find(w.left_out.begin(), w.left_out.end(), line) == w.left_out.end()) w.left_out.push_back(line);
}

void ObjectBrush::bring_in(Part& p, const std::vector<std::uint32_t>& cells) {
    SceneView& view = scene_view(s_);
    const StreamedWorld* sw = view.streamed();
    if (sw == nullptr) return;
    const streaming::GridLookup& g = sw->index.grid();
    const std::uint32_t nx = static_cast<std::uint32_t>(std::max(g.nx, 1));
    const std::int64_t now = platform::monotonic_ns();
    if (p.brings != cells) { p.brings = cells; p.brings_ns = now; }
    const bool overdue = now - p.brings_ns > waits.ground_ns;
    for (auto& [cell, c] : p.cells) c.here = false;
    std::vector<Camera> at;
    for (const std::uint32_t cell : cells) {
        Camera c;
        c.x = static_cast<float>(g.origin_x + (static_cast<double>(cell % nx) + 0.5) * g.cell);
        c.z = static_cast<float>(g.origin_z + (static_cast<double>(cell / nx) + 0.5) * g.cell);
        if (cell < sw->index.chunk_count()) { const streaming::ChunkRecord& r = sw->index.record(cell); if (r.min[1] <= r.max[1]) c.y = (r.min[1] + r.max[1]) * 0.5f; }
        Cell& ground = p.cells[cell];
        ground.here = view.brought_in(c);
        ground.late = !ground.here && overdue;
        at.push_back(c);
    }
    looks_ = at.size();
    view.bring_in(std::move(at));
}

// The ground under points of a command that name no height.
bool ObjectBrush::lift_points(Work& w, Part& p, bool whole) {
    if (p.raw_at >= p.raw.size()) return true;
    JAGE_PROFILE_ZONE("editor.paint.points", "editor");
    std::vector<DropQueryItem> items;
    std::vector<std::uint32_t> wanted;
    std::vector<bool> lates;
    const std::size_t most = whole ? kMostAsks : 32;
    for (std::size_t i = p.raw_at; i < p.raw.size() && items.size() < most; ++i) {
        const Point& q = p.raw[i];
        const std::uint32_t cell = cell_at(w, q.x, q.z);
        const Cell ground = cell != ~0u ? p.cells[cell] : Cell{.here = true, .late = false};
        if (!ground.here && !ground.late) { wanted.push_back(cell); break; }
        if (ground.late) say_left(w, ground_of(cell) + ": its ground did not load");
        lates.push_back(ground.late);
        DropQueryItem it;
        it.lo = {static_cast<float>(q.x), static_cast<float>(q.y.value_or(0)), static_cast<float>(q.z)};
        it.hi = {static_cast<float>(q.x), static_cast<float>(q.y.value_or(5000)) + 0.5f, static_cast<float>(q.z)};
        items.push_back(it);
    }
    if (items.empty()) { if (!wanted.empty()) bring_in(p, wanted); return false; }
    DropQueryOptions how;
    how.align = true;
    how.water = WaterDropMode::Through;
    how.wait = whole;
    how.left_out = left_out(&p);
    std::vector<DropQueryResult> found;
    batch_drop_ground(s_, {}, items, how, found);
    for (std::size_t i = 0; i < found.size(); ++i) {
        const DropQueryResult& r = found[i];
        const std::int64_t now = platform::monotonic_ns();
        const bool waits_for = r.hit && r.pending && !whole;
        if (waits_for) {
            if (p.meshes_ns == 0) p.meshes_ns = now;
            if (now - p.meshes_ns < waits.mesh_ns) return false;
        } else p.meshes_ns = 0;
        const Point& q = p.raw[p.raw_at++];
        const brush::Refusal why = lates[i] || waits_for ? brush::Refusal::Loading : !r.hit ? brush::Refusal::NoGround : brush::Refusal::None;
        if (!q.y && why != brush::Refusal::None) { ++w.tally.refused[static_cast<std::size_t>(why)]; continue; }
        const Vec3 at{static_cast<float>(q.x), q.y ? static_cast<float>(*q.y) : r.ground, static_cast<float>(q.z)};
        const Vec3 normal = q.normal.value_or(why == brush::Refusal::None ? r.normal : Vec3{0, 1, 0});
        add_dab(w, dab_at(at, normal, q.radius, q.joined && !p.dabs.empty(), !q.y), false);
    }
    return p.raw_at >= p.raw.size();
}

// Painting again asks other places than the ones that were painted, so the ground is looked for under each stored point that something
// still stands on: a mesh that is hidden, not read yet or gone, or ground moved away from the point, leaves the scene as it is.
bool ObjectBrush::ground_stands(Work& w, Part& p, bool whole) {
    if (p.stood) return true;
    JAGE_PROFILE_ZONE("editor.paint.stood", "editor");
    const std::int64_t now = platform::monotonic_ns();
    if (scene_view(s_).assets_loading() != 0) {
        if (p.loads_ns == 0) p.loads_ns = now;
        if (now - p.loads_ns >= waits.mesh_ns) p.lacks = "the meshes of the view did not load, so it stays as it is";
        return false;
    }
    p.loads_ns = 0;
    if (!p.carries) p.carries = brush::carrying(p.run->mind.fields[p.areas.front().field], p.run->mind.steps);
    const std::vector<brush::Dab>& points = *p.carries;
    std::vector<DropQueryItem> items;
    std::vector<std::uint32_t> wanted;
    const std::size_t most = whole ? kMostAsks : asks_a_tick_;
    float reach = 0;
    for (std::size_t i = p.stood_at; i < points.size() && items.size() < most; ++i) {
        const brush::Dab& d = points[i];
        if (const std::uint32_t cell = cell_at(w, d.x, d.z); cell != ~0u) {
            const Cell ground = p.cells[cell];
            if (ground.late) { p.lacks = "its ground did not load, so it stays as it is"; return false; }
            if (!ground.here) { wanted.push_back(cell); break; }
        }
        // from no higher than the brush took its ground: what was built over the point since is no ground of it
        const double slack = brush::slack_of(wide(d.radius)), above = std::min(slack, std::max(0.5, wide(d.lift)));
        DropQueryItem it;
        it.lo = {static_cast<float>(d.x), static_cast<float>(d.y - slack), static_cast<float>(d.z)};
        it.hi = {static_cast<float>(d.x), static_cast<float>(d.y + above), static_cast<float>(d.z)};
        items.push_back(it);
        reach = std::max(reach, static_cast<float>(slack + above + 0.5));
    }
    if (items.empty() && !wanted.empty()) { bring_in(p, wanted); return false; }
    DropQueryOptions how;
    how.align = true;
    how.water = WaterDropMode::Through;
    how.wait = whole;
    how.left_out = left_out(&p);
    how.reach = reach;
    std::vector<DropQueryResult> found;
    if (!items.empty()) batch_drop_ground(s_, {}, items, how, found);
    for (std::size_t i = 0; i < found.size(); ++i) {
        const brush::Dab& d = points[p.stood_at];
        const DropQueryResult& r = found[i];
        if (r.hit && r.pending) {
            if (p.meshes_ns == 0) p.meshes_ns = now;
            if (now - p.meshes_ns >= waits.mesh_ns) p.lacks = "a mesh of its ground did not load, so it stays as it is";
            return false;
        }
        p.meshes_ns = 0;
        if (!r.hit || std::fabs(wide(r.ground) - d.y) > brush::slack_of(wide(d.radius))) { p.lacks = kNoGroundSeen; return false; }
        ++p.stood_at;
    }
    p.stood = p.stood_at >= points.size();
    return p.stood;
}

// How far the water is from the places that ask for it: samples of its surface around them, some in a tick, each known to all of them.
bool ObjectBrush::measure_shores(Part& p, std::int64_t until, bool whole) {
    if (p.shores.empty()) return true;
    float reach = 0;
    for (const brush::Entry& e : p.run->mind.set->entries) reach = std::max({reach, e.water.low, e.water.high});
    const float step = std::max(1.0f, reach / 32);
    const auto cell = [&](float v) { return core::saturate_cast<std::int32_t>(std::floor(v / step)); };
    const auto middle = [&](std::int32_t i) { return (static_cast<float>(i) + 0.5f) * step; };
    const auto sample = [](std::int32_t i, std::int32_t j) { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(i)) << 32 | static_cast<std::uint32_t>(j); };
    const std::int32_t around = core::saturate_cast<std::int32_t>(std::ceil(reach / step));
    const auto over = [&] { return !whole && platform::monotonic_ns() > until; };
    while (!p.shores.empty()) {
        const std::size_t most = whole ? kMostAsks : water_a_tick_;
        for (Part::Shore& s : p.shores) {
            if (s.listed) continue;
            if (p.samples.size() >= most) break;
            s.listed = true;
            for (std::int32_t i = cell(s.x) - around; i <= cell(s.x) + around; ++i)
                for (std::int32_t j = cell(s.z) - around; j <= cell(s.z) + around; ++j)
                    if (p.water.try_emplace(sample(i, j), Part::Wet::Unknown).second) p.samples.push_back({i, j, s.y});
        }
        if (!p.samples.empty()) {
            const std::size_t n = std::min(p.samples.size(), most);
            std::vector<DropQueryItem> items(n);
            for (std::size_t i = 0; i < n; ++i) {
                const Part::Sample& q = p.samples[i];
                items[i].lo = {middle(q.i), q.y, middle(q.j)};
                items[i].hi = {middle(q.i), q.y + kSky + reach, middle(q.j)};
            }
            DropQueryOptions how;
            how.water = WaterDropMode::Surface;
            how.wait = whole;
            how.left_out = left_out(&p);
            std::vector<DropQueryResult> found;
            const std::int64_t began = platform::monotonic_ns();
            batch_drop_ground(s_, {}, items, how, found);
            const std::int64_t took = platform::monotonic_ns() - began;
            if (!whole) {
                costs_.rays = std::max(costs_.rays, static_cast<std::uint32_t>(n));
                if (took > kAskNs / 2) water_a_tick_ = std::max<std::uint32_t>(water_a_tick_ / 2, 16);
                else if (took < kAskNs / 6 && n == water_a_tick_) water_a_tick_ = std::min(water_a_tick_ * 2, kMostAsks);
            }
            bool waits_for = false;
            for (std::size_t i = 0; i < n; ++i) {
                const Part::Sample q = p.samples.front();
                p.samples.pop_front();
                if (!whole && found[i].hit && found[i].pending) {
                    if (p.waters_ns == 0) p.waters_ns = began;
                    if (began - p.waters_ns < waits.mesh_ns) { p.samples.push_back(q); waits_for = true; continue; }
                }
                p.water[sample(q.i, q.j)] = found[i].hit && found[i].on_water ? Part::Wet::Wet : Part::Wet::Dry;
            }
            if (waits_for) return false;
        }
        while (!p.shores.empty() && p.shores.front().listed && !over()) {
            Part::Shore& s = p.shores.front();
            bool all = true;
            float nearest = std::numeric_limits<float>::infinity();
            for (std::int32_t i = cell(s.x) - around; i <= cell(s.x) + around && all; ++i)
                for (std::int32_t j = cell(s.z) - around; j <= cell(s.z) + around && all; ++j) {
                    const Part::Wet wet = p.water[sample(i, j)];
                    if (wet == Part::Wet::Wet) nearest = std::min(nearest, std::hypot(middle(i) - s.x, middle(j) - s.z));
                    all = wet != Part::Wet::Unknown;
                }
            if (!all) break;
            s.answer.ground.water = nearest;
            p.answers.push_back(s.answer);
            p.news = true;
            p.shores.pop_front();
        }
        if (over()) break;
    }
    return p.shores.empty();
}

bool ObjectBrush::ask_ground(Work& w, Part& p, bool whole) {
    if (p.asks.empty() && p.shores.empty()) return true;
    JAGE_PROFILE_ZONE("editor.paint.ground", "editor");
    SceneView& view = scene_view(s_);
    ecs::World* world = view.shown_world();
    if (world == nullptr) return false;
    const std::int64_t began = platform::monotonic_ns(), until = began + kAskNs;
    if (w.bring && w.world) {
        std::vector<std::uint32_t> wanted;
        std::uint32_t last = ~0u;
        std::size_t looked = 0;
        for (const brush::Mind::Ask& a : p.asks) {
            if (++looked > kMostAsks || wanted.size() == kChunksAtOnce) break;
            const std::uint32_t cell = cell_at(w, wide(a.x), wide(a.z));
            if (cell == last || cell == ~0u) continue;
            last = cell;
            if (const auto c = p.cells.find(cell); (c == p.cells.end() || !c->second.late) && std::find(wanted.begin(), wanted.end(), cell) == wanted.end()) wanted.push_back(cell);
        }
        // the last ones stay while the water around their places is looked for
        if (!wanted.empty()) bring_in(p, wanted);
    }
    std::vector<brush::Mind::Ask> now, later;
    std::vector<DropQueryItem> items;
    const std::size_t most = whole ? kMostAsks : asks_a_tick_;
    float reach = 0;
    const auto refuse = [&](const brush::Mind::Ask& a, brush::Refusal why) {
        brush::Mind::Answer answer;
        answer.spot = a.spot;
        answer.turn = a.turn;
        answer.ground.asked = true;
        answer.ground.refused = why;
        p.answers.push_back(answer);
        p.news = true;
    };
    for (std::size_t looked = 0; !p.asks.empty() && now.size() < most && looked < 2 * kMostAsks; ++looked) {
        const brush::Mind::Ask a = p.asks.front();
        p.asks.pop_front();
        if (const std::uint32_t cell = cell_at(w, wide(a.x), wide(a.z)); cell != ~0u) {
            const Cell& ground = p.cells[cell];
            if (ground.late) {
                refuse(a, brush::Refusal::Loading);
                if (w.again) p.lacks = "its ground did not load, so it stays as it is"; else say_left(w, ground_of(cell) + ": its ground did not load");
                continue;
            }
            if (!ground.here) { later.push_back(a); continue; }
        }
        DropQueryItem it;
        it.lo = {a.x - a.room, a.y - a.slack, a.z - a.room};
        it.hi = {a.x + a.room, a.from, a.z + a.room};
        items.push_back(it);
        now.push_back(a);
        reach = std::max(reach, a.from - a.y + 3 * a.slack + 10);
    }
    p.asks.insert(p.asks.begin(), later.begin(), later.end());
    if (!now.empty()) {
        DropQueryOptions how;
        how.reach = reach;
        how.align = true;
        how.water = WaterDropMode::Through;
        how.wait = whole;
        how.left_out = left_out(&p);
        std::vector<DropQueryResult> found, wet;
        batch_drop_ground(s_, {}, items, how, found);
        const bool water = has_water(*world);
        if (water) {
            for (std::size_t i = 0; i < items.size(); ++i) { items[i].lo[0] = items[i].hi[0] = now[i].x; items[i].lo[2] = items[i].hi[2] = now[i].z; }
            how.water = WaterDropMode::Surface;
            batch_drop_ground(s_, {}, items, how, wet);
        }
        const brush::Mind& mind = p.run->mind;
        const bool shores = water && std::any_of(mind.set->entries.begin(), mind.set->entries.end(), [](const brush::Entry& e) { return e.water.low > 0 || e.water.high > 0; });
        const std::int64_t at = platform::monotonic_ns();
        bool pending = false;
        for (std::size_t i = 0; i < now.size(); ++i) {
            const brush::Mind::Ask& a = now[i];
            const DropQueryResult& r = found[i];
            if (r.hit && (r.pending || r.highest_pending)) {
                pending = true;
                if (p.meshes_ns == 0) p.meshes_ns = at;
                if (at - p.meshes_ns < waits.mesh_ns) { p.asks.push_back(a); continue; }
                refuse(a, brush::Refusal::Loading);
                if (w.again) p.lacks = "a mesh of its ground did not load, so it stays as it is";
                continue;
            }
            if (!r.hit) { refuse(a, brush::Refusal::NoGround); continue; }
            brush::Mind::Answer answer;
            answer.spot = a.spot;
            answer.turn = a.turn;
            brush::Ground& g = answer.ground;
            g.asked = true;
            g.y = r.ground;
            g.nx = r.normal.x; g.ny = r.normal.y; g.nz = r.normal.z;
            const float rise = (std::fabs(g.nx) + std::fabs(g.nz)) / std::max(g.ny, 0.1f) * a.room;
            g.over = r.highest - r.ground - rise;
            g.layer = r.entity == 0 ? -2 : -1;
            g.mesh = r.entity != 0;
            if (const auto* mesh = g.mesh ? world->get_read<renderer::MeshRenderer>(ecs::Entity::from_id(r.entity)) : nullptr; mesh != nullptr) g.layers = mesh->layers;
            if (std::fabs(r.ground - a.y) > a.slack) g.refused = brush::Refusal::Covered;
            g.wet = water && wet[i].hit && wet[i].on_water;
            if (shores && g.refused == brush::Refusal::None && !g.wet) p.shores.push_back({answer, a.x, g.y, a.z, false});
            else p.answers.push_back(answer);
            p.news = true;
        }
        if (!pending) p.meshes_ns = 0;
        if (!whole) {
            costs_.rays = std::max(costs_.rays, static_cast<std::uint32_t>(now.size()));
            const std::int64_t took = platform::monotonic_ns() - began;
            if (took > kAskNs) asks_a_tick_ = std::max<std::uint32_t>(asks_a_tick_ / 2, 16);
            else if (took < kAskNs / 2 && now.size() == most) asks_a_tick_ = std::min(asks_a_tick_ * 2, kMostAsks);
        }
    }
    const bool dry = measure_shores(p, until, whole);
    return p.asks.empty() && dry;
}

// The scenes that take what is painted in a box: those of its grid chunks, the world's own where there is none.
void ObjectBrush::meet(const Work& w, Part& p, const brush::Box& box, bool paints) {
    const StreamedWorld* sw = w.world ? scene_view(s_).streamed() : nullptr;
    const auto add = [&](std::string document, std::uint32_t cell) {
        for (Area& a : p.areas) if (a.cell == cell && a.document == document) {
            if (paints && !a.paints) { a.paints = true; a.ready = false; a.listed = 0; }
            return;
        }
        Area a;
        a.document = std::move(document);
        a.cell = cell;
        a.paints = paints;
        p.areas.push_back(std::move(a));
        p.news = true;
    };
    const streaming::GridLookup* g = sw != nullptr ? &sw->index.grid() : nullptr;
    if (g == nullptr || g->nx <= 0 || g->nz <= 0) { add(w.document, ~0u); return; }
    const auto cell = [&](double v, double origin, std::int32_t n) { return static_cast<std::int32_t>(std::clamp(std::floor((v - origin) * g->inv_cell), -1.0, static_cast<double>(n))); };
    const std::int32_t x0 = cell(box.x0, g->origin_x, g->nx), x1 = cell(box.x1, g->origin_x, g->nx), z0 = cell(box.z0, g->origin_z, g->nz), z1 = cell(box.z1, g->origin_z, g->nz);
    if (x0 < 0 || z0 < 0 || x1 >= g->nx || z1 >= g->nz) add(sw->name, ~0u);
    for (std::int32_t z = std::max(z0, 0); z <= std::min(z1, g->nz - 1); ++z)
        for (std::int32_t x = std::max(x0, 0); x <= std::min(x1, g->nx - 1); ++x) {
            const std::uint32_t chunk = static_cast<std::uint32_t>(z) * static_cast<std::uint32_t>(g->nx) + static_cast<std::uint32_t>(x);
            if (sw->index.name(chunk).empty()) add(sw->name, ~0u); else add(sw->unit_document(chunk), chunk);
        }
}

brush::Region ObjectBrush::region_of(const Work& w, const Area& a) {
    brush::Region r;
    const StreamedWorld* sw = w.world ? scene_view(s_).streamed() : nullptr;
    const streaming::GridLookup* g = sw != nullptr ? &sw->index.grid() : nullptr;
    if (g == nullptr || g->nx <= 0 || g->nz <= 0) return r;
    const auto of = [&](std::uint32_t chunk) {
        const double x = g->origin_x + static_cast<double>(chunk % static_cast<std::uint32_t>(g->nx)) * g->cell, z = g->origin_z + static_cast<double>(chunk / static_cast<std::uint32_t>(g->nx)) * g->cell;
        return brush::Box{x, z, x + g->cell, z + g->cell};
    };
    r.limited = true;
    if (a.cell != ~0u) { r.cells.push_back(of(a.cell)); return r; }
    r.outside = true;
    r.grid = {g->origin_x, g->origin_z, g->origin_x + static_cast<double>(g->nx) * g->cell, g->origin_z + static_cast<double>(g->nz) * g->cell};
    for (std::uint32_t chunk = 0; chunk < sw->index.grid_chunk_count(); ++chunk) if (sw->index.name(chunk).empty()) r.cells.push_back(of(chunk));
    return r;
}

// ---- the chunks that hold a set's objects ----------------------------------------------------------------------------------------

void ObjectBrush::Search::run() {
    JAGE_PROFILE_ZONE("editor.paint.search", "editor");
    const schema::ReadScope reads("editor");
    std::string named = set.empty() ? std::string() : core::json::write_line(Value(set));
    while (!named.empty() && named.back() == '\n') named.pop_back();
    scene::Project from;
    std::string error, folder;
    if (!closed.empty() && !from.open(project, error)) closed.clear();
    for (const std::string& document : closed) {
        if (cancel.load()) break;
        if (!from.scene_path(document, "", folder, error)) continue;
        std::vector<platform::FileInfo> files;
        const std::string objects = platform::join(folder, "objects");
        if (platform::is_directory(objects) && platform::list_directory(objects, files)) for (const platform::FileInfo& f : files) {
            std::string text;
            if (f.directory || !f.name.ends_with(".json") || !platform::read_text(platform::join(objects, f.name), text)) continue;
            if (text.find("\"PaintedObjects\"") == std::string::npos || text.find(named) == std::string::npos) continue;
            found.push_back(document);
            break;
        }
        looked.fetch_add(1);
    }
    over.store(true, std::memory_order_release);
    platform::wake_events();
}

void ObjectBrush::Run::round() {
    mind.round();
    over.store(true, std::memory_order_release);
    platform::wake_events();
}

}  // namespace jage::editor
