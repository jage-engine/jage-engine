// The box of a graph chunk while its objects are edited, the chunks that stay in for the editing, and the way back to a chunk.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "brush_box.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/space.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

// Whether a command's name is a component that places an object or gives it its shape, a field of one or an override of one.
bool places_or_shapes(std::string_view name) {
    for (const std::string_view type : {"Transform", "WorldPosition", "AffineTransform", "MeshRenderer", "CsgBrush"}) {
        if (name == type || (name.starts_with(type) && name.substr(type.size()).starts_with('/'))) return true;
        if (name.find("/" + std::string(type) + "/") != std::string_view::npos) return true;
    }
    return false;
}

// The objects of the document a command placed, moved or gave another shape.
void placed_by(const scene::Document& doc, const scene::Command& c, std::vector<scene::LocalId>& out) {
    using T = scene::CommandType;
    if (c.type == T::Batch) { for (const scene::Command& x : c.batch) placed_by(doc, x, out); return; }
    scene::LocalId id = c.target;
    if (c.type == T::CreateEntity && !id.valid())
        if (const Value* held = c.payload.find("id"); held != nullptr && held->type() == core::json::Type::String) id = scene::LocalId::parse(held->as_string());
    const bool value = c.type == T::SetComponent || c.type == T::RemoveComponent || c.type == T::SetProperty || c.type == T::SetOverride || c.type == T::ClearOverride;
    if (c.type != T::CreateEntity && c.type != T::InstantiatePrefab && c.type != T::Reparent && !(value && places_or_shapes(c.name))) return;
    if (doc.find(id) != nullptr && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
}

std::string metres(double v) {
    char text[48];
    if (v >= 1000) std::snprintf(text, sizeof text, "%.1f km", v / 1000);
    else std::snprintf(text, sizeof text, v < 10 ? "%.1f m" : "%.0f m", v);
    return text;
}
std::string box_text(const scene::ChunkBounds& b) {
    char text[200];
    std::snprintf(text, sizeof text, "%.2f, %.2f, %.2f to %.2f, %.2f, %.2f", b.min[0], b.min[1], b.min[2], b.max[0], b.max[1], b.max[2]);
    return text;
}
Value box_json(const scene::ChunkBounds& b) {
    const auto triple = [](const double* v) { return Value(Array{Value(v[0]), Value(v[1]), Value(v[2])}); };
    return Value(Object{{"min", triple(b.min)}, {"max", triple(b.max)}});
}
std::string in_quotes(std::string_view name) { return "\"" + std::string(name) + "\""; }

// The box around what counts, whole metres with room beside it; `room` false: just around it. `grow`: never smaller than `was`.
scene::ChunkBounds box_around(const streaming::SpaceReach& held, const scene::ChunkBounds& was, bool room, bool grow) {
    scene::ChunkBounds next = was;
    for (int a = 0; a < 3; ++a) {
        const double lo = room ? std::floor(held.min[a] - streaming::kSpaceMargin) : held.min[a];
        const double hi = room ? std::ceil(held.max[a] + streaming::kSpaceMargin) : held.max[a];
        if (!grow || held.min[a] < was.min[a]) next.min[a] = lo;
        if (!grow || held.max[a] > was.max[a]) next.max[a] = hi;
    }
    return next;
}

double off_axis(double at, double lo, double hi) noexcept { return at < lo ? lo - at : at > hi ? at - hi : 0; }

}  // namespace

