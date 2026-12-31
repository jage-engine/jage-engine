#include "terrain_copy_objects.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>

#include "brush_box.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/geo/geo.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/space.hpp"

namespace jage::editor {
namespace {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

bool numbers(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = v->as_array()[i].as_double();
    }
    return true;
}
double as_float(double v) { return static_cast<double>(static_cast<float>(v)); }
Value floats(std::initializer_list<double> values) {
    Array a;
    for (const double v : values) a.emplace_back(as_float(v));
    return Value(std::move(a));
}

// The turn from +x towards +z, which is a negative one about +Y; exact at whole quarters.
core::Quatd turn_of(const tr::CopySpec& spec, const tr::CopyTransform& pose) {
    constexpr double kHalf = 0.70710678118654752440, kPi = 3.14159265358979323846;
    switch (pose.quarters) {
        case 0: return {};
        case 1: return {0, -kHalf, 0, kHalf};
        case 2: return {0, -1, 0, 0};
        case 3: return {0, kHalf, 0, kHalf};
        default: break;
    }
    double s = 0, c = 1;
    core::detmath::sincos(core::detmath::fmod(spec.angle, 360.0) * (kPi / 360.0), s, c);
    return {0, -s, 0, c};
}

using Name = std::function<void(Value& text, bool sure)>;  // sure: the schema says the text names an object
void each_text(Value& v, const Name& fn) {
    if (v.type() == Type::String) { if (!v.as_string().empty()) fn(v, false); }
    else if (v.type() == Type::Array) { for (Value& x : v.as_array()) each_text(x, fn); }
    else if (v.type() == Type::Object) { for (auto& [key, x] : v.as_object()) each_text(x, fn); }
}
void component_names(std::string_view type, Value& value, const Name& fn) {
    if (const schema::Type* st = schema::find_type(type); st != nullptr) streaming::each_ref(*st, value, [&](Value& text) { fn(text, true); });
    else each_text(value, fn);
}
// An override's path ends with a component and its field, a child's too.
void override_names(std::string_view path, Value& value, const Name& fn) {
    const std::size_t field = path.rfind('/');
    if (field == std::string_view::npos) return;
    const std::size_t type = field == 0 ? std::string_view::npos : path.rfind('/', field - 1), from = type == std::string_view::npos ? 0 : type + 1;
    if (schema::find_type(path.substr(from, field - from)) == nullptr) { each_text(value, fn); return; }
    scene::Override one{std::string(path), std::move(value)};
    streaming::each_override_ref(one, [&](Value& text) { fn(text, true); });
    value = std::move(one.value);
}

struct Field { std::string_view type, name; Value value; };
void write_field(Value& payload, const Field& f) {
    Value& components = *payload.find("components");
    if (Value* own = components.find(f.type); own != nullptr) { own->set(f.name, f.value); return; }
    Value* const prefab = payload.find("prefab");
    Value* const overrides = prefab != nullptr ? prefab->find("overrides") : nullptr;
    if (overrides == nullptr) { components.set(f.type, Value(Object{{std::string(f.name), f.value}})); return; }
    const std::string path = std::string(f.type) + "/" + std::string(f.name);
    std::erase_if(overrides->as_object(), [&](const auto& o) { return o.first.starts_with(path + "."); });
    overrides->set(path, f.value);
}
void field_commands(const scene::Entity& e, const std::vector<Field>& fields, std::vector<scene::Command>& out) {
    std::map<std::string, Value, std::less<>> own;
    for (const Field& f : fields) {
        const auto held = e.components.find(std::string(f.type));
        if (held == e.components.end() && e.prefab != nullptr) {
            const std::string path = std::string(f.type) + "/" + std::string(f.name);
            for (const scene::Override& o : e.prefab->overrides) if (o.path.starts_with(path + ".")) out.push_back(scene::cmd_clear_override(e.id, o.path));
            out.push_back(scene::cmd_set_override(e.id, path, f.value));
            continue;
        }
        own.try_emplace(std::string(f.type), held != e.components.end() ? held->second : Value(Object{})).first->second.set(f.name, f.value);
    }
    for (auto& [type, value] : own) out.push_back(scene::cmd_set_component(e.id, type, std::move(value)));
}

// A copy has a new id, under which the world keeps no ground of a corridor yet.
void forget_ground(Value& node) {
    if (Value* corridor = node.find("components")->find("SplineCorridor"); corridor != nullptr) (void)corridor->erase("world");
    if (Value* prefab = node.find("prefab"); prefab != nullptr)
        if (Value* overrides = prefab->find("overrides"); overrides != nullptr)
            std::erase_if(overrides->as_object(), [](const auto& o) { return o.first == "SplineCorridor/world" || o.first.ends_with("/SplineCorridor/world"); });
}
constexpr double kBodyHeight = 0.5;   // metres over the ground from which an object can start a building, and below it from which it follows no ground
constexpr double kBodyTouch = 0.05;   // metres between two boxes that touch
constexpr double kBodyLeaves = 0.25;  // metres the edge moves the ground of a low or a sunk object before it stays with the ground
constexpr std::uint32_t kNone = 0xffffffff;

struct Box {
    std::uint32_t object = 0;
    std::array<double, 3> lo{}, hi{};
    [[nodiscard]] bool touches(const Box& b) const noexcept {
        for (std::size_t a = 0; a < 3; ++a) if (lo[a] > b.hi[a] + kBodyTouch || b.lo[a] > hi[a] + kBodyTouch) return false;
        return true;
    }
};

// The box of an object's mesh, brush or shape, drawn or collided with, in its own space; a trigger has none.
class MeshBoxes {
public:
    explicit MeshBoxes(assets::Database* db) : db_(db) {}  // null: no model can be read
    // `unread`: it has a model that gives no box.
    [[nodiscard]] bool of(const scene::Document& doc, const scene::Entity& e, double lo[3], double hi[3], bool& unread) {
        if (e.components.contains("CsgBrush")) return brush_box(doc, e.id, lo, hi);
        const auto stops = e.components.find("Collider");
        const Value* trigger = stops != e.components.end() ? stops->second.find("trigger") : nullptr;
        const bool solid = stops != e.components.end() && (trigger == nullptr || trigger->type() != Type::Bool || !trigger->as_bool());
        for (const char* component : {"MeshRenderer", "Collider"}) {
            const auto it = e.components.find(component);
            if (it == e.components.end() || (it == stops && !solid)) continue;
            const Value* named = it->second.find("mesh");
            std::uint64_t id = 0;
            if (named == nullptr || named->type() != Type::String || !scene::parse_stable_ref(named->as_string(), id) || id == 0) continue;
            auto [box, fresh] = boxes_.try_emplace(id);
            if (fresh) read(id, box->second);
            if (!box->second.has_value()) { unread = true; continue; }
            for (std::size_t a = 0; a < 3; ++a) { lo[a] = box->second->lo[a]; hi[a] = box->second->hi[a]; }
            unread = false;
            return true;
        }
        return solid && shape(stops->second, lo, hi);
    }

private:
    [[nodiscard]] static bool shape(const Value& collider, double lo[3], double hi[3]) {
        const Value* kind = collider.find("shape");
        const std::string_view is = kind != nullptr && kind->type() == Type::String ? std::string_view(kind->as_string()) : "Box";
        if (is != "Box" && is != "Sphere" && is != "Capsule" && is != "Cylinder") return false;
        double size[3] = {1, 1, 1}, center[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1};
        (void)numbers(collider.find("size"), size, 3);
        (void)numbers(collider.find("center"), center, 3);
        (void)numbers(collider.find("rotation"), q, 4);
        if (is != "Box") size[2] = size[0];
        if (is == "Sphere") size[1] = size[0];
        const core::Quatd turn{q[0], q[1], q[2], q[3]};
        const core::Vec3d x = core::geo::rotate(turn, {size[0] / 2, 0, 0}), y = core::geo::rotate(turn, {0, size[1] / 2, 0}), z = core::geo::rotate(turn, {0, 0, size[2] / 2});
        const double half[3] = {std::fabs(x.x) + std::fabs(y.x) + std::fabs(z.x), std::fabs(x.y) + std::fabs(y.y) + std::fabs(z.y), std::fabs(x.z) + std::fabs(y.z) + std::fabs(z.z)};
        for (std::size_t a = 0; a < 3; ++a) { lo[a] = center[a] - half[a]; hi[a] = center[a] + half[a]; }
        return true;
    }
    void read(std::uint64_t id, std::optional<Box>& out) {
        std::vector<assets::MeshPrimitive> parts;
        core::Sha256 hash;
        std::string why;
        if (db_ == nullptr || !assets::load_model_primitives(*db_, assets::AssetId{id}, parts, hash, why, assets::AssetRequester::engine("editor", "terrain copy"))) return;
        for (const assets::MeshPrimitive& p : parts) {
            const auto wide = [](const assets::Vec3& v) { return std::array<double, 3>{static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; };
            const std::array<double, 3> lo = wide(p.bounds_min), hi = wide(p.bounds_max);
            if (!out.has_value()) { out = Box{0, lo, hi}; continue; }
            for (std::size_t a = 0; a < 3; ++a) { out->lo[a] = std::min(out->lo[a], lo[a]); out->hi[a] = std::max(out->hi[a], hi[a]); }
        }
    }
    assets::Database* db_;
    assets::KeepModels keep_;
    std::map<std::uint64_t, std::optional<Box>> boxes_;
};

}  // namespace

bool ObjectCopy::load(const scene::Project& project, const std::string& chunk, std::string& error) {
    if (documents.contains(chunk)) return true;
    const std::string name = world_name + "/" + chunk;
    std::string dir;
    if (!project.scene_path(name, "", dir, error)) return false;
    scene::Document doc;
    if (platform::exists(dir)) {
        std::vector<scene::Issue> issues;
        std::string why;
        if (!project.load_document(name, doc, issues, why)) { error = "cannot read " + name + ": " + why; return false; }
        read.emplace(chunk, std::move(issues));
    } else {
        doc.set_kind(scene::DocumentKind::Chunk);
        doc.set_name(name);
        if (const std::size_t at = chunk.find('@'); at != std::string::npos) doc.set_layer(chunk.substr(at + 1));
        made.insert(chunk);
    }
    documents.emplace(chunk, std::move(doc));
    return true;
}

bool ObjectCopy::pick(const scene::Project& project, const tr::CopySpec& spec, const tr::CopyProgress& progress, std::string& error) {
    objects_.clear();
    points.clear();
    always_loaded = 0;
    const scene::WorldGrid& grid = world->grid();
    const std::uint32_t q = world->terrain().samples - 1;
    const double spacing = grid.cell / q;
    double x0 = spec.rect.x, z0 = spec.rect.z, x1 = x0 + spec.rect.width - 1, z1 = z0 + spec.rect.depth - 1;
    if (spec.polygon.active()) {
        x0 = x1 = spec.polygon.outline.front().x;
        z0 = z1 = spec.polygon.outline.front().z;
        for (const tr::Point2& p : spec.polygon.outline) { x0 = std::min(x0, p.x); x1 = std::max(x1, p.x); z0 = std::min(z0, p.z); z1 = std::max(z1, p.z); }
    }
    const auto reaches = [&](std::uint32_t cell, double lo, double hi) { return (static_cast<double>(cell) + 2) * q >= lo && (static_cast<double>(cell) - 1) * q <= hi; };
    const auto wanted = [&](std::string_view chunk) {
        std::uint32_t x = 0, z = 0;
        const std::size_t at = chunk.find('@');
        if (!grid.parse_key(chunk.substr(0, at), x, z) || !reaches(x, x0, x1) || !reaches(z, z0, z1)) return false;
        return at == std::string_view::npos || std::find(world->layers().begin(), world->layers().end(), chunk.substr(at + 1)) != world->layers().end();
    };
    std::set<std::string> chunks;
    for (const auto& [chunk, doc] : documents) if (wanted(chunk)) chunks.insert(chunk);
    std::string folder;
    if (!project.scene_path(world_name, "", folder, error)) return false;
    std::vector<platform::FileInfo> listed;
    folder = platform::join(folder, "chunks");
    if (platform::exists(folder) && !platform::list_directory(folder, listed)) { error = "cannot list " + folder; return false; }
    for (const platform::FileInfo& f : listed) if (f.directory && wanted(f.name)) chunks.insert(f.name);

    scene::PrefabCache cache;
    streaming::PrefabSource sources(project, [&](std::string_view path) -> const scene::Document* {
        const auto it = prefabs.find(path);
        return it != prefabs.end() ? &it->second : cache.get(project, path);
    });
    (void)streaming::earth_frame_of(sources, *world, earth_);
    const auto stands = [&](const scene::Entity& e, Object& out) {
        if (streaming::root_position(sources, e, earth_, out.was.at[0], out.was.at[2]) != streaming::RootPosition::Finite) return false;
        if (!tr::in_copy_source(spec, (out.was.at[0] - grid.origin_x) / spacing, (out.was.at[2] - grid.origin_z) / spacing)) return false;
        Value v, transform;
        const bool has = streaming::merged_component(sources, e, "Transform", transform);
        out.was.transform = has;
        if (has) { (void)numbers(transform.find("rotation"), out.was.rotation, 4); (void)numbers(transform.find("scale"), out.was.scale, 3); }
        double at[3] = {0, 0, 0};
        if (streaming::merged_component(sources, e, "WorldPosition", v)) {
            double ecef[3] = {scene::WorldPosition{}.ecef.x, 0, 0};
            (void)numbers(v.find("ecef"), ecef, 3);
            out.was.kind = Placement::Kind::Earth;
            out.was.ecef = {ecef[0], ecef[1], ecef[2]};
            for (double& r : out.was.rotation) r = 0;
            out.was.rotation[3] = 1;
            (void)numbers(v.find("rotation"), out.was.rotation, 4);
            at[1] = core::geo::to_local(earth_.frame, out.was.ecef).y;
        } else if (streaming::merged_component(sources, e, "AffineTransform", v)) {
            out.was.kind = Placement::Kind::Affine;
            if (!scene::read_affine_json(v, out.was.matrix)) return false;
            at[1] = out.was.matrix[10];
        } else {
            (void)numbers(transform.find("position"), at, 3);
        }
        out.was.at[1] = at[1];
        return std::isfinite(at[1]);
    };
    for (const scene::LocalId id : world->roots()) if (Object o; stands(*world->find(id), o)) ++always_loaded;
    std::uint64_t done = 0;
    for (const std::string& chunk : chunks) {
        if (progress && !progress("Reads the objects", done++, chunks.size())) { error = "cancelled"; return false; }
        if (!load(project, chunk, error)) return false;
        const scene::Document& doc = documents.find(chunk)->second;
        for (const scene::LocalId id : doc.roots()) {
            Object o;
            if (!stands(*doc.find(id), o)) continue;
            o.chunk = chunk;
            o.id = id;
            points.push_back(tr::CopyPoint{(o.was.at[0] - grid.origin_x) / spacing, (o.was.at[2] - grid.origin_z) / spacing});
            objects_.push_back(std::move(o));
        }
    }
    return true;
}

// The new ids follow from what is copied and where it lands; one that any object of the world has already is passed over.
bool ObjectCopy::free_stables(const scene::Project& project, const tr::CopyTransform& pose, const tr::CopyProgress& progress, std::string& error) {
    std::set<std::uint64_t> used;
    const auto take = [&](const scene::Document& doc) { for (const scene::LocalId id : doc.all()) used.insert(doc.find(id)->stable); };
    take(*world);
    for (const auto& [chunk, doc] : documents) take(doc);
    std::string folder;
    if (!project.scene_path(world_name, "", folder, error)) return false;
    folder = platform::join(folder, "chunks");
    std::vector<platform::FileInfo> chunks, files;
    if (!platform::list_directory(folder, chunks)) { error = "cannot list " + folder; return false; }
    std::uint64_t done = 0;
    for (const platform::FileInfo& c : chunks) {
        if (progress && !progress("Looks for free ids", done++, chunks.size())) { error = "cancelled"; return false; }
        const std::string objects = platform::join(platform::join(folder, c.name), "objects");
        files.clear();
        if (!c.directory || documents.contains(c.name) || !platform::exists(objects)) continue;
        if (!platform::list_directory(objects, files)) { error = "cannot list " + objects; return false; }
        for (const platform::FileInfo& f : files) {
            std::string text;
            if (f.directory || platform::extension(f.name) != ".json") continue;
            if (!platform::read_text(platform::join(objects, f.name), text)) { error = "cannot read " + platform::join(objects, f.name); return false; }
            constexpr std::string_view kKey = "\"stable\"";
            for (std::size_t at = text.find(kKey); at != std::string::npos; at = text.find(kKey, at)) {
                at = text.find('"', at + kKey.size());
                if (at == std::string::npos) break;
                if (std::uint64_t id = 0; scene::parse_stable_ref(std::string_view(text).substr(at + 1, 16), id)) used.insert(id);
            }
        }
    }
    for (auto& [from, landing] : landings_) {
        std::array<std::uint64_t, 9> seed{landing.stable, std::bit_cast<std::uint64_t>(pose.src_x), std::bit_cast<std::uint64_t>(pose.src_z), std::bit_cast<std::uint64_t>(pose.dst_x),
            std::bit_cast<std::uint64_t>(pose.dst_z), std::bit_cast<std::uint64_t>(pose.cosine), std::bit_cast<std::uint64_t>(pose.sine), std::bit_cast<std::uint64_t>(pose.scale), 0};
        std::uint64_t id = 0;
        for (; id < scene::kFirstStableRef || used.contains(id); ++seed.back()) {
            std::array<std::uint8_t, sizeof seed> bytes{};
            for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(seed[i / 8] >> (8 * (i % 8)));
            const core::Sha256 hash = core::sha256(bytes);
            id = 0;
            for (std::size_t i = 0; i < 8; ++i) id = id << 8 | hash.bytes[i];
        }
        used.insert(id);
        stables_.emplace(landing.stable, id);
        landing.stable = id;
    }
    return true;
}

// Buildings (manual 42, "Objects"): high objects that touch are one body, and what touches it near the ground belongs to it.
bool ObjectCopy::find_bodies(const scene::Project& project, const tr::CopyProgress& progress, std::string& error) {
    const std::size_t n = objects_.size();
    bodies_.clear();
    body_of_.assign(n, -1);
    const auto over = [&](std::size_t i) { return objects_[i].was.at[1] - static_cast<double>(points[i].before); };
    const auto grounded = [&](std::size_t i) { return points[i].had_ground && points[i].has_ground; };
    std::vector<std::uint8_t> high(n, 0);
    for (std::size_t i = 0; i < n; ++i) high[i] = objects_[i].was.kind != Placement::Kind::Earth && (!grounded(i) || over(i) > kBodyHeight) ? 1 : 0;
    if (std::count(high.begin(), high.end(), 1) < 2) return true;

    assets::Database db(project.resolved_root());
    const bool listed = db.open();
    if (!listed) {
        std::string file, why = db.package_refusal();
        if (why.empty() && assets::manifest_file(*project.resolved_root(), file, why)) why = file + " does not read";
        core::emit(core::Severity::Warning, "terrain", "the project's assets do not open, so the copy finds buildings without the models' sizes: " + why);
    }
    MeshBoxes meshes(listed ? &db : nullptr);
    scene::PrefabCache cache;
    const scene::PrefabLoader load = [&](std::string_view path) -> const scene::Document* {
        const auto it = prefabs.find(path);
        return it != prefabs.end() ? &it->second : cache.get(project, path);
    };
    streaming::PrefabSource sources(project, load);
    std::vector<Box> boxes;
    std::vector<streaming::Extent> parts;
    for (std::size_t i = 0; i < n; ++i) {
        if (progress && i % 64 == 0 && !progress("Finds the buildings", i, n)) { error = "cancelled"; return false; }
        const scene::LocalId root[] = {objects_[i].id};
        parts.clear();
        bool unread = false;
        streaming::extents(documents.find(objects_[i].chunk)->second, root, sources, load, [&](const scene::Document& doc, const scene::Entity& e, double lo[3], double hi[3]) { bool none = false; const bool has = meshes.of(doc, e, lo, hi, none); unread = unread || none; return has; }, parts);
        unmeasured += unread ? 1 : 0;
        for (const streaming::Extent& x : parts) {
            Box b{static_cast<std::uint32_t>(i), {}, {}};
            for (std::size_t a = 0; a < 3; ++a) { b.lo[a] = x.mesh ? x.min[a] : x.at[a]; b.hi[a] = x.mesh ? x.max[a] : x.at[a]; }
            boxes.push_back(b);
        }
    }

    std::vector<std::uint32_t> above(n), touches(n, kNone);  // of a high one the way to its body's first; of a low one the high one it touches
    std::vector<std::vector<std::uint32_t>> met(n);
    for (std::uint32_t i = 0; i < n; ++i) above[i] = i;
    const auto first = [&](std::uint32_t i) { while (above[i] != i) i = above[i] = above[above[i]]; return i; };
    std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) { return a.lo[0] != b.lo[0] ? a.lo[0] < b.lo[0] : a.object < b.object; });
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        if (progress && i % 256 == 0 && !progress("Finds the buildings", i, boxes.size())) { error = "cancelled"; return false; }
        const Box& a = boxes[i];
        for (std::size_t k = i + 1; k < boxes.size() && boxes[k].lo[0] <= a.hi[0] + kBodyTouch; ++k) {
            const Box& b = boxes[k];
            if (a.object == b.object || (!high[a.object] && !high[b.object]) || !a.touches(b)) continue;
            if (high[a.object] && high[b.object]) {
                const std::uint32_t p = first(a.object), q = first(b.object);
                above[std::max(p, q)] = std::min(p, q);
            } else {
                met[high[a.object] ? b.object : a.object].push_back(high[a.object] ? a.object : b.object);
            }
        }
    }
    std::vector<std::uint32_t> size(n, 0);
    for (std::uint32_t i = 0; i < n; ++i) if (high[i]) ++size[first(i)];
    std::map<std::uint32_t, std::vector<std::uint32_t>> found;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (high[i]) touches[i] = first(i);
        for (const std::uint32_t m : met[i]) if (size[first(m)] > 1) touches[i] = std::min(touches[i], first(m));
        if (touches[i] != kNone && size[touches[i]] > 1) found[touches[i]].push_back(i);
    }
    for (const auto& [key, members] : found) {
        // the footing in the middle of all by what the edge did to its ground, the lower one of two
        std::vector<std::uint32_t> feet;
        for (const std::uint32_t i : members) if (grounded(i) && std::fabs(over(i)) <= kBodyHeight) feet.push_back(i);
        if (feet.empty()) for (const std::uint32_t i : members) if (grounded(i)) feet.push_back(i);
        Body body;
        if (!feet.empty()) {
            const auto middle = feet.begin() + static_cast<std::ptrdiff_t>((feet.size() - 1) / 2);
            std::nth_element(feet.begin(), middle, feet.end(), [&](std::uint32_t a, std::uint32_t b) { return points[a].change != points[b].change ? points[a].change < points[b].change : a < b; });
            body = {static_cast<double>(points[*middle].before), static_cast<double>(points[*middle].change)};
        } else {  // over a hole it stands on its own lowest part
            body.ground = objects_[members.front()].was.at[1];
            for (const std::uint32_t i : members) body.ground = std::min(body.ground, objects_[i].was.at[1]);
        }
        for (const std::uint32_t i : members)
            if (high[i] || std::fabs(static_cast<double>(points[i].change) - body.change) <= kBodyLeaves) body_of_[i] = static_cast<std::int32_t>(bodies_.size());
        bodies_.push_back(body);
    }
    return true;
}