streaming::MeshBox StreamedWorld::mesh_box() {
    return [this, kept = std::make_shared<assets::KeptModels>()](const scene::Document& doc, const scene::Entity& e, double lo[3], double hi[3]) {
        const assets::KeepModels keep(*kept);
        const auto take = [&](const schema::Vec3& a, const schema::Vec3& b) {
            const float from[3] = {a.x, a.y, a.z}, to[3] = {b.x, b.y, b.z};
            for (int i = 0; i < 3; ++i) { lo[i] = static_cast<double>(from[i]); hi[i] = static_cast<double>(to[i]); }
            return true;
        };
        if (e.components.contains("CsgBrush")) return brush_box(doc, e.id, lo, hi);
        const auto drawn = e.components.find("MeshRenderer");
        const Value* named = drawn != e.components.end() ? drawn->second.find("mesh") : nullptr;
        if (named == nullptr || named->type() != core::json::Type::String || named->as_string().size() != 16) return false;
        const std::uint64_t mesh = std::strtoull(named->as_string().c_str(), nullptr, 16);
        schema::Vec3 a{}, b{};
        if (mesh == 0) return false;
        if (renderer_ != nullptr && renderer_->mesh_bounds(mesh, a, b)) return take(a, b);
        if (mesh_boxes_seen_ != s.assets_written()) { mesh_boxes_.clear(); mesh_boxes_seen_ = s.assets_written(); }
        auto it = mesh_boxes_.find(mesh);
        if (it == mesh_boxes_.end()) {
            std::optional<std::pair<schema::Vec3, schema::Vec3>> read;
            if (s.assets() != nullptr) {
                const auto lock = s.asset_lock();
                std::vector<assets::MeshPrimitive> parts;
                core::Sha256 hash;
                std::string error;
                if (assets::load_model_primitives(*s.assets(), assets::AssetId{mesh}, parts, hash, error, assets::AssetRequester::engine("editor", "chunk box")))
                    for (const assets::MeshPrimitive& p : parts) {
                        const schema::Vec3 pa{p.bounds_min.x, p.bounds_min.y, p.bounds_min.z}, pb{p.bounds_max.x, p.bounds_max.y, p.bounds_max.z};
                        if (!read) { read.emplace(pa, pb); continue; }
                        read->first = {std::min(read->first.x, pa.x), std::min(read->first.y, pa.y), std::min(read->first.z, pa.z)};
                        read->second = {std::max(read->second.x, pb.x), std::max(read->second.y, pb.y), std::max(read->second.z, pb.z)};
                    }
            }
            it = mesh_boxes_.emplace(mesh, read).first;
        }
        return it->second.has_value() && take(it->second->first, it->second->second);
    };
}

std::uint32_t StreamedWorld::box_meets(std::uint32_t chunk, const scene::ChunkBounds& box) const {
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        if (c == chunk || !index.is_graph(c)) continue;
        const streaming::ChunkRecord& r = index.record(c);
        bool apart = false;
        for (int a = 0; a < 3; ++a) apart = apart || streaming::round_down(box.min[a]) >= r.max[a] || r.min[a] >= streaming::round_up(box.max[a]);
        if (!apart) return c;
    }
    return streaming::kNoChunk;
}

OpenDocument* StreamedWorld::box_document(std::uint32_t chunk, std::string& error) {
    const std::string document = unit_document(chunk);
    const bool was_open = s.document(document) != nullptr;
    OpenDocument* d = s.load_scene(document, false, error);
    if (d != nullptr && !was_open) picked_.insert(chunk);  // it closes again when nothing holds it
    return d;
}

void StreamedWorld::grow_box(OpenDocument& d, std::uint32_t chunk, const scene::Command& command, scene::LocalId created) {
    JAGE_PROFILE_ZONE("editor.world.grow-box", "editor");
    std::vector<scene::LocalId> ids;
    placed_by(*d.doc, command, ids);
    if (created.valid() && d.doc->find(created) != nullptr && std::find(ids.begin(), ids.end(), created) == ids.end()) ids.push_back(created);
    if (ids.empty()) return;
    const std::string chunk_name = in_quotes(index.name(chunk));
    std::string error;
    OpenDocument* base = box_document(chunk, error);
    if (base == nullptr) { s.log(core::Severity::Warning, "editor", "the box of chunk " + chunk_name + " stays as it is: " + error); return; }
    const scene::ChunkBounds was = base->doc->bounds();
    if (!was.set) return;
    scene::PrefabCache cache;
    const scene::PrefabLoader load = s.prefab_loader(cache);
    streaming::PrefabSource prefabs(*project, load);
    std::vector<streaming::Extent> objects;
    streaming::extents(*d.doc, ids, prefabs, load, mesh_box(), objects);
    const streaming::SpaceFit fit = streaming::space_fit(objects, was.min, was.max);
    if (fit.held.any) {
        scene::ChunkBounds next = box_around(fit.held, was, true, true);
        if (!(next == was)) {
            std::uint32_t other = box_meets(chunk, next);
            if (other != streaming::kNoChunk) { next = box_around(fit.held, was, false, true); other = box_meets(chunk, next); }
            if (other != streaming::kNoChunk) {
                s.log(core::Severity::Warning, "editor", "the box of chunk " + chunk_name + " does not grow around what was placed: it would reach into chunk " + in_quotes(index.name(other)) +
                      ". Objects outside the box are not loaded for a camera beside them");
            } else if (const scene::Result r = s.apply_joined(*base, scene::cmd_set_bounds(next)); !r.ok) {
                s.log(core::Severity::Warning, "editor", "the box of chunk " + chunk_name + " stays as it is: " + r.reason);
            }
        }
    }
    if (!fit.away.empty())
        s.log(core::Severity::Warning, "editor", in_quotes(objects[fit.away.front()].name) + (fit.away.size() > 1 ? " and " + std::to_string(fit.away.size() - 1) + " more objects stand" : std::string(" stands")) +
              " too far outside chunk " + chunk_name + " for its box to grow around: not loaded for a camera there. world.fit_bounds with far sets a box that holds it");
}

void StreamedWorld::follow_boxes(ecs::World& world) {
    bool moved = false;
    for (const auto& d : s.documents()) {
        if (d->doc == nullptr || !d->doc->bounds().set || !s.in_edited_chunk(d->name)) continue;
        const std::uint32_t chunk = document_unit(d->name);
        if (chunk == streaming::kNoChunk || chunk >= index.chunk_count() || !index.is_graph(chunk)) continue;
        const scene::ChunkBounds& box = d->doc->bounds();
        const streaming::ChunkRecord& now = index.record(chunk);
        streaming::ChunkRecord next = now;
        streaming::graph_space(next, index.grid(), box.min, box.max);
        if (std::equal(std::begin(next.min), std::end(next.min), std::begin(now.min)) && std::equal(std::begin(next.max), std::end(next.max), std::begin(now.max))) continue;
        if (const auto it = boxes_refused_.find(chunk); it != boxes_refused_.end() && it->second == box) continue;
        std::string error;
        if (!index.set_space(chunk, box.min, box.max, error)) {
            boxes_refused_[chunk] = box;
            s.log(core::Severity::Warning, "editor", "the new box of chunk " + in_quotes(index.name(chunk)) + " is not in use: " + error);
            continue;
        }
        boxes_refused_.erase(chunk);
        moved = true;
    }
    if (!moved) return;
    residency.places_changed();
    if (renderer_ != nullptr) renderer_->set_occlusion_graph(world, renderer::world_index_occlusion_graph(index));
}