bool ObjectCopy::place(const scene::Project& project, const tr::CopySpec& spec, const tr::CopyResult& result, const tr::CopyProgress& progress, std::string& error) {
    commands.clear();
    landings_.clear();
    stables_.clear();
    off_ground = unmeasured = 0;
    if (objects_.empty()) return true;
    if (!find_bodies(project, progress, error)) return false;
    const bool copies = mode == CopyObjects::Copy;
    const tr::CopyTransform& pose = result.transform;
    const scene::WorldGrid& grid = world->grid();
    const double spacing = grid.cell / (world->terrain().samples - 1);
    const streaming::GridLookup lookup = streaming::grid_lookup(grid);
    const core::Quatd turn = turn_of(spec, pose);

    struct Placed { std::string chunk; std::vector<Field> fields; };
    std::vector<Placed> placed(objects_.size());
    for (std::size_t i = 0; i < objects_.size(); ++i) {
        const Object& o = objects_[i];
        const Placement& was = o.was;
        const tr::CopyPoint& p = points[i];
        const tr::Point2 there = pose.to_target(p.x, p.z);
        double x = grid.origin_x + there.x * spacing, z = grid.origin_z + there.z * spacing;
        const bool grounded = p.had_ground && p.has_ground;
        if (!grounded) ++off_ground;
        const Body own{static_cast<double>(p.before), static_cast<double>(p.change)};
        const bool sunk = grounded && was.at[1] - own.ground < -kBodyHeight && std::fabs(own.change) <= kBodyLeaves;  // set into a slope: it moves with the area
        const Body* body = body_of_[i] >= 0 ? &bodies_[static_cast<std::size_t>(body_of_[i])] : sunk ? &own : nullptr;
        const double offset = spec.heights ? result.height_offset : 0;
        const double y = body != nullptr ? body->ground + offset + body->change + (was.at[1] - body->ground) * pose.scale : grounded ? static_cast<double>(p.after) + (was.at[1] - static_cast<double>(p.before)) * pose.scale : was.at[1] + offset;
        if (was.kind != Placement::Kind::Affine) { x = as_float(x); z = as_float(z); }  // as the chunk's owner is found from the file
        bool outside = false;
        const std::uint32_t cell = streaming::owning_cell(lookup, x, z, outside);
        if (cell == streaming::kNoChunk || outside) { error = documents.find(o.chunk)->second.find(o.id)->name + " would land outside the world"; return false; }
        const std::size_t layer = o.chunk.find('@');
        placed[i].chunk = grid.key_of(cell % grid.count_x, cell / grid.count_x) + (layer == std::string::npos ? std::string() : o.chunk.substr(layer));
        if (!load(project, placed[i].chunk, error)) return false;
        std::vector<Field>& fields = placed[i].fields;
        const core::Quatd held{was.rotation[0], was.rotation[1], was.rotation[2], was.rotation[3]};
        const core::Quatd turned = pose.quarters == 0 ? held : core::geo::normalize(core::geo::mul(turn, held));
        const auto scaled = [&] { return floats({was.scale[0] * pose.scale, was.scale[1] * pose.scale, was.scale[2] * pose.scale}); };
        if (was.kind == Placement::Kind::Transform) {
            fields.push_back({"Transform", "position", floats({x, y, z})});
            fields.push_back({"Transform", "rotation", floats({turned.x, turned.y, turned.z, turned.w})});
            fields.push_back({"Transform", "scale", scaled()});
        } else if (was.kind == Placement::Kind::Affine) {
            Array m;
            for (std::size_t c = 0; c < 9; c += 3) {
                m.emplace_back(pose.scale * (pose.cosine * was.matrix[c] - pose.sine * was.matrix[c + 2]));
                m.emplace_back(pose.scale * was.matrix[c + 1]);
                m.emplace_back(pose.scale * (pose.sine * was.matrix[c] + pose.cosine * was.matrix[c + 2]));
            }
            for (const double v : {x, y, z}) m.emplace_back(v);
            fields.push_back({"AffineTransform", "matrix", Value(std::move(m))});
        } else {
            const core::Vec3d ecef = core::geo::from_local(earth_.frame, core::Vec3d{x, y, z});
            const core::geo::LocalFrame here = core::geo::enu_frame_at(was.ecef), landed = core::geo::enu_frame_at(ecef);
            // its rotation is written in the level frame it stands in
            const core::Quatd r = core::geo::normalize(core::geo::mul(core::geo::transfer_rotation(earth_.frame, landed), core::geo::mul(turn, core::geo::mul(core::geo::transfer_rotation(here, earth_.frame), held))));
            Array at, rotation;
            for (const double v : {ecef.x, ecef.y, ecef.z}) at.emplace_back(v);
            for (const double v : {r.x, r.y, r.z, r.w}) rotation.emplace_back(v);
            fields.push_back({"WorldPosition", "ecef", Value(std::move(at))});
            fields.push_back({"WorldPosition", "rotation", Value(std::move(rotation))});
            if (was.transform || pose.scale != 1) {  // the pair is written as an edit keeps it
                const schema::Vec3 render = geo::to_render(earth_.frame, ecef);
                const core::Quatd q = geo::local_rotation(earth_.frame, geo::WorldPosition{ecef, r});
                fields.push_back({"Transform", "position", floats({static_cast<double>(render.x), static_cast<double>(render.y), static_cast<double>(render.z)})});
                fields.push_back({"Transform", "rotation", floats({q.x, q.y, q.z, q.w})});
            }
            if (pose.scale != 1) fields.push_back({"Transform", "scale", scaled()});
        }
    }

    // a moved object keeps its id where the chunk it comes to has it free
    struct Ids { std::set<scene::LocalId> taken; scene::LocalId last; };
    std::map<std::string, Ids> ids;
    for (std::size_t i = 0; i < objects_.size(); ++i) {
        const Object& o = objects_[i];
        const scene::Document &from = documents.find(o.chunk)->second, &to = documents.find(placed[i].chunk)->second;
        const bool stays = !copies && placed[i].chunk == o.chunk;
        Ids& t = ids[placed[i].chunk];
        for (const scene::LocalId id : from.subtree(o.id)) {
            scene::LocalId now = id;
            if (!stays && (copies || to.find(id) != nullptr || to.unread_object(id, id == o.id) || t.taken.contains(id))) {
                now = t.last.valid() ? to.free_id(t.last) : to.next_id();
                while (to.find(now) != nullptr || t.taken.contains(now)) now = to.free_id(now);
                t.last = now;
            }
            if (!stays) t.taken.insert(now);
            landings_.emplace(std::pair{o.chunk, id}, Landing{placed[i].chunk, now, from.find(id)->stable});
        }
    }
    if (copies && !free_stables(project, pose, progress, error)) return false;

    // a name inside the set follows it, one of an object that stays is written by its id for the whole world once the chunk changes
    const auto rename = [&](Value& text, bool sure, const std::string& from, const std::string& to, bool& changed) {
        std::string next;
        if (std::uint64_t stable = 0; scene::parse_stable_ref(text.as_string(), stable)) {
            const auto it = stables_.find(stable);
            if (it == stables_.end()) return;
            next = scene::stable_ref_text(it->second);
        } else {
            const scene::LocalId id = scene::LocalId::parse(text.as_string());
            if (!id.valid()) return;
            if (const auto it = landings_.find({from, id}); it != landings_.end()) {
                next = it->second.chunk == to ? it->second.id.str() : scene::stable_ref_text(it->second.stable);
            } else {
                const scene::Entity* e = sure && from != to ? documents.find(from)->second.find(id) : nullptr;
                if (e == nullptr) return;
                next = scene::stable_ref_text(e->stable);
            }
        }
        if (next == text.as_string()) return;
        text = Value(std::move(next));
        changed = true;
    };
    struct Parts { std::vector<scene::Command> before, creates; };
    std::map<std::string, Parts, std::less<>> parts;
    std::map<std::string, std::set<scene::LocalId>> leaving;
    for (std::size_t i = 0; i < objects_.size(); ++i) {
        const Object& o = objects_[i];
        const scene::Document& from = documents.find(o.chunk)->second;
        if (!copies && placed[i].chunk == o.chunk) { field_commands(*from.find(o.id), placed[i].fields, parts[o.chunk].before); continue; }
        Value payload = from.entity_json(o.id);
        const std::function<void(Value&)> renew = [&](Value& node) {
            const Landing& landing = landings_.at({o.chunk, scene::LocalId::parse(node.find("id")->as_string())});
            node.set("id", Value(landing.id.str()));
            node.set("stable", Value(scene::stable_ref_text(landing.stable)));
            if (copies) forget_ground(node);
            bool changed = false;
            const Name fn = [&](Value& text, bool sure) { rename(text, sure, o.chunk, placed[i].chunk, changed); };
            for (auto& [type, value] : node.find("components")->as_object()) component_names(type, value, fn);
            if (Value* prefab = node.find("prefab"); prefab != nullptr)
                if (Value* overrides = prefab->find("overrides"); overrides != nullptr) for (auto& [path, value] : overrides->as_object()) override_names(path, value, fn);
            for (Value& child : node.find("children")->as_array()) renew(child);
        };
        renew(payload);
        for (const Field& f : placed[i].fields) write_field(payload, f);
        if (!copies) {
            parts[o.chunk].before.push_back(scene::cmd_destroy(o.id));
            for (const scene::LocalId id : from.subtree(o.id)) leaving[o.chunk].insert(id);
        }
        scene::Command create;
        create.type = scene::CommandType::CreateEntity;
        create.target = landings_.at({o.chunk, o.id}).id;
        create.payload = std::move(payload);
        create.index = 0xFFFFFFFFu;
        parts[placed[i].chunk].creates.push_back(std::move(create));
    }
    // what stays names an object that left its chunk by the id the whole world knows
    for (const auto& [chunk, gone] : leaving) {
        const scene::Document& doc = documents.find(chunk)->second;
        std::vector<scene::Command> names;
        bool changed = false;
        const Name fn = [&](Value& text, bool sure) { rename(text, sure, chunk, chunk, changed); };
        for (const scene::LocalId id : doc.all()) {
            if (gone.contains(id)) continue;
            const scene::Entity& e = *doc.find(id);
            for (const auto& [type, value] : e.components) {
                Value next = value;
                changed = false;
                component_names(type, next, fn);
                if (changed) names.push_back(scene::cmd_set_component(id, type, std::move(next)));
            }
            if (e.prefab == nullptr) continue;
            for (const scene::Override& o : e.prefab->overrides) {
                Value next = o.value;
                changed = false;
                override_names(o.path, next, fn);
                if (changed) names.push_back(scene::cmd_set_override(id, o.path, std::move(next)));
            }
        }
        std::vector<scene::Command>& before = parts[chunk].before;
        before.insert(before.begin(), std::make_move_iterator(names.begin()), std::make_move_iterator(names.end()));
    }
    for (auto& [chunk, p] : parts) {
        p.before.insert(p.before.end(), std::make_move_iterator(p.creates.begin()), std::make_move_iterator(p.creates.end()));
        commands.emplace(chunk, scene::cmd_batch(std::move(p.before)));
    }
    return true;
}