void StreamedWorld::keep_edited() {
    std::vector<std::uint32_t> held;
    const auto hold = [&](std::string_view document) {
        const std::uint32_t unit = s.in_edited_chunk(document) ? document_unit(document) : streaming::kNoChunk;
        if (unit != streaming::kNoChunk && index.unit_present(unit) && std::find(held.begin(), held.end(), unit) == held.end()) held.push_back(unit);
    };
    if (options.kept != 0) {
        for (const std::string& at : s.edited_places()) hold(at);
        for (const auto& d : s.documents()) if (d->dirty) hold(d->name);
        if (written_ < index.unit_count()) hold(unit_document(written_));
        for (const auto& d : s.documents()) if (d->by_name) hold(d->name);
    }
    kept_.clear();
    std::vector<std::uint32_t> left;
    std::uint64_t bytes = 0;
    for (const std::uint32_t unit : held) {
        const std::uint64_t own = residency.stored_bytes(unit);
        if (kept_.size() >= options.kept || (!kept_.empty() && bytes + own > profile.memory_budget / 2)) { left.push_back(unit); continue; }
        bytes += own;
        kept_.push_back(unit);
    }
    if (left.empty()) over_kept_ = false;
    else if (!std::exchange(over_kept_, true))
        s.log(core::Severity::Info, "editor", std::to_string(kept_.size()) + " edited or open chunks stay loaded away from the camera, more would fill the memory: " + in_quotes(index.unit_name(left.front())) +
              (left.size() > 1 ? " and " + std::to_string(left.size() - 1) + " more load and unload with the camera. Their" : std::string(" loads and unloads with the camera. Its")) + " edits are kept");
    residency.keep_units(kept_);
}

void StreamedWorld::part_box(std::uint32_t chunk, double lo[3], double hi[3]) const {
    const streaming::ChunkRecord& r = index.record(chunk);
    for (int a = 0; a < 3; ++a) { lo[a] = static_cast<double>(r.min[a]); hi[a] = static_cast<double>(r.max[a]); }
    if (index.is_graph(chunk)) return;
    const streaming::GridLookup& g = index.grid();
    lo[0] = g.origin_x + static_cast<double>(r.x) * g.cell;
    lo[2] = g.origin_z + static_cast<double>(r.z) * g.cell;
    hi[0] = lo[0] + g.cell;
    hi[2] = lo[2] + g.cell;
}

double StreamedWorld::part_distance(std::uint32_t chunk, const Camera& c) const {
    double lo[3], hi[3];
    part_box(chunk, lo, hi);
    const double at[3] = {static_cast<double>(c.x), static_cast<double>(c.y), static_cast<double>(c.z)};
    double sum = 0;
    for (int a = 0; a < 3; ++a) { const double off = off_axis(at[a], lo[a], hi[a]); sum += off * off; }
    return std::sqrt(sum);
}

Camera camera_in_grid(const ecs::World* world, Camera c) {
    if (world == nullptr || scene::find_scene_origin(*world) == nullptr) return c;
    const core::Vec3d at = scene::GridFrame(*world).from_local({c.x, c.y, c.z});
    c.x = static_cast<float>(at.x), c.y = static_cast<float>(at.y), c.z = static_cast<float>(at.z);
    return c;
}

StreamedWorld::NearPart StreamedWorld::nearest_part(const Camera& c) const {
    NearPart best;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) {
        const std::uint32_t chunk = index.unit_chunk(u);
        if (!index.unit_present(u) || residency.state(u) == streaming::ChunkState::Failed) continue;
        const double distance = part_distance(chunk, c);
        if (best.chunk == streaming::kNoChunk || distance < best.distance) best = {chunk, distance};
    }
    return best;
}

bool StreamedWorld::nothing_at(const ecs::World& world, const Camera& c) const {
    if (opening() || !settled()) return false;
    if (terrain.terrain && terrain.terrain->counters().resident != 0) return false;
    const double reach = static_cast<double>(options.activate_radius + 1) * index.grid().cell;
    const Camera in_grid = camera_in_grid(&world, c);
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) if (residency.activated(u) && part_distance(index.unit_chunk(u), in_grid) <= reach) return false;
    for (const ecs::Entity e : always) {
        if (!world.alive(e) || world.get_read<renderer::MeshRenderer>(e) == nullptr) continue;
        const scene::LocalToWorld* at = world.get_read<scene::LocalToWorld>(e);
        if (at == nullptr) continue;
        const double dx = static_cast<double>(at->value.m[12] - c.x), dy = static_cast<double>(at->value.m[13] - c.y), dz = static_cast<double>(at->value.m[14] - c.z);
        if (dx * dx + dy * dy + dz * dz <= reach * reach) return false;
    }
    return true;
}

std::string StreamedWorld::nothing_text(const Camera& c, bool& way_back) const {
    way_back = false;
    const std::uint32_t here = index.locate(static_cast<double>(c.x), static_cast<double>(c.y), static_cast<double>(c.z));
    if (here != streaming::kNoChunk && residency.state(here) == streaming::ChunkState::Failed) return "Chunk " + in_quotes(index.name(here)) + " did not load here: the Console says why.";
    const NearPart nearest = nearest_part(c);
    if (nearest.chunk == streaming::kNoChunk) return "Nothing is loaded here: no chunk of this world has objects.";
    way_back = true;
    return "Nothing is loaded here. The nearest part of the world is " + in_quotes(index.name(nearest.chunk)) + ", " + metres(nearest.distance) + " away.";
}

void StreamedWorld::look_into(std::uint32_t chunk, Camera& c) const {
    double lo[3], hi[3];
    part_box(chunk, lo, hi);
    double at[3] = {static_cast<double>(c.x), static_cast<double>(c.y), static_cast<double>(c.z)};
    for (int a = 0; a < 3; ++a) { const double in = std::min(1.0, 0.1 * (hi[a] - lo[a])); at[a] = std::clamp(at[a], lo[a] + in, hi[a] - in); }
    if (!index.is_graph(chunk)) at[1] = std::clamp(static_cast<double>(c.y), hi[1] + 2, hi[1] + 2 + index.grid().cell);  // over the ground of a cell
    const double to[3] = {(lo[0] + hi[0]) / 2 - at[0], (lo[1] + hi[1]) / 2 - at[1], (lo[2] + hi[2]) / 2 - at[2]};
    const double level = std::hypot(to[0], to[2]), length = std::hypot(level, to[1]);
    c.x = static_cast<float>(at[0]);
    c.y = static_cast<float>(at[1]);
    c.z = static_cast<float>(at[2]);
    if (length < 0.01) return;
    if (level > 1e-6) c.yaw = static_cast<float>(std::atan2(to[0], -to[2]));
    c.pitch = static_cast<float>(std::clamp(std::atan2(to[1], level), -1.5, 1.5));
    c.focus = static_cast<float>(length);
}

void StreamedWorld::fit_reads(std::uint32_t chunk, FitRead& out) {
    for (std::uint32_t u = chunk; u < index.unit_count(); u += index.chunk_count()) {
        const std::string document = unit_document(u);
        if (const OpenDocument* const open = s.document(document); open != nullptr) out.open.push_back(std::make_shared<const scene::Document>(open->doc->copy()));
        else if (u == chunk || index.unit_present(u)) out.names.push_back(document);
    }
}

void StreamedWorld::FitRead::run(const std::shared_ptr<const platform::ResolvedRoot>& root) {
    const schema::ReadScope scope("editor");
    scene::Project own;
    if (!own.open(root, error)) return;
    const scene::PrefabLoader load = scene::project_prefab_loader(own, prefabs);
    std::vector<scene::Issue> issues;
    const auto prefabs_of = [&](const scene::Document& doc) { scene::Document expanded; (void)scene::expand_prefabs(doc, load, expanded, issues, prefabs); };
    for (const std::string& unit : names) {
        std::string why;
        scene::Document& doc = closed[unit];
        if (!own.load_document(unit, doc, issues, why)) { error = "cannot read " + unit + (why.empty() ? std::string() : ": " + why); return; }
        prefabs_of(doc);
    }
    for (const auto& doc : open) prefabs_of(*doc);
}