bool ObjectCopy::write_files(const scene::Project& project, tr::StrokeEdit& edit, std::string& error) {
    for (const auto& [chunk, command] : commands) {
        const std::string name = world_name + "/" + chunk;
        scene::Document& doc = documents.find(chunk)->second;
        const scene::FileHashes known = made.contains(chunk) ? scene::FileHashes{} : doc.files();
        const scene::OlderForms older = made.contains(chunk) ? scene::OlderForms{} : doc.older_forms();
        if (const scene::Result r = scene::apply(doc, command); !r.ok) { error = name + ": " + r.reason; return false; }
        std::string dir;
        std::vector<scene::FileChange> changes;
        std::vector<scene::Issue> issues;
        if (!project.scene_path(name, "", dir, error)) return false;
        if (!doc.changed_files(dir, known, older, changes, issues)) { error = issues.empty() ? "cannot write " + name : issues.front().text(); return false; }
        for (const scene::FileChange& c : changes) {
            tr::FileDiff diff;
            if (!platform::checked_child(project.resolved_root().get(), dir, c.name, diff.path, error)) return false;
            diff.had_file = platform::exists(diff.path);
            if (diff.had_file && !platform::read_file(diff.path, diff.before)) { error = "cannot read " + diff.path; return false; }
            const std::uint64_t is = diff.had_file ? scene::file_hash({reinterpret_cast<const char*>(diff.before.data()), diff.before.size()}) : 0;
            // the document keeps no hash of a linked file
            if (is != c.before && !(c.before == 0 && platform::is_link(platform::join(dir, c.name)))) {
                error = name + ": another program " + (is == 0 ? "removed " : c.before == 0 ? "added " : "changed ") + c.name + " meanwhile";
                return false;
            }
            diff.has_file = !c.removed;
            diff.after.assign(c.text.begin(), c.text.end());
            if (diff.had_file != diff.has_file || diff.before != diff.after) edit.files.push_back(std::move(diff));
        }
    }
    return true;
}

}  // namespace jage::editor