bool StreamedWorld::fit_box(std::uint32_t chunk, bool far, FitRead& read, BoxFit& out, std::string& error) {
    if (error = read.error; !error.empty()) return false;
    const auto document_of = [&](const std::string& unit) -> const scene::Document* {
        if (const OpenDocument* const open = s.document(unit); open != nullptr) return open->doc.get();
        const auto it = read.closed.find(unit);
        return it != read.closed.end() ? &it->second : nullptr;
    };
    const scene::Document* const base = document_of(unit_document(chunk));
    if (base == nullptr) { error = "chunk " + std::string(index.name(chunk)) + " was closed meanwhile"; return false; }
    out.was = base->bounds();
    if (!out.was.set) { error = "chunk " + std::string(index.name(chunk)) + " declares no bounds"; return false; }
    const scene::PrefabLoader load = s.prefab_loader(read.prefabs);
    streaming::PrefabSource prefabs(*project, load);
    std::vector<streaming::Extent> objects;
    for (std::uint32_t u = chunk; u < index.unit_count(); u += index.chunk_count()) {
        const std::string unit = unit_document(u);
        const scene::Document* const doc = document_of(unit);
        if (doc != nullptr) streaming::extents(*doc, {}, prefabs, load, mesh_box(), objects);
        else if (index.unit_present(u)) { error = unit + " was closed meanwhile"; return false; }
    }
    streaming::SpaceFit fit = streaming::space_fit(objects, out.was.min, out.was.max);
    for (const std::size_t i : fit.hulls) out.by_position.push_back(objects[i].name);
    for (const std::size_t i : fit.away) {
        if (far) fit.held.add(objects[i].at, objects[i].at, objects[i].name);
        else out.left_out.push_back(objects[i].name);
    }
    if (!fit.held.any) { error = "chunk " + std::string(index.name(chunk)) + " has no object its box could hold"; return false; }
    out.held = fit.held;
    out.next = box_around(fit.held, out.was, true, false);
    out.meets = box_meets(chunk, out.next);
    if (out.meets == streaming::kNoChunk) return true;
    const scene::ChunkBounds tight = box_around(fit.held, out.was, false, false);
    if (tight.min[0] < tight.max[0] && tight.min[1] < tight.max[1] && tight.min[2] < tight.max[2] && box_meets(chunk, tight) == streaming::kNoChunk) { out.next = tight; out.meets = streaming::kNoChunk; }
    return true;
}

// What the box check of `d` looks at: closed documents by their names, open ones as they are now.
std::vector<BoxCheck> boxes_of(Session& s, const OpenDocument& d) {
    std::vector<BoxCheck> out;
    const StreamedWorld* const w = scene_view(s).streamed();
    if (d.doc->kind() == scene::DocumentKind::Scene) return out;
    const auto part = [&](const std::string& name) {
        const OpenDocument* const open = s.document(name);
        return BoxCheck::Part{name, open != nullptr ? std::make_shared<const scene::Document>(open->doc->copy()) : nullptr};
    };
    if (w != nullptr && s.in_edited_world(d.name)) {
        const std::uint32_t own = d.name == w->name ? streaming::kNoChunk : w->document_unit(d.name);
        if (own == streaming::kNoChunk && d.name != w->name) return out;
        for (std::uint32_t c = 0; c < w->index.chunk_count(); ++c) {
            if (!w->index.is_graph(c) || (own != streaming::kNoChunk && w->index.unit_chunk(own) != c)) continue;
            BoxCheck& box = out.emplace_back(BoxCheck{part(w->unit_document(c)), {}});
            for (std::uint32_t u = c; u < w->index.unit_count(); u += w->index.chunk_count())
                if (const std::string name = w->unit_document(u); w->index.unit_present(u) || s.document(name) != nullptr) box.units.push_back(part(name));
        }
        return out;
    }
    if (d.doc->kind() != scene::DocumentKind::Chunk) return out;
    const std::size_t at = d.name.find('@');
    out.push_back(BoxCheck{part(at != std::string::npos ? d.name.substr(0, at) : d.name), {part(d.name)}});
    return out;
}

std::vector<std::string> outside_boxes(const scene::Project& project, const std::vector<BoxCheck>& boxes) {
    std::vector<std::string> out;
    streaming::PrefabSource prefabs(project);
    const auto with = [&](const BoxCheck::Part& p, const auto& then) {
        if (p.open != nullptr) { then(*p.open); return; }
        scene::Document closed;
        std::vector<scene::Issue> issues;
        std::string why;
        if (project.load_document(p.name, closed, issues, why)) then(closed);
    };
    for (const BoxCheck& b : boxes) {
        scene::ChunkBounds box;
        with(b.base, [&](const scene::Document& doc) { box = doc.bounds(); });
        if (!box.set) continue;
        for (const BoxCheck::Part& u : b.units)
            with(u, [&](const scene::Document& doc) {
                std::vector<streaming::Extent> objects;
                streaming::extents(doc, {}, prefabs, {}, {}, objects);
                if (const std::string text = streaming::outside_text(streaming::reach_of(objects), box.min, box.max); !text.empty()) out.push_back(u.name + ": " + text);
            });
    }
    return out;
}

namespace {

// The chunk a command names, by its name, its document's or one of its layers'.
std::uint32_t named_chunk(const StreamedWorld& w, const std::string& given) {
    const std::uint32_t by_document = w.document_unit(given);
    const std::uint32_t unit = by_document != streaming::kNoChunk ? by_document : w.document_unit(w.name + "/" + given);
    return unit != streaming::kNoChunk ? w.index.unit_chunk(unit) : streaming::kNoChunk;
}

Value names_json(const std::vector<std::string>& names) {
    Array out;
    for (const std::string& n : names) out.emplace_back(Value(n));
    return Value(std::move(out));
}

CommandResult world_go_to(Session& s, const CommandArgs& a) {
    const StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr) return CommandResult::fail("no streamed world is open: world.open first");
    const std::string given = a.str("chunk");
    const ecs::World* world = scene_view(s).shown_world();
    Camera to = camera_in_grid(world, s.camera);
    const std::uint32_t chunk = given.empty() ? w->nearest_part(to).chunk : named_chunk(*w, given);
    if (chunk == streaming::kNoChunk) return CommandResult::fail(given.empty() ? "no chunk of world " + w->name + " has objects" : "world " + w->name + " has no chunk " + given);
    w->look_into(chunk, to);
    if (world != nullptr && scene::find_scene_origin(*world) != nullptr) {
        const schema::Vec3 at = scene::to_local(*world, scene::GridFrame(*world).to_world({static_cast<double>(to.x), static_cast<double>(to.y), static_cast<double>(to.z)}));
        to.x = at.x, to.y = at.y, to.z = at.z;
    }
    s.camera = to;
    s.camera_moved();
    const auto at = [](float v) { return Value(static_cast<double>(v)); };
    return CommandResult::success(Value(Object{{"chunk", Value(std::string(w->index.name(chunk)))}, {"camera", Value(Array{at(s.camera.x), at(s.camera.y), at(s.camera.z)})}}));
}

CommandResult box_fitted(Session& s, StreamedWorld* w, const CommandArgs& a, std::uint32_t chunk, const std::string& name, StreamedWorld::FitRead& read) {
    std::string error;
    StreamedWorld::BoxFit fit;
    if (!w->fit_box(chunk, a.flag("far"), read, fit, error)) return CommandResult::fail(error);
    const bool other = !(fit.next == fit.was);
    const std::string meets = fit.meets != streaming::kNoChunk ? std::string(w->index.name(fit.meets)) : std::string();
    const std::string text = "Box of chunk " + in_quotes(name) + ": now " + box_text(fit.was) + (other ? "; around its objects " + box_text(fit.next) : std::string("; it fits its objects"));
    bool apply = a.flag("apply");
    if (apply && !meets.empty()) return CommandResult::fail(text + ". That would reach into chunk " + in_quotes(meets));
    if (!apply && other && meets.empty() && s.ask_fit_bounds && !s.asks_nobody()) apply = s.ask_fit_bounds(text + "\n\nOne Undo brings the old box back.");
    if (apply && other) {
        if (const auto closed = read.closed.find(w->unit_document(chunk)); closed != read.closed.end()) s.keep_read(closed->first, std::make_unique<scene::Document>(std::move(closed->second)), {});
        OpenDocument* base = w->box_document(chunk, error);
        if (base == nullptr) return CommandResult::fail(error);
        if (const scene::Result r = s.apply_in_world(*base, scene::cmd_set_bounds(fit.next)); !r.ok) return CommandResult::fail(r.reason);
    }
    s.log(core::Severity::Info, "editor", text + (apply && other ? ". Set" : other ? ". Not changed" : ""));
    const auto sides = [](const std::string* of) { return Value(Array{Value(of[0]), Value(of[1]), Value(of[2])}); };
    Object o{{"chunk", Value(name)}, {"old", box_json(fit.was)}, {"new", box_json(fit.next)}, {"changes", Value(other)}, {"applied", Value(apply && other)},
             {"sides", Value(Object{{"min", sides(fit.held.low)}, {"max", sides(fit.held.high)}})}, {"by_position", names_json(fit.by_position)}, {"left_out", names_json(fit.left_out)}};
    if (!meets.empty()) o.emplace_back("meets", Value(meets));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult world_fit_bounds(Session& s, const CommandArgs& a) {
    StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr) return CommandResult::fail("no streamed world is open: world.open first");
    if (s.playing()) return CommandResult::fail("stop play mode first");
    const std::string given = a.str("chunk");
    std::uint32_t chunk = streaming::kNoChunk;
    if (!given.empty()) {
        chunk = named_chunk(*w, given);
        if (chunk == streaming::kNoChunk) return CommandResult::fail("world " + w->name + " has no chunk " + given);
    } else {
        const std::uint32_t unit = s.active() != nullptr ? w->document_unit(s.active()->name) : streaming::kNoChunk;
        chunk = unit != streaming::kNoChunk ? w->index.unit_chunk(unit) : w->index.locate(static_cast<double>(s.camera.x), static_cast<double>(s.camera.y), static_cast<double>(s.camera.z));
        if (chunk == streaming::kNoChunk) return CommandResult::fail("chunk names the graph chunk whose box to fit: none is active and the camera is in none");
    }
    const std::string name(w->index.name(chunk));
    if (!w->index.is_graph(chunk)) return CommandResult::fail("chunk " + name + " is a cell of the grid and has no box of its own");
    const auto read = std::make_shared<StreamedWorld::FitRead>();
    w->fit_reads(chunk, *read);
    return looked_first(s, "world.fit_bounds", a, "Read the objects of chunk " + name, [read, root = s.resolved_root()] { read->run(root); }, [read, a, chunk, name, world = w->name](Session& to) {
        StreamedWorld* const now = scene_view(to).streamed();
        return now != nullptr && now->name == world && chunk < now->index.chunk_count() && now->index.name(chunk) == name ? box_fitted(to, now, a, chunk, name, *read) : CommandResult::fail("the world was closed");
    });
}

constexpr CommandParam kGoTo[] = {{"chunk", "string", "the chunk to look into (the nearest one with objects)", false, true}};
constexpr CommandParam kFitBounds[] = {
    {"chunk", "string", "the graph chunk (the active document's, else the one around the camera)", false, true},
    {"apply", "bool", "set the new box, as one undo step; without it the command only shows both"},
    {"far", "bool", "also hold objects that stand farther outside than a box grows by itself"},
};

}  // namespace

JAGE_EDITOR_COMMAND("world.go_to", "Go to Nearest Chunk", "View", "", "moves the camera into a chunk of the streamed world, the nearest one unless named, where its objects are loaded", kGoTo, &world_go_to, true, false, false, None);
JAGE_EDITOR_COMMAND("world.fit_bounds", "Fit Chunk Box to Objects", "Tools", "", "shows the box of a graph chunk beside the one around its objects, and sets it when told to", kFitBounds, &world_fit_bounds, true, false, true, None);

}  // namespace jage::editor
