#include "jage/streaming/package.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/pack.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include "placement.hpp"
#include "rows.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include <atomic>
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"

namespace jage::streaming {
namespace {
FlowSection g_flows;
}

void set_flow_section(FlowSection section) noexcept { g_flows = section; }
FlowSection flow_section() noexcept { return g_flows; }

namespace {

static_assert(std::endian::native == std::endian::little, "server packages are read in place as little endian");

struct SectionEntry { std::uint32_t id = 0, items = 0, offset = 0, bytes = 0; };
static_assert(sizeof(SectionEntry) == 16);

constexpr std::size_t kTableAt = sizeof(PackageHeader);
constexpr std::size_t kSections = 7;     // version 6; versions 4 and 5 have six
constexpr std::size_t kOldSections = 6;
constexpr std::size_t kFlowSections = 8;
// sections in the order of their bytes: the navigation tiles before the saved shapes, which drop_saved_shapes cuts off the end
constexpr std::size_t kByteOrder[kSections] = {0, 1, 2, 3, 4, 6, 5};
constexpr std::size_t kFlowOrder[kFlowSections] = {0, 1, 2, 3, 4, 6, 7, 5};

std::size_t align_up(std::size_t v) { return (v + kPackageAlign - 1) & ~(kPackageAlign - 1); }

const schema::Field* field_of(const schema::Type& t, std::string_view name) {
    for (const schema::Field& f : t.fields) if (f.name == name) return &f;
    return nullptr;
}

// the Collider of a document entity, read through the registry into the static record's fields
struct ColliderValue {
    std::uint8_t shape = 0, layer = 0;
    std::uint16_t mask = 0;
    bool trigger = false;
    float size[3]{}, center[3]{}, rotation[4]{0, 0, 0, 1};
    std::uint64_t mesh = 0, material = 0;
};

class ColliderReader {
public:
    bool init(std::string& error) {
        type_ = schema::find_type("Collider");
        if (type_ == nullptr) { error = "the Collider component is not registered"; return false; }
        const struct { const char* name; std::size_t size; const schema::Field** to; } want[] = {
            {"shape", 1, &shape_}, {"size", 12, &size_}, {"center", 12, &center_}, {"rotation", 16, &rotation_}, {"mesh", 8, &mesh_},
            {"material", 8, &material_}, {"layer", 1, &layer_}, {"collides_with", 2, &mask_}, {"trigger", 1, &trigger_}};
        for (const auto& w : want) {
            *w.to = field_of(*type_, w.name);
            if (*w.to == nullptr || (*w.to)->size != w.size) { error = std::string("the Collider field ") + w.name + " is not the layout the static block reads"; return false; }
        }
        storage_.assign((type_->size + 15) / 16, {});
        return true;
    }
    bool read(const core::json::Value& json, ColliderValue& out, std::string& error) {
        auto* data = reinterpret_cast<std::uint8_t*>(storage_.data());
        std::memcpy(data, type_->defaults, type_->size);
        std::vector<schema::Issue> issues;
        if (!schema::from_json(*type_, json, data, issues, scene::scene_ref_codec())) { error = issues.empty() ? "the Collider does not read" : issues.front().field + ": " + issues.front().message; return false; }
        std::memcpy(&out.shape, data + shape_->offset, 1);
        std::memcpy(out.size, data + size_->offset, 12);
        std::memcpy(out.center, data + center_->offset, 12);
        std::memcpy(out.rotation, data + rotation_->offset, 16);
        std::memcpy(&out.mesh, data + mesh_->offset, 8);
        std::memcpy(&out.material, data + material_->offset, 8);
        std::memcpy(&out.layer, data + layer_->offset, 1);
        std::memcpy(&out.mask, data + mask_->offset, 2);
        std::memcpy(&out.trigger, data + trigger_->offset, 1);
        return true;
    }

private:
    struct alignas(16) Block { std::uint8_t b[16]; };
    const schema::Type* type_ = nullptr;
    const schema::Field *shape_ = nullptr, *size_ = nullptr, *center_ = nullptr, *rotation_ = nullptr, *mesh_ = nullptr;
    const schema::Field *material_ = nullptr, *layer_ = nullptr, *mask_ = nullptr, *trigger_ = nullptr;
    std::vector<Block> storage_;
};

constexpr std::uint8_t kLastStaticShape = 5;  // Box, Sphere, Capsule, Cylinder, Convex, Mesh
// The first package version with the records' materials and the terrain's layer table and paint.
constexpr std::uint32_t kMaterialsFrom = 7;

// A material's values as the bake writes them; one that is not bound steps with the default's, said once per owner and id.
physics::MaterialValues baked_material(std::uint64_t id, const std::string& owner) {
    if (id == 0) return physics::MaterialValues{};
    if (!physics::material_bound(id)) {
        char text[17];
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
        core::emit(core::Severity::Error, "streaming", owner + ": the physics material " + text + " is not bound; the bake writes the default material's values");
    }
    return physics::material_values(id);
}

std::size_t pad4(std::size_t v) { return (v + 3) & ~std::size_t{3}; }
// The first package version whose static translations and terrain corner are offsets from the block's origin.
constexpr std::uint32_t kRelativeFrom = 5;

void put(std::vector<std::uint8_t>& b, std::size_t at, const void* p, std::size_t n) { if (n != 0) std::memcpy(b.data() + at, p, n); }

// Where the block's bodies sit on one axis: the head's origin as physics takes it, in f32.
double body_origin(double origin) { return static_cast<double>(static_cast<float>(origin)); }

}  // namespace

namespace {
std::atomic<MeshBinder> g_mesh_binder{nullptr};
std::atomic<MeshDigester> g_mesh_digester{nullptr};
}  // namespace

void set_bake_mesh_binder(MeshBinder binder) noexcept { g_mesh_binder.store(binder); }
MeshBinder bake_mesh_binder() noexcept { return g_mesh_binder.load(); }
void set_bake_mesh_digester(MeshDigester digester) noexcept { g_mesh_digester.store(digester); }
MeshDigester bake_mesh_digester() noexcept { return g_mesh_digester.load(); }

bool is_server_component(const schema::Type& type) noexcept { return type.is_component && !type.presentation && !type.client && !type.bake_input; }

bool carries_state(const scene::Entity& e, std::uint32_t& unregistered) {
    bool state = false;
    for (const auto& [type, value] : e.components) {
        const schema::Type* t = schema::find_type(type);
        if (t == nullptr) ++unregistered;
        else if (type != "Transform" && type != "AffineTransform" && type != "Collider" && type != "Enabled") state = state || is_server_component(*t);
    }
    return state;
}

core::Sha256 server_schema_fingerprint() {
    core::Sha256Stream s;
    s.update(std::string_view("jage-server-schema 1\n"));
    // the server components by name, so registration order and client-only types do not matter
    std::vector<const schema::Type*> server;
    for (const schema::Type* t : schema::types()) if (is_server_component(*t)) server.push_back(t);
    std::sort(server.begin(), server.end(), [](const schema::Type* a, const schema::Type* b) { return a->name < b->name; });
    for (const schema::Type* t : server) {
        s.update(t->name);
        s.update(std::string_view("\0", 1));
        const std::uint64_t fields[2] = {t->version, schema::layout_fingerprint(*t)};
        s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(fields), sizeof fields));
    }
    return s.finish();
}

core::Sha256 bake_context(const scene::WorldGrid& grid, const core::Sha256& schema) {
    core::Sha256Stream s;
    const std::string head = "jage-server-chunk package " + std::to_string(kPackageVersion) + " bake " + std::to_string(kBakeVersion) + "\n" + grid.key + "\n";
    s.update(head);
    const double g[3] = {grid.origin_x, grid.origin_z, grid.cell};
    const std::uint32_t c[2] = {grid.count_x, grid.count_z};
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g), sizeof g));
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c), sizeof c));
    s.update(std::span<const std::uint8_t>(schema.bytes));
    const std::uint64_t physics_format = physics::static_block_format();
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&physics_format), sizeof physics_format));
    return s.finish();
}

core::Sha256 package_key(const core::Sha256& context, std::string_view key, const core::Sha256& chunk_digest) {
    core::Sha256Stream s;
    s.update(std::span<const std::uint8_t>(context.bytes));
    s.update(key);
    s.update(std::span<const std::uint8_t>(chunk_digest.bytes));
    return s.finish();
}

const StableEntry* ServerPackage::find(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(stable.begin(), stable.end(), id, [](const StableEntry& e, std::uint64_t v) { return e.stable < v; });
    return it != stable.end() && it->stable == id ? &*it : nullptr;
}

ChunkSlot ChunkSlot::cell(const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z) noexcept {
    ChunkSlot s;
    s.chunk = z * grid.count_x + x;
    s.x = static_cast<std::uint16_t>(x);
    s.z = static_cast<std::uint16_t>(z);
    s.origin[0] = grid.origin_x + static_cast<double>(x) * grid.cell;
    s.origin[2] = grid.origin_z + static_cast<double>(z) * grid.cell;
    return s;
}

ChunkSlot chunk_slot(const WorldIndex& index, std::uint32_t chunk) noexcept {
    const ChunkRecord& r = index.record(chunk);
    if (!index.is_graph(chunk)) {
        const GridLookup& g = index.grid();
        ChunkSlot s;
        s.chunk = chunk;
        s.x = r.x;
        s.z = r.z;
        s.origin[0] = g.origin_x + static_cast<double>(r.x) * g.cell;
        s.origin[2] = g.origin_z + static_cast<double>(r.z) * g.cell;
        return s;
    }
    ChunkSlot s;
    s.chunk = chunk;
    s.x = s.z = kGraphCoordinate;
    for (int i = 0; i < 3; ++i) s.origin[i] = static_cast<double>(r.min[i]);
    return s;
}

std::string LeftOut::object() const {
    std::string s = chunk.empty() ? std::string("the always-loaded set") : "chunk " + chunk;
    if (!entity.empty() || stable != 0) s += ": object \"" + entity + "\"" + (stable != 0 ? " (" + scene::stable_ref_text(stable) + ")" : "");
    return s;
}

std::string LeftOut::text() const {
    const std::string s = object();
    if (objects != 0)
        return s + ": unknown component " + part + (objects > 1 ? " on this and " + std::to_string(objects - 1) + " more objects" : std::string()) + ", kept as data: the game's code is not loaded or does not declare it";
    if (kept) return s + ": " + (part.empty() ? "" : part + ": ") + reason;
    return s + (part.empty() ? " is left out, " : ": its " + part + " is left out, ") + reason;
}

void report_left_out(std::span<const LeftOut> parts) {
    std::map<std::pair<std::string_view, std::string_view>, std::vector<const LeftOut*>> groups;
    std::vector<const std::vector<const LeftOut*>*> order;
    std::set<std::string_view> chunks;
    std::size_t waiting = 0;
    const LeftOut* waits = nullptr;
    for (const LeftOut& p : parts) {
        if (p.waits) {
            if (waits == nullptr) waits = &p;
            ++waiting;
            chunks.insert(p.chunk);
            continue;
        }
        // a component no loaded code knows is one line by its whole name, which may hold dots
        std::vector<const LeftOut*>& g = groups[{p.objects != 0 ? std::string_view(p.part) : std::string_view(p.part).substr(0, p.part.find('.')), p.group.empty() ? p.reason : p.group}];
        if (g.empty()) order.push_back(&g);
        g.push_back(&p);
    }
    for (const std::vector<const LeftOut*>* g : order) {
        std::string line = g->front()->text();
        if (g->size() > 1) {
            line += "; " + std::to_string(g->size()) + " objects in all, the next ";
            for (std::size_t i = 1; i < std::min<std::size_t>(g->size(), 3); ++i) line += (i == 1 ? "" : ", ") + (*g)[i]->object();
        }
        core::emit(g->front()->names_nothing ? core::Severity::Warning : core::Severity::Error, "streaming", line);
    }
    if (waits == nullptr) return;
    std::string names;
    for (const std::string_view c : chunks) names += (names.empty() ? "" : ", ") + std::string(c);
    core::emit(core::Severity::Warning, "streaming", std::to_string(waiting) + (waiting == 1 ? " object" : " objects") + " of chunk " + names + " wait for the import of their models and collide with nothing until then; the first: " + waits->text());
}

namespace {
// Whether the object's collider moves or only reports: it stays a row, so no static block ever builds its shape in the bake.
bool collider_of_row(const scene::Document& doc, const scene::Entity& e, bool trigger) {
    for (const scene::Entity* a = &e; a != nullptr; a = a->parent.valid() ? doc.find(a->parent) : nullptr) if (a->components.contains("RigidBody")) return true;
    return trigger;
}

void erase_colliders(scene::Document& doc, std::span<const LeftOut> left_out) {
    std::set<std::uint64_t> without;
    for (const LeftOut& l : left_out) if (l.part == "Collider" && l.stable != 0 && !l.kept) without.insert(l.stable);
    if (without.empty()) return;
    for (const scene::LocalId id : doc.all()) if (scene::Entity* e = doc.find(id); without.contains(e->stable)) (void)e->components.erase("Collider");
}
}  // namespace

void detail::bind_colliders(const scene::Project& project, scene::Document& doc, std::string_view chunk_dir, std::vector<LeftOut>& left_out) {
    const MeshBinder binder = g_mesh_binder.load();
    if (binder == nullptr) return;
    std::vector<std::string> problems;
    (void)binder(project, doc, problems);
    const auto waits = [](std::string_view problem) { return problem.contains(assets::kMeshNotImported); };
    ColliderReader colliders;
    std::string unreadable;
    const bool reads = colliders.init(unreadable);
    const std::string chunk(platform::file_name(chunk_dir));
    std::vector<std::uint8_t> named(problems.size(), 0);
    std::map<std::string, std::size_t> by_mesh;                  // the problem of a mesh, by the document's text of it
    std::map<std::string, std::string> shapes;                   // why physics builds none, by shape, mesh and size
    std::vector<LeftOut> found;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        const auto it = e->components.find("Collider");
        const core::json::Value* mesh = it == e->components.end() ? nullptr : it->second.find("mesh");
        const core::json::Value* shape = it == e->components.end() ? nullptr : it->second.find("shape");
        if (shape == nullptr || shape->type() != core::json::Type::String || (shape->as_string() != "Mesh" && shape->as_string() != "Convex")) continue;
        if (mesh == nullptr || mesh->type() != core::json::Type::String || mesh->as_string().empty()) continue;
        auto known = by_mesh.find(mesh->as_string());
        if (known == by_mesh.end()) {
            const auto p = std::ranges::find_if(problems, [&](const std::string& text) { return text.contains(mesh->as_string()); });
            known = by_mesh.emplace(mesh->as_string(), static_cast<std::size_t>(p - problems.begin())).first;
        }
        if (known->second < problems.size()) {
            named[known->second] = 1;
            found.push_back(LeftOut{chunk, e->name, e->stable, "Collider", problems[known->second]});
            found.back().waits = waits(problems[known->second]);
            continue;
        }
        ColliderValue c;
        std::string error;
        if (!reads || !colliders.read(it->second, c, error) || !collider_of_row(doc, *e, c.trigger)) continue;
        std::string key = shape->as_string() + " " + mesh->as_string();
        for (const float side : c.size) key += " " + std::to_string(side);
        const auto [why, fresh] = shapes.try_emplace(std::move(key));
        if (fresh) {
            physics::StaticRecord r;
            r.stable_id = e->stable;
            r.shape = static_cast<physics::ShapeKind>(c.shape);
            r.size = physics::Vec3{c.size[0], c.size[1], c.size[2]};
            r.mesh = c.mesh;
            physics::StaticBlockDesc one;
            one.records = std::span<const physics::StaticRecord>(&r, 1);
            if (const std::vector<physics::RejectedRecord> rejected = physics::rejected_static_records(one); !rejected.empty()) why->second = rejected.front().reason;
        }
        if (!why->second.empty()) found.push_back(LeftOut{chunk, e->name, e->stable, "Collider", why->second});
    }
    for (std::size_t p = 0; p < problems.size(); ++p) {
        if (named[p] != 0) continue;
        found.push_back(LeftOut{chunk, "", 0, "Collider", problems[p]});
        found.back().waits = waits(problems[p]);
    }
    erase_colliders(doc, found);
    left_out.insert(left_out.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

void bind_chunk_colliders(const scene::Project& project, scene::Document& expanded, std::string_view chunk_dir, std::vector<LeftOut>& left_out) {
    detail::bind_colliders(project, expanded, chunk_dir, left_out);
}

void detail::join_left_out(std::vector<LeftOut> first, std::vector<LeftOut>& out) {
    // a static collider without its mesh is in both: the reading's reason says more
    std::set<std::pair<std::uint64_t, std::string_view>> said;
    for (const LeftOut& u : first) if (u.stable != 0) said.emplace(u.stable, u.part);
    std::erase_if(out, [&](const LeftOut& o) { return said.contains({o.stable, o.part}); });
    out.insert(out.begin(), std::make_move_iterator(first.begin()), std::make_move_iterator(first.end()));
}

void detail::leave_out_prefabs(std::string_view chunk_dir, std::span<const scene::Issue> issues, std::vector<LeftOut>& left_out) {
    for (const scene::Issue& i : issues) {
        if (i.unknown_field) continue;  // the index warns of it
        LeftOut l{std::string(platform::file_name(chunk_dir)), i.entity, i.stable, i.field == "prefab" ? "prefab" : "override " + i.field, i.message + (i.expected.empty() ? "" : " (" + i.expected + ")")};
        left_out.push_back(std::move(l));
    }
}

namespace {
// The bytes of the object's row in the package that keeps `takes`' components, 0 where they fit a chunk.
std::size_t row_overflow(const scene::Entity& e, bool (*takes)(const schema::Type&) noexcept) {
    std::size_t bytes = sizeof(scene::SceneOwner) + sizeof(ecs::StableId), columns = 2;
    const auto add = [&](std::size_t size) { bytes += size; ++columns; };
    if (e.parent.valid()) add(sizeof(ecs::Parent));
    if (!e.children.empty()) add(sizeof(ecs::Children));
    for (const auto& [type, value] : e.components)
        if (const schema::Type* t = schema::find_type(type); t != nullptr && t->is_component && (takes(*t) || type == "Transform" || type == "AffineTransform")) add(t->size);
    return ecs::chunk_capacity(columns, bytes) == 0 ? bytes : 0;
}
}  // namespace

void detail::leave_out_broken(scene::Document& doc, std::string_view chunk_dir, std::vector<LeftOut>& left_out) {
    JAGE_PROFILE_ZONE("streaming.leave-out", "streaming");
    const std::string chunk(platform::file_name(chunk_dir));
    std::set<std::uint64_t> held;
    std::vector<std::pair<scene::LocalId, LeftOut>> gone;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e->stable != 0 && !held.insert(e->stable).second) { gone.emplace_back(id, LeftOut{chunk, e->name, e->stable, "", "another object of the chunk holds its stable id"}); continue; }
        const auto affine = e->components.find("AffineTransform");
        double m[12] = {};
        if (affine != e->components.end() && (!scene::read_affine_json(affine->second, m) || !scene::affine_matrix_valid(m)))
            gone.emplace_back(id, LeftOut{chunk, e->name, e->stable, "", "its AffineTransform matrix is not finite or singular"});
        else if (const std::size_t bytes = std::max(row_overflow(*e, &is_server_component), row_overflow(*e, &is_client_component)); bytes != 0)
            gone.emplace_back(id, LeftOut{chunk, e->name, e->stable, "", "its components need " + std::to_string(bytes) + " bytes in a row, more than a chunk of " + std::to_string(ecs::kChunkSize) + " holds", false, "its row is too large"});
    }
    for (auto& [id, l] : gone) {
        if (doc.find(id) == nullptr) continue;  // below one that went
        (void)doc.destroy(id);
        left_out.push_back(std::move(l));
    }
    std::vector<std::max_align_t> storage;
    for (const scene::LocalId id : doc.all()) {
        scene::Entity* e = doc.find(id);
        for (auto it = e->components.begin(); it != e->components.end();) {
            const schema::Type* type = schema::find_type(it->first);
            if (type == nullptr || !type->is_component) { ++it; continue; }
            std::string lost;
            bool names_nothing = false;
            scene::visit_entity_refs(*type, it->second, [&](std::string_view field, core::json::Value& value) {
                if (value.type() != core::json::Type::String || value.as_string().empty()) return;
                const std::string text = value.as_string();
                std::uint64_t stable = 0;
                const bool named = scene::parse_stable_ref(text, stable);
                const scene::LocalId local = named ? scene::LocalId{} : scene::LocalId::parse(text);
                if (named ? e->stable != 0 : local.valid() && doc.find(local) != nullptr) return;
                lost = "it references " + text + (named ? " and has no stable id itself" : ", which the chunk does not hold");
                names_nothing = names_nothing || !named;
                // a joint without one of its bodies would hold the other to the world
                if (it->first != "Joint") left_out.push_back(LeftOut{chunk, e->name, e->stable, it->first + "." + std::string(field), lost, false, named ? "no stable id of its own" : "no object of the chunk", !named});
                value = core::json::Value("");
            });
            if (it->first == "Joint" && !lost.empty()) {
                left_out.push_back(LeftOut{chunk, e->name, e->stable, it->first, std::move(lost), false, "one of its bodies is not in the chunk", names_nothing});
                it = e->components.erase(it);
                continue;
            }
            storage.assign(type->size / sizeof(std::max_align_t) + 1, {});
            if (type->copy != nullptr) type->copy(storage.data(), type->defaults);
            else std::memcpy(storage.data(), type->defaults, type->size);
            std::vector<schema::Issue> issues;
            static const schema::RefCodec codec{scene::scene_ref_codec().entity_to_text, [](std::string_view, std::uint64_t& ref) { ref = 0; return true; }, scene::scene_ref_codec().asset_to_text, scene::scene_ref_codec().asset_from_text};
            (void)schema::from_json(*type, it->second, storage.data(), issues, codec);
            if (type->copy != nullptr && type->destroy != nullptr) type->destroy(storage.data());
            const auto bad = std::ranges::find_if(issues, [](const schema::Issue& i) { return i.error; });
            std::string reason = bad == issues.end() ? std::string() : bad->field + ": " + bad->message;
            if (reason.empty() && it->first == "Collider" && e->stable == 0) reason = "a collider needs its object's stable id";
            if (reason.empty()) { ++it; continue; }
            left_out.push_back(LeftOut{chunk, e->name, e->stable, it->first, std::move(reason)});
            it = e->components.erase(it);
        }
    }
}

bool bake_server_package(scene::Document& doc, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t cx, std::uint32_t cz,
                         std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues) {
    return bake_server_package(doc, chunk_dir, ChunkSlot::cell(grid, cx, cz), out, stats, issues);
}

bool bake_server_package(scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& place, std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues) {
    return bake_server_package(doc, chunk_dir, place, {}, out, stats, issues);
}

bool bake_server_package(scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& place, std::span<const std::uint8_t> navigation, std::vector<std::uint8_t>& out, PackageStats& stats,
                         std::vector<scene::Issue>& issues) {
    JAGE_PROFILE_ZONE("streaming.bake", "streaming");
    stats = PackageStats{};
    const std::string dir(chunk_dir);
    const auto fail = [&](std::string entity, std::string component, std::string message) {
        issues.push_back(scene::Issue{dir, std::move(entity), std::move(component), "", "", std::move(message)});
        return false;
    };
    std::vector<std::uint8_t> flows;
    if (const auto bake = flow_section().bake) {
        std::string why;
        if (!bake(place.root, doc, flows, why)) return fail("", "Water", why);
    }
    ColliderReader colliders;
    if (std::string error; !colliders.init(error)) return fail("", "Collider", error);

    // classify: simulation state, static placement, or neither
    const std::vector<scene::LocalId> order = doc.all();
    std::map<std::uint32_t, std::size_t> slot;
    for (std::size_t i = 0; i < order.size(); ++i) slot[order[i].value] = i;
    std::vector<std::uint8_t> kept(order.size(), 0), eligible(order.size(), 0);
    std::map<std::uint64_t, std::size_t> by_stable;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const scene::Entity* e = doc.find(order[i]);
        if (e->stable != 0) by_stable[e->stable] = i;
        const bool state = carries_state(*e, stats.unregistered);
        bool collider = false, static_shape = false;
        if (const auto shape = e->components.find("Collider"); shape != e->components.end()) {
            collider = true;
            ColliderValue c;
            std::string error;
            if (!colliders.read(shape->second, c, error)) return fail(e->name, "Collider", error);
            // a trigger raises events, which name entities: it stays one
            static_shape = c.shape <= kLastStaticShape && !c.trigger;
        }
        // a collider switched off stays an entity, so the game can switch it on
        const bool off = collider && !scene::enabled_in_hierarchy(doc, order[i]);
        kept[i] = state || (collider && !static_shape) || off ? 1 : 0;
        eligible[i] = kept[i] == 0 && collider ? 1 : 0;
    }
    // what a kept entity needs stays an entity: its ancestors and the targets of its references
    std::set<std::uint64_t> externals;
    std::set<std::uint64_t> referrers;
    std::vector<std::size_t> work;
    for (std::size_t i = 0; i < order.size(); ++i) if (kept[i] != 0) work.push_back(i);
    const auto keep = [&](std::size_t i) { if (kept[i] == 0) { kept[i] = 1; work.push_back(i); } };
    while (!work.empty()) {
        const std::size_t i = work.back();
        work.pop_back();
        const scene::Entity* e = doc.find(order[i]);
        if (e->parent.valid()) if (const auto p = slot.find(e->parent.value); p != slot.end()) keep(p->second);
        for (const auto& [type, value] : e->components) {
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr || !is_server_component(*st)) continue;
            std::vector<std::pair<std::string, std::string>> refs;
            detail::collect_refs(*st, value, "", refs);
            for (const auto& [field, text] : refs) {
                std::uint64_t stable = 0;
                if (scene::parse_stable_ref(text, stable)) {
                    if (const auto t = by_stable.find(stable); t != by_stable.end()) keep(t->second);
                    else { externals.insert(stable); referrers.insert(e->stable); }
                    continue;
                }
                const scene::LocalId local = scene::LocalId::parse(text);
                if (const auto t = slot.find(local.value); local.valid() && t != slot.end()) keep(t->second);
                else return fail(e->name, type, "field " + field + " references " + text + ", which the chunk does not hold");
            }
        }
    }
    for (const std::uint64_t r : referrers) if (r == 0) return fail("", "", "an entity without a stable id references an always-loaded object");
    // a collider below a kept body is part of that body's shape (manual 35), one in a template of its clones': both stay entities
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (eligible[i] == 0) continue;
        for (const scene::Entity* a = doc.find(order[i]); a != nullptr && a->parent.valid();) {
            const auto p = slot.find(a->parent.value);
            if (p == slot.end()) break;
            a = doc.find(a->parent);
            if (kept[p->second] == 0 || !(a->components.contains("RigidBody") || a->components.contains("PrefabTemplate"))) continue;
            // with the plain pivots between: a dropped one takes its subtree along
            for (const scene::Entity* c = doc.find(order[i]); c != a; c = doc.find(c->parent)) kept[slot.at(c->id.value)] = 1;
            break;
        }
    }

    // static records: the world placement composed in double, its translation from the f32 origin the block's bodies sit at, rounded to f32 once
    StaticHead head;
    head.origin[0] = place.origin[0];
    head.origin[1] = place.origin[1];
    head.origin[2] = place.origin[2];
    std::vector<StaticRecord> statics;
    std::map<std::uint64_t, std::string> names;  // of the statics
    {
        std::vector<detail::Affine> world(order.size());
        std::vector<std::uint8_t> has_affine(order.size(), 0);
        for (std::size_t i = 0; i < order.size(); ++i) {
            const scene::Entity* e = doc.find(order[i]);
            detail::Affine parent;
            bool affine_chain = false;
            if (e->parent.valid()) if (const auto p = slot.find(e->parent.value); p != slot.end()) { parent = world[p->second]; affine_chain = has_affine[p->second] != 0; }
            if (const auto ait = e->components.find("AffineTransform"); ait != e->components.end()) {
                double m[12] = {};
                if (!scene::read_affine_json(ait->second, m) || !scene::affine_matrix_valid(m))
                    return fail(e->name, "AffineTransform", "non-finite or singular AffineTransform matrix");
                world[i] = parent * detail::affine_from_column_major(m);
                affine_chain = true;
            } else if (const auto t = e->components.find("Transform"); t != e->components.end()) {
                world[i] = parent * detail::local_transform(t->second);
            } else {
                world[i] = parent;
            }
            has_affine[i] = affine_chain ? 1 : 0;
            if (kept[i] != 0 || eligible[i] == 0) continue;
            if (e->stable == 0) return fail(e->name, "", "a static placement needs a stable id");
            ColliderValue c;
            std::string error;
            if (!colliders.read(e->components.find("Collider")->second, c, error)) return fail(e->name, "Collider", error);
            if (affine_chain && (c.shape == 1 || c.shape == 2 || c.shape == 3)) {
                core::json::Value rot_t(core::json::Object{});
                rot_t.set("rotation", core::json::Value(core::json::Array{
                    core::json::Value(static_cast<double>(c.rotation[0])), core::json::Value(static_cast<double>(c.rotation[1])),
                    core::json::Value(static_cast<double>(c.rotation[2])), core::json::Value(static_cast<double>(c.rotation[3]))}));
                const detail::Affine composed = world[i] * detail::local_transform(rot_t);
                double cm[12] = {};
                for (int col = 0; col < 3; ++col) for (int row = 0; row < 3; ++row) cm[col * 3 + row] = composed.m[row * 4 + col];
                if (scene::affine_linear_shear(cm) > 1e-5) {
                    stats.left_out.push_back(LeftOut{std::string(platform::file_name(chunk_dir)), e->name, e->stable, "Collider", "a Sphere, Capsule or Cylinder does not take the shear of its AffineTransform"});
                    continue;
                }
            }
            StaticRecord r;
            r.stable = e->stable;
            r.mesh = c.mesh;
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 3; ++row) r.matrix[col * 3 + row] = static_cast<float>(world[i].m[row * 4 + col] - (col == 3 ? body_origin(head.origin[row]) : 0.0));
            std::memcpy(r.size, c.size, sizeof r.size);
            std::memcpy(r.center, c.center, sizeof r.center);
            std::memcpy(r.rotation, c.rotation, sizeof r.rotation);
            const physics::MaterialValues m = baked_material(c.material, "entity " + e->name);
            r.friction = m.friction;
            r.restitution = m.restitution;
            r.set_material(c.material);
            r.shape = c.shape;
            r.layer = c.layer;
            r.collides_with = c.mask;
            statics.push_back(r);
            names[r.stable] = e->name;
        }
    }
    std::sort(statics.begin(), statics.end(), [](const StaticRecord& a, const StaticRecord& b) { return a.stable < b.stable; });

    // the document of the kept entities, server components only
    std::uint32_t dropped = 0;
    for (std::size_t i = 0; i < order.size(); ++i) if (kept[i] == 0 && eligible[i] == 0) ++dropped;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const scene::Entity* e = doc.find(order[i]);
        if (e != nullptr && kept[i] == 0) (void)doc.destroy(order[i]);
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
        scene::Entity* e = doc.find(order[i]);
        if (e == nullptr) continue;
        std::erase_if(e->components, [](const auto& kv) { const schema::Type* st = schema::find_type(kv.first); return st == nullptr || !is_server_component(*st); });
    }
    // a world-wide setting is the persistent scene's (manual 11): a chunk that loads with each column would bring one per chunk
    doc.singletons().clear();

    ecs::World world;
    for (const std::uint64_t id : externals) {
        const ecs::Entity placeholder = world.create<ecs::StableId>();
        world.get<ecs::StableId>(placeholder)->value = id;
    }
    // every row carries its chunk as owner, so the commit maps the rows in place and an unload finds them by owner
    const scene::Instantiated made = scene::instantiate(doc, world, scene::chunk_owner(place.chunk));
    if (!made.issues.empty()) { issues.insert(issues.end(), made.issues.begin(), made.issues.end()); return false; }
    const std::vector<std::uint8_t> entities = ecs::bake(world);

    // the rows in baked order, by their stable ids
    std::vector<StableEntry> table;
    std::vector<std::uint32_t> referrer_rows;
    std::uint32_t rows = 0;
    {
        ecs::World scratch;
        std::vector<ecs::Entity> created;
        if (!ecs::load_baked(scratch, entities, &created)) return fail("", "", "the chunk's bake does not load again");
        rows = static_cast<std::uint32_t>(created.size());
        for (std::uint32_t r = 0; r < rows; ++r) {
            const ecs::StableId* s = scratch.get_read<ecs::StableId>(created[r]);
            if (s == nullptr || s->value == 0) continue;
            const bool external = externals.contains(s->value) && scratch.archetype_of(created[r])->columns().size() == 1;
            table.push_back(StableEntry{s->value, static_cast<std::uint32_t>(external ? StableKind::External : StableKind::Row), r});
            if (!external && referrers.contains(s->value)) referrer_rows.push_back(r);
        }
    }
    // the terrain
    std::vector<std::uint8_t> heights;
    scene::HeightsHead hh;
    TerrainHead th;
    std::vector<float> field;
    std::vector<std::uint8_t> hole_bits, apron_cut, field_paint;
    std::vector<physics::TerrainLayerMaterial> layer_table;
    TerrainLayersHead layers_head;
    std::string file, holes_file, refused;
    if (!platform::checked_child(place.root, dir, scene::kTerrainFile, file, refused) || !platform::checked_child(place.root, dir, scene::kHolesFile, holes_file, refused)) return fail("", "", refused);
    if (place.heights && platform::exists(file)) {
        std::string error;
        if (!platform::read_file(file, heights)) return fail("", "", "cannot read " + file);
        if (!scene::check_heights(heights, hh, error)) return fail("", "", std::string(scene::kTerrainFile) + ": " + error);
        const std::span<const float> own(reinterpret_cast<const float*>(heights.data() + sizeof hh), static_cast<std::size_t>(hh.samples) * hh.samples);
        if (place.terrain != nullptr && place.terrain->set && place.grid != nullptr) {
            th.base = place.terrain->base;
            th.quantum = place.terrain->quantum;
            th.apron = terrain::kApron;
            core::Sha256 copied;
            if (!terrain::apron_heights(platform::parent_path(dir), *place.grid, place.x, place.z, own, hh.samples, field, copied, error, place.root, place.terrain)) return fail("", "", "the terrain's apron: " + error);
            if (!terrain::apron_holes(platform::parent_path(dir), *place.grid, place.x, place.z, hh.samples, apron_cut, error, place.root)) return fail("", "", "the terrain's apron: " + error);
            th.apron_hole_bytes = static_cast<std::uint32_t>(apron_cut.size());
        } else {
            field.assign(own.begin(), own.end());
        }
        std::vector<std::uint8_t> bytes;
        if (const std::string& holes = holes_file; terrain::read_tile_file(holes, bytes)) {
            std::vector<std::uint8_t> cut;
            if (!scene::check_holes(bytes, hh.samples - 1, cut, th.hole_quads, error)) return fail("", "", std::string(scene::kHolesFile) + ": " + error);
            hole_bits = scene::holes_bytes(hh.samples - 1, cut);
            hole_bits.erase(hole_bits.begin(), hole_bits.begin() + 16);
            th.hole_bytes = static_cast<std::uint32_t>(hole_bits.size());
        }
        // the world layers' materials and the paint they apply by, when a layer names one
        if (place.terrain != nullptr && place.terrain->set && std::any_of(place.terrain->layer_materials.begin(), place.terrain->layer_materials.end(), [](std::uint64_t m) { return m != 0; })) {
            for (std::size_t i = 0; i < place.terrain->layers.size(); ++i) {
                const std::uint64_t id = i < place.terrain->layer_materials.size() ? place.terrain->layer_materials[i] : 0;
                const physics::MaterialValues m = id != 0 ? baked_material(id, "terrain layer " + place.terrain->layers[i]) : physics::MaterialValues{};
                layer_table.push_back(physics::TerrainLayerMaterial{id, id != 0 ? m.friction : hh.friction, id != 0 ? m.restitution : hh.restitution});
            }
            if (th.apron != 0) {
                if (!terrain::apron_paint(platform::parent_path(dir), *place.grid, place.x, place.z, hh.samples, field_paint, error, place.root)) return fail("", "", "the terrain's paint: " + error);
            } else if (std::string paint_file; platform::checked_child(place.root, dir, scene::kPaintFile, paint_file, refused) && terrain::read_tile_file(paint_file, bytes)) {
                std::span<const std::uint8_t> indices;
                if (!scene::check_paint(bytes, hh.samples - 1, 0, indices, error)) return fail("", "", std::string(scene::kPaintFile) + ": " + error);
                field_paint.assign(indices.begin(), indices.end());
            }
            if (field_paint.empty()) layer_table.clear();
            layers_head.layers = static_cast<std::uint32_t>(layer_table.size());
            layers_head.paint_bytes = static_cast<std::uint32_t>(field_paint.size());
        }
    }
    for (std::uint32_t i = 0; i < statics.size(); ++i) table.push_back(StableEntry{statics[i].stable, static_cast<std::uint32_t>(StableKind::Static), i});
    if (!heights.empty()) table.push_back(StableEntry{hh.stable, static_cast<std::uint32_t>(StableKind::Terrain), 0});
    std::sort(table.begin(), table.end(), [](const StableEntry& a, const StableEntry& b) { return a.stable < b.stable; });
    for (std::size_t i = 1; i < table.size(); ++i)
        if (table[i].stable == table[i - 1].stable) return fail("", "", "stable id " + scene::stable_ref_text(table[i].stable) + " is held twice in the chunk");
    std::sort(referrer_rows.begin(), referrer_rows.end());


    // the bytes
    PackageHeader h;
    if (!flows.empty()) {
        h.version = kFlowPackageVersion;
        h.sections = kFlowSections;
    }
    h.x = place.x;
    h.z = place.z;
    h.rows = rows;
    h.statics = static_cast<std::uint32_t>(statics.size());
    h.samples = heights.empty() ? 0 : hh.samples;
    h.stable = static_cast<std::uint32_t>(table.size());
    h.externals = static_cast<std::uint32_t>(externals.size());
    h.dropped = dropped;
    const core::Sha256 fingerprint = server_schema_fingerprint();
    std::memcpy(&h.schema, fingerprint.bytes.data(), 8);
    head.count = h.statics;
    // with the saved shapes the heights leave the package: section 3 keeps the terrain's head, physics' heightfield its samples
    const auto assemble = [&](std::span<const std::uint8_t> shapes, std::uint32_t parts) {
        SectionEntry table_entries[kFlowSections];
        // the layer table after the holes holds 64-bit ids: its head starts at a multiple of 8
        const std::size_t hole_bytes = (pad4(hole_bits.size()) + pad4(apron_cut.size()) + 7) & ~std::size_t{7};
        const std::size_t layer_bytes = sizeof(TerrainLayersHead) + layer_table.size() * sizeof(physics::TerrainLayerMaterial) + pad4(field_paint.size());
        const std::size_t height_bytes = heights.empty() ? 0 : sizeof(scene::HeightsHead) + sizeof(TerrainHead) + hole_bytes + layer_bytes + (shapes.empty() ? field.size() * 4 : 0);
        const std::size_t sizes[kFlowSections] = {entities.size(), sizeof(StaticHead) + statics.size() * sizeof(StaticRecord), height_bytes, table.size() * sizeof(StableEntry), referrer_rows.size() * 4, shapes.size(), navigation.size(), flows.size()};
        const std::uint32_t items[kFlowSections] = {rows, h.statics, h.samples, h.stable, static_cast<std::uint32_t>(referrer_rows.size()), parts, navigation.empty() ? 0u : 1u, 1u};
        std::size_t at = align_up(kTableAt + h.sections * sizeof(SectionEntry));
        for (std::size_t i = 0; i < h.sections; ++i) {
            const std::size_t s = flows.empty() ? kByteOrder[i] : kFlowOrder[i];
            table_entries[s] = SectionEntry{static_cast<std::uint32_t>(s + 1), items[s], static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(sizes[s])};
            at = align_up(at + sizes[s]);
        }
        out.assign(table_entries[5].offset + sizes[5], 0);
        put(out, 0, &h, sizeof h);
        put(out, kTableAt, table_entries, h.sections * sizeof(SectionEntry));
        put(out, table_entries[0].offset, entities.data(), entities.size());
        put(out, table_entries[1].offset, &head, sizeof head);
        put(out, table_entries[1].offset + sizeof head, statics.data(), statics.size() * sizeof(StaticRecord));
        if (!heights.empty()) {
            put(out, table_entries[2].offset, heights.data(), sizeof(scene::HeightsHead));
            put(out, table_entries[2].offset + sizeof(scene::HeightsHead), &th, sizeof th);
            put(out, table_entries[2].offset + sizeof(scene::HeightsHead) + sizeof th, hole_bits.data(), hole_bits.size());
            put(out, table_entries[2].offset + sizeof(scene::HeightsHead) + sizeof th + ((hole_bits.size() + 3) & ~std::size_t{3}), apron_cut.data(), apron_cut.size());
            const std::size_t layers_at = table_entries[2].offset + sizeof(scene::HeightsHead) + sizeof th + hole_bytes;
            put(out, layers_at, &layers_head, sizeof layers_head);
            put(out, layers_at + sizeof layers_head, layer_table.data(), layer_table.size() * sizeof(physics::TerrainLayerMaterial));
            put(out, layers_at + sizeof layers_head + layer_table.size() * sizeof(physics::TerrainLayerMaterial), field_paint.data(), field_paint.size());
            if (shapes.empty()) put(out, layers_at + layer_bytes, field.data(), field.size() * 4);
        }
        put(out, table_entries[3].offset, table.data(), table.size() * sizeof(StableEntry));
        put(out, table_entries[4].offset, referrer_rows.data(), referrer_rows.size() * 4);
        put(out, table_entries[5].offset, shapes.data(), shapes.size());
        put(out, table_entries[6].offset, navigation.data(), navigation.size());
        if (!flows.empty()) put(out, table_entries[7].offset, flows.data(), flows.size());
        stats.entity_bytes = sizes[0];
        stats.static_bytes = sizes[1];
        stats.heightfield_bytes = sizes[2];
        stats.table_bytes = sizes[3] + sizes[4];
        stats.shape_bytes = sizes[5];
        stats.navigation_bytes = sizes[6];
    };
    assemble({}, 0);
    // the static block's shapes, built as physics builds them at load and saved: a load restores instead of building
    std::vector<std::uint8_t> saved;
    std::uint32_t parts = 0;
    if (!statics.empty() || !heights.empty()) {
        ServerPackage plain;
        physics::PreparedBlock block;
        std::string error;
        if (!decode_server_package(out, plain, error)) return fail("", "", "the package does not decode: " + error);
        std::vector<physics::StaticRecord> records;
        physics::StaticBlockDesc desc;
        static_block_desc(plain, place.chunk, records, desc);
        if (!physics::prepare_static_block(desc, block, error)) {
            const std::vector<physics::RejectedRecord> rejected = physics::rejected_static_records(desc);
            if (rejected.empty()) return fail("", "Collider", error);
            for (const physics::RejectedRecord& r : rejected) {
                stats.left_out.push_back(LeftOut{std::string(platform::file_name(chunk_dir)), names[r.stable_id], r.stable_id, "Collider", r.reason});
                std::erase_if(statics, [&](const StaticRecord& s) { return s.stable == r.stable_id; });
                std::erase_if(table, [&](const StableEntry& s) { return s.stable == r.stable_id; });
            }
            std::uint32_t at = 0;
            for (StableEntry& s : table) if (s.kind == static_cast<std::uint32_t>(StableKind::Static)) s.index = at++;
            h.statics = head.count = static_cast<std::uint32_t>(statics.size());
            h.stable = static_cast<std::uint32_t>(table.size());
            assemble({}, 0);
            if (!decode_server_package(out, plain, error)) return fail("", "", "the package does not decode: " + error);
            static_block_desc(plain, place.chunk, records, desc);
            if (!physics::prepare_static_block(desc, block, error)) return fail("", "Collider", error);
        }
        if (block.bodies() == 0)
            for (const StaticRecord& s : statics) stats.left_out.push_back(LeftOut{std::string(platform::file_name(chunk_dir)), names[s.stable], s.stable, "Collider", "physics builds no body from it"});
        else if (!physics::save_static_block(block, saved, error)) return fail("", "", error);
        parts = block.bodies();
    }
    assemble(saved, parts);
    stats.rows = rows;
    stats.statics = h.statics;
    stats.samples = h.samples;
    stats.externals = h.externals;
    stats.dropped = dropped;
    stats.stable = h.stable;
    stats.bytes = out.size();
    return true;
}

bool bake_server_chunk(const scene::Project& project, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z,
                       std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues) {
    return bake_server_chunk(project, chunk_dir, ChunkSlot::cell(grid, x, z), out, stats, issues);
}

void bind_chunk_materials(const scene::Project& project, const scene::Document& chunk, const scene::WorldTerrain* terrain) {
    std::set<std::uint64_t> ids;
    for (const scene::LocalId id : chunk.all()) {
        const scene::Entity* e = chunk.find(id);
        if (e == nullptr) continue;
        const auto it = e->components.find("Collider");
        if (it == e->components.end()) continue;
        const core::json::Value* m = it->second.find("material");
        if (m != nullptr && m->type() == core::json::Type::String && !m->as_string().empty()) ids.insert(std::strtoull(m->as_string().c_str(), nullptr, 16));
    }
    if (terrain != nullptr) ids.insert(terrain->layer_materials.begin(), terrain->layer_materials.end());
    ids.erase(0);
    for (const std::uint64_t id : ids) {
        bool found = true;
        (void)physics::resolve_project_material(project, id, found);
    }
}

bool load_server_chunk(const scene::Project& project, std::string_view chunk_dir, scene::Document& expanded, std::vector<scene::Issue>& issues, std::vector<LeftOut>* left_out) {
    scene::Document doc;
    std::string load_error;
    if (!project.load_folder(chunk_dir, doc, issues, load_error)) {
        if (!load_error.empty()) issues.push_back(scene::Issue{std::string(chunk_dir), "", "", "", "", load_error});
        return false;
    }
    bool has_prefab = false;
    for (const scene::LocalId id : doc.all()) if (doc.find(id)->prefab != nullptr) { has_prefab = true; break; }
    const auto bind = [&](scene::Document& d) {
        bind_chunk_materials(project, d, nullptr);
        std::vector<LeftOut> unread;
        detail::bind_colliders(project, d, chunk_dir, left_out != nullptr ? *left_out : unread);
        return true;
    };
    if (!has_prefab) {
        expanded = std::move(doc);
        return bind(expanded);
    }
    // only prefabs registered in project.json: their digests are part of the derivation key
    scene::PrefabCache loaded;
    const scene::PrefabLoader loader = [&](std::string_view path) -> const scene::Document* {
        const bool registered = std::any_of(project.documents().begin(), project.documents().end(), [&](const scene::DocumentEntry& d) { return d.kind == "prefab" && d.path == path; });
        return registered ? loaded.get(project, path) : nullptr;
    };
    std::vector<scene::Issue> unexpanded;
    if (!scene::expand_prefabs(doc, loader, expanded, unexpanded, loaded) && unexpanded.empty()) return false;
    if (left_out != nullptr) detail::leave_out_prefabs(chunk_dir, unexpanded, *left_out);
    return bind(expanded);
}

bool detail::bake_read_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& slot, std::span<const std::uint8_t> navigation, std::vector<std::uint8_t>& out,
                             PackageStats& stats, std::vector<scene::Issue>& issues, scene::Document* kept) {
    scene::Document doc;
    std::vector<LeftOut> unread;
    const std::size_t at = issues.size();
    if (!load_server_chunk(project, chunk_dir, doc, issues, &unread)) return false;
    bind_chunk_materials(project, scene::Document{}, slot.terrain);
    const std::size_t loaded = issues.size();
    // the failure is the bake's: what the load only reported is no reason
    const auto refused = [&](std::vector<scene::Issue> why) { issues.resize(at); issues.insert(issues.end(), std::make_move_iterator(why.begin()), std::make_move_iterator(why.end())); return false; };
    const auto load = [&](scene::Document& into, std::vector<LeftOut>* broken) {
        std::vector<scene::Issue> again;
        std::vector<LeftOut> same;
        if (!load_server_chunk(project, chunk_dir, into, again, &same)) {
            again.insert(again.begin(), scene::Issue{std::string(chunk_dir), "", "", "", "", "the chunk was read and did not read a second time: its files changed during the bake"});
            return refused(std::move(again));
        }
        if (broken != nullptr) leave_out_broken(into, chunk_dir, *broken);
        return true;
    };
    const auto ids = [](const scene::Document& d) {
        std::vector<std::uint64_t> out;
        for (const scene::LocalId id : d.all()) out.push_back(d.find(id)->stable);
        return out;
    };
    const std::vector<std::uint64_t> first = kept != nullptr ? ids(doc) : std::vector<std::uint64_t>{};
    std::vector<LeftOut> broken;
    bool whole = true;
    if (!bake_server_package(doc, chunk_dir, slot, navigation, out, stats, issues)) {
        // once more without the objects and components that do not read
        whole = false;
        std::vector<scene::Issue> why(issues.begin() + static_cast<std::ptrdiff_t>(loaded), issues.end());
        if (!load(doc, &broken)) return false;
        if (broken.empty()) return refused(std::move(why));
        why.clear();
        if (!bake_server_package(doc, chunk_dir, slot, navigation, out, stats, why)) return refused(std::move(why));
        issues.resize(loaded);
        join_left_out(std::move(broken), stats.left_out);
    }
    join_left_out(std::move(unread), stats.left_out);
    if (kept == nullptr) return true;
    // the bake consumes its document: the package's own is read once more, without the same parts
    std::vector<LeftOut> same;
    if (!load(*kept, whole ? nullptr : &same)) return false;
    if (whole && ids(*kept) != first) return refused({scene::Issue{std::string(chunk_dir), "", "", "", "", "the chunk read a second time holds other objects: its files changed during the bake"}});
    erase_colliders(*kept, stats.left_out);
    return true;
}

bool bake_server_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& place, std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues,
                       const BakeWorld* world) {
    ChunkSlot slot = place;
    slot.root = project.resolved_root().get();
    std::vector<std::uint8_t> navigation;
    bool incomplete = stats.incomplete;
    const SectionBaker baker = section_baker();
    if (world != nullptr && baker.bake != nullptr) {
        std::string error;
        if (!baker.bake(*world, place.chunk, navigation, error)) { issues.push_back(scene::Issue{std::string(chunk_dir), "", "NavSettings", "", "", "navigation: " + error}); return false; }
        incomplete = !error.empty();
    }
    if (!detail::bake_read_chunk(project, chunk_dir, slot, navigation, out, stats, issues)) return false;
    stats.incomplete = incomplete;
    return true;
}

bool decode_server_package(std::span<const std::uint8_t> bytes, ServerPackage& out, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.decode", "streaming");
    static_assert(alignof(StaticRecord) <= alignof(std::uint64_t) && alignof(StableEntry) <= alignof(std::uint64_t) && alignof(TerrainHead) <= alignof(std::uint64_t));
    if (reinterpret_cast<std::uintptr_t>(bytes.data()) % alignof(std::uint64_t) != 0) { error = "the package bytes do not start on 8 bytes"; return false; }
    if (bytes.size() < kTableAt + kOldSections * sizeof(SectionEntry)) { error = "shorter than its header and section table"; return false; }
    ServerPackage p;
    std::memcpy(&p.header, bytes.data(), sizeof p.header);
    const PackageHeader& h = p.header;
    if (std::memcmp(h.magic, kPackageMagic, 8) != 0) { error = "not a server package (magic JAGESPKG)"; return false; }
    if (h.version < kOldestPackageVersion || h.version > kFlowPackageVersion) { error = "package version " + std::to_string(h.version) + ", this engine reads " + std::to_string(kOldestPackageVersion) + " to " + std::to_string(kFlowPackageVersion); return false; }
    const std::size_t count = h.version == kFlowPackageVersion ? kFlowSections : h.version >= 6 ? kSections : kOldSections;
    if (h.sections != count || h.zero != 0 || h.zero2 != 0) { error = "the header does not name " + std::to_string(count) + " sections"; return false; }
    if (bytes.size() < kTableAt + count * sizeof(SectionEntry)) { error = "shorter than its header and section table"; return false; }
    SectionEntry s[kFlowSections];
    std::memcpy(s, bytes.data() + kTableAt, count * sizeof(SectionEntry));
    if (count == kOldSections) s[6] = SectionEntry{7, 0, s[5].offset, 0};
    std::uint64_t end = kTableAt + count * sizeof(SectionEntry);
    for (std::size_t o = 0; o < count; ++o) {
        const std::size_t i = count == kFlowSections ? kFlowOrder[o] : count == kSections ? kByteOrder[o] : o;
        if (s[i].id != i + 1 || s[i].offset % kPackageAlign != 0 || static_cast<std::uint64_t>(s[i].offset) + s[i].bytes > bytes.size()) { error = "section " + std::to_string(i + 1) + " lies outside the package"; return false; }
        // in byte order and disjoint, as written: the shapes are the last section
        if (s[i].offset < end) { error = "section " + std::to_string(i + 1) + " overlaps the section or table before it"; return false; }
        end = static_cast<std::uint64_t>(s[i].offset) + s[i].bytes;
    }
    const auto at = [&](std::size_t i) { return bytes.data() + s[i].offset; };
    if (s[0].items != h.rows || s[0].bytes < 8 || std::memcmp(at(0), "JAGECHNK", 8) != 0) { error = "the entity section is not a JAGECHNK bake of the header's rows"; return false; }
    p.entities = bytes.subspan(s[0].offset, s[0].bytes);
    if (s[1].items != h.statics || s[1].bytes != sizeof(StaticHead) + static_cast<std::uint64_t>(h.statics) * sizeof(StaticRecord)) { error = "the static section does not hold the header's records"; return false; }
    std::memcpy(&p.statics_head, at(1), sizeof p.statics_head);
    if (p.statics_head.count != h.statics || p.statics_head.record_bytes != sizeof(StaticRecord)) { error = "the static block's head does not match the header"; return false; }
    p.statics = std::span<const StaticRecord>(reinterpret_cast<const StaticRecord*>(at(1) + sizeof(StaticHead)), h.statics);
    for (std::size_t i = 0; i < p.statics.size(); ++i) {
        const StaticRecord& r = p.statics[i];
        static constexpr std::uint8_t zero[4]{};
        const bool material_fine = h.version >= kMaterialsFrom || r.material_id() == 0;
        if (r.shape > kLastStaticShape || r.layer > 15 || std::memcmp(r.zero, zero, sizeof zero) != 0 || !material_fine || (i != 0 && !(p.statics[i - 1].stable < r.stable))) { error = "static record " + std::to_string(i) + " is out of range or out of order"; return false; }
    }
    if (h.samples == 0) {
        if (s[2].bytes != 0 || s[2].items != 0) { error = "a heightfield section without samples in the header"; return false; }
    } else if (h.samples < scene::kMinHeightSamples || h.samples > scene::kMaxHeightSamples) {
        error = "the header's samples per axis are " + std::to_string(h.samples) + ", a tile has " + std::to_string(scene::kMinHeightSamples) + " to " + std::to_string(scene::kMaxHeightSamples);
        return false;
    } else {
        constexpr std::size_t heads = sizeof(scene::HeightsHead) + sizeof(TerrainHead);
        std::memcpy(&p.heights_head, at(2), std::min<std::size_t>(sizeof p.heights_head, s[2].bytes));
        if (s[2].bytes >= heads) std::memcpy(&p.terrain_head, at(2) + sizeof(scene::HeightsHead), sizeof p.terrain_head);
        const TerrainHead& th = p.terrain_head;
        const std::uint64_t side = static_cast<std::uint64_t>(h.samples) + 2ull * th.apron, quads = static_cast<std::uint64_t>(h.samples - 1) * (h.samples - 1);
        const std::uint64_t own_holes = (static_cast<std::uint64_t>(th.hole_bytes) + 3) & ~std::uint64_t{3};
        const std::uint64_t packed_holes = own_holes + ((static_cast<std::uint64_t>(th.apron_hole_bytes) + 3) & ~std::uint64_t{3});
        const std::uint64_t holes = h.version >= kMaterialsFrom ? (packed_holes + 7) & ~std::uint64_t{7} : packed_holes;
        const std::uint64_t ring_side = static_cast<std::uint64_t>(h.samples - 1) + 2ull * physics::kTerrainHoleRing;
        const std::uint64_t ring_bytes = h.samples < 4 ? 0 : (ring_side * ring_side - quads + 7) / 8;
        // version 7: the layer table and the paint after the holes
        TerrainLayersHead lh;
        std::uint64_t layer_bytes = 0;
        if (h.version >= kMaterialsFrom) {
            if (s[2].bytes >= heads + holes + sizeof lh) std::memcpy(&lh, at(2) + heads + holes, sizeof lh);
            layer_bytes = sizeof lh + static_cast<std::uint64_t>(lh.layers) * sizeof(physics::TerrainLayerMaterial) + ((static_cast<std::uint64_t>(lh.paint_bytes) + 3) & ~std::uint64_t{3});
        }
        const std::uint64_t field_quads = (side - 1) * (side - 1);
        const bool layers_fine = lh.layers <= 255 && (lh.paint_bytes == 0 ? lh.layers == 0 : lh.paint_bytes == field_quads && lh.layers != 0);
        const std::uint64_t want = heads + holes + layer_bytes + (s[5].bytes != 0 ? 0 : side * side * 4);
        // with an apron the shape codes on the world's grid, whose top is a finite f32 below FLT_MAX; without one there is no grid
        scene::WorldTerrain grid;
        grid.samples = h.samples;
        grid.base = th.base;
        grid.quantum = th.quantum;
        std::string why;
        const bool grid_fine = th.apron != 0 ? grid.valid(why) : th.base == 0 && th.quantum == 0;
        const bool head_fine = layers_fine && (th.apron == 0 || th.apron == terrain::kApron) && (th.apron_hole_bytes == 0 || (th.apron != 0 && th.apron_hole_bytes == ring_bytes)) && (th.hole_bytes == 0 ? th.hole_quads == 0 : th.hole_bytes == (quads + 7) / 8 && th.hole_quads != 0) && grid_fine;
        if (s[2].items != h.samples || s[2].bytes < heads || !head_fine || s[2].bytes != want || p.heights_head.samples != h.samples || std::memcmp(p.heights_head.magic, scene::kHeightsMagic, 8) != 0 ||
            p.heights_head.stable == 0) {
            error = !head_fine ? "the terrain head is out of range" : s[5].bytes != 0 ? "the heightfield section is not the terrain's heads and holes alone beside the saved shapes" : "the heightfield section does not hold the header's samples";
            return false;
        }
        if (std::string why_head; !scene::check_heights_head(p.heights_head, why_head)) { error = "the terrain's heights head: " + why_head; return false; }
        if (th.hole_bytes != 0) {
            p.holes = std::span<const std::uint8_t>(at(2) + heads, th.hole_bytes);
            std::uint64_t cut = 0;
            for (const std::uint8_t b : p.holes) cut += static_cast<std::uint64_t>(std::popcount(b));
            if ((quads % 8 != 0 && (p.holes.back() >> (quads % 8)) != 0) || cut != th.hole_quads) { error = "the hole bits do not count the head's cut quads"; return false; }
        }
        if (th.apron_hole_bytes != 0) p.apron_holes = std::span<const std::uint8_t>(at(2) + heads + own_holes, th.apron_hole_bytes);
        if (lh.layers != 0) {
            p.layers = std::span<const physics::TerrainLayerMaterial>(reinterpret_cast<const physics::TerrainLayerMaterial*>(at(2) + heads + holes + sizeof lh), lh.layers);
            p.paint = std::span<const std::uint8_t>(at(2) + heads + holes + sizeof lh + static_cast<std::size_t>(lh.layers) * sizeof(physics::TerrainLayerMaterial), lh.paint_bytes);
            for (const physics::TerrainLayerMaterial& l : p.layers) if (!std::isfinite(l.friction) || !std::isfinite(l.restitution)) { error = "a terrain layer's friction or restitution is not finite"; return false; }
        }
        if (s[5].bytes == 0) p.heights = std::span<const float>(reinterpret_cast<const float*>(at(2) + heads + holes + layer_bytes), static_cast<std::size_t>(side * side));
    }
    if (s[3].items != h.stable || s[3].bytes != static_cast<std::uint64_t>(h.stable) * sizeof(StableEntry)) { error = "the stable-id section does not hold the header's entries"; return false; }
    p.stable = std::span<const StableEntry>(reinterpret_cast<const StableEntry*>(at(3)), h.stable);
    std::uint32_t externals = 0;
    for (std::size_t i = 0; i < p.stable.size(); ++i) {
        const StableEntry& e = p.stable[i];
        const bool row = e.kind == static_cast<std::uint32_t>(StableKind::Row) || e.kind == static_cast<std::uint32_t>(StableKind::External);
        const bool terrain = e.kind == static_cast<std::uint32_t>(StableKind::Terrain);
        const bool bad = e.kind > 3 || (row && e.index >= h.rows) || (terrain && (e.index != 0 || h.samples == 0 || e.stable != p.heights_head.stable)) || (e.kind == 1 && e.index >= h.statics);
        if (bad || (i != 0 && !(p.stable[i - 1].stable < e.stable))) { error = "stable-id entry " + std::to_string(i) + " is out of range or out of order"; return false; }
        if (e.kind == static_cast<std::uint32_t>(StableKind::External)) ++externals;
    }
    if (externals != h.externals) { error = "the header's external count differs from the stable-id table"; return false; }
    if (s[4].bytes != static_cast<std::uint64_t>(s[4].items) * 4) { error = "the referrer section has the wrong size"; return false; }
    p.referrers = std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(at(4)), s[4].items);
    for (std::size_t i = 0; i < p.referrers.size(); ++i)
        if (p.referrers[i] >= h.rows || (i != 0 && !(p.referrers[i - 1] < p.referrers[i]))) { error = "referrer " + std::to_string(i) + " is out of range or out of order"; return false; }
    if (s[5].bytes == 0) {
        if (s[5].items != 0) { error = "a shape section without shapes"; return false; }
    } else {
        if (s[5].bytes < 16 || s[5].items == 0 || (h.statics == 0 && h.samples == 0)) { error = "the shape section is not a saved static block"; return false; }
        p.shapes = bytes.subspan(s[5].offset, s[5].bytes);
        std::memcpy(&p.shapes_format, p.shapes.data(), 8);
    }
    if (s[6].bytes != 0) {
        if (s[6].items != 1 || s[6].bytes < 64) { error = "the navigation section is not one tile set"; return false; }
        p.navigation = bytes.subspan(s[6].offset, s[6].bytes);
    }
    if (count == kFlowSections) {
        const auto decode = flow_section().decode;
        if (s[7].items != 1 || !s[7].bytes || !decode) { error = "missing water flow data or reader"; return false; }
        if (!decode(bytes.subspan(s[7].offset, s[7].bytes), p.flows, error)) return false;
    }
    p.bytes = bytes.size();
    out = p;
    return true;
}

bool detail::static_collider(const core::json::Value& collider, bool& is_static, std::string& error) {
    ColliderReader reader;
    ColliderValue c;
    if (!reader.init(error) || !reader.read(collider, c, error)) return false;
    is_static = c.shape <= kLastStaticShape && !c.trigger;
    return true;
}

bool commit_server_package(ecs::World& world, const ServerPackage& package, std::vector<ecs::Entity>& rows, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.commit", "streaming");
    if (!detail::commit_baked_rows(world, package.entities, package.names_taken, package.stable, package.referrers, package.header.externals, package.header.rows, rows, error)) return false;
    if (package.flows) package.flows(world, rows);
    return true;
}

void static_block_desc(const ServerPackage& package, std::uint32_t chunk, std::vector<physics::StaticRecord>& records, physics::StaticBlockDesc& out) {
    records.resize(package.statics.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        const StaticRecord& r = package.statics[i];
        physics::StaticRecord& o = records[i];
        o.stable_id = r.stable;
        o.shape = static_cast<physics::ShapeKind>(r.shape);
        o.size = physics::Vec3{r.size[0], r.size[1], r.size[2]};
        o.center = physics::Vec3{r.center[0], r.center[1], r.center[2]};
        o.rotation = physics::Quat{r.rotation[0], r.rotation[1], r.rotation[2], r.rotation[3]};
        o.mesh = r.mesh;
        o.material = r.material_id();
        o.friction = r.friction;
        o.restitution = r.restitution;
        o.layer = r.layer;
        o.collides_with = r.collides_with;
        std::memcpy(o.matrix, r.matrix, sizeof o.matrix);
    }
    out = physics::StaticBlockDesc{};
    out.chunk = chunk;
    const double* origin = package.statics_head.origin;
    out.origin = physics::Vec3{static_cast<float>(origin[0]), static_cast<float>(origin[1]), static_cast<float>(origin[2])};
    out.relative = package.header.version >= kRelativeFrom;
    out.records = records;
    if (package.header.samples != 0) {
        const scene::HeightsHead& t = package.heights_head;
        out.terrain.stable_id = t.stable;
        out.terrain.samples = t.samples;
        out.terrain.spacing = t.spacing;
        const double base[3] = {out.relative ? body_origin(origin[0]) : 0.0, out.relative ? body_origin(origin[1]) : 0.0, out.relative ? body_origin(origin[2]) : 0.0};
        out.terrain.origin = physics::Vec3{static_cast<float>(t.corner[0] - base[0]), static_cast<float>(t.corner[1] - base[1]), static_cast<float>(t.corner[2] - base[2])};
        out.terrain.heights = package.heights;
        out.terrain.apron = package.terrain_head.apron;
        if (package.terrain_head.quantum > 0) {
            out.terrain.min_height = static_cast<float>(package.terrain_head.base);
            out.terrain.max_height = static_cast<float>(package.terrain_head.base + package.terrain_head.quantum * 65535.0);
        }
        out.terrain.holes = package.holes;
        out.terrain.apron_holes = package.apron_holes;
        out.terrain.friction = t.friction;
        out.terrain.restitution = t.restitution;
        out.terrain.paint = package.paint;
        out.terrain.layers = package.layers;
        out.terrain.layer = t.layer;
        out.terrain.collides_with = t.collides_with;
    }
}

core::Vec3d record_world_position(const ServerPackage& package, const StaticRecord& record) noexcept {
    const double* o = package.statics_head.origin;
    const double base[3] = {package.header.version >= kRelativeFrom ? body_origin(o[0]) : 0.0, package.header.version >= kRelativeFrom ? body_origin(o[1]) : 0.0, package.header.version >= kRelativeFrom ? body_origin(o[2]) : 0.0};
    return core::Vec3d{base[0] + static_cast<double>(record.matrix[9]), base[1] + static_cast<double>(record.matrix[10]), base[2] + static_cast<double>(record.matrix[11])};
}

bool prepare_package_block(const ServerPackage& package, std::uint32_t chunk, physics::PreparedBlock& out, bool& restored, std::string& error, const schema::Vec3d* frame_ecef) {
    JAGE_PROFILE_ZONE("streaming.block", "streaming");
    std::vector<physics::StaticRecord> records;
    physics::StaticBlockDesc desc;
    static_block_desc(package, chunk, records, desc);
    if (frame_ecef != nullptr) {
        desc.frame_ecef = *frame_ecef;
        desc.has_frame = true;
    }
    restored = !package.shapes.empty() && package.shapes_format == physics::static_block_format();
    if (restored) return physics::restore_static_block(desc, package.shapes, out, error);
    if (package.header.samples != 0 && package.heights.empty()) {
        error = "chunk " + std::to_string(chunk) + ": its terrain is in the package only as saved shapes of physics format " + std::to_string(package.shapes_format) + ", this engine's is " +
                std::to_string(physics::static_block_format()) + ": bake the package again (its derivation key names the physics format)";
        return false;
    }
    return physics::prepare_static_block(desc, out, error);
}

bool made_from_records(const ServerPackage& package) noexcept {
    return std::none_of(package.statics.begin(), package.statics.end(), [](const StaticRecord& r) {
        return r.shape == static_cast<std::uint8_t>(physics::ShapeKind::Convex) || r.shape == static_cast<std::uint8_t>(physics::ShapeKind::Mesh);
    });
}

void drop_saved_shapes(std::vector<std::uint8_t>& bytes, ServerPackage& view) {
    if (view.shapes.empty()) return;
    const std::size_t keep = static_cast<std::size_t>(view.shapes.data() - bytes.data());
    std::vector<std::uint8_t> kept(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(keep));
    const auto rebase = [&](const auto* p) { return reinterpret_cast<decltype(p)>(kept.data() + (reinterpret_cast<const std::uint8_t*>(p) - bytes.data())); };
    view.entities = std::span<const std::uint8_t>(rebase(view.entities.data()), view.entities.size());
    view.statics = std::span<const StaticRecord>(rebase(view.statics.data()), view.statics.size());
    if (!view.heights.empty()) view.heights = std::span<const float>(rebase(view.heights.data()), view.heights.size());
    if (!view.holes.empty()) view.holes = std::span<const std::uint8_t>(rebase(view.holes.data()), view.holes.size());
    if (!view.apron_holes.empty()) view.apron_holes = std::span<const std::uint8_t>(rebase(view.apron_holes.data()), view.apron_holes.size());
    if (!view.layers.empty()) view.layers = std::span<const physics::TerrainLayerMaterial>(rebase(view.layers.data()), view.layers.size());
    if (!view.paint.empty()) view.paint = std::span<const std::uint8_t>(rebase(view.paint.data()), view.paint.size());
    view.stable = std::span<const StableEntry>(rebase(view.stable.data()), view.stable.size());
    view.referrers = std::span<const std::uint32_t>(rebase(view.referrers.data()), view.referrers.size());
    if (!view.navigation.empty()) view.navigation = std::span<const std::uint8_t>(rebase(view.navigation.data()), view.navigation.size());
    view.shapes = {};
    view.bytes = kept.size();
    bytes = std::move(kept);
}

}  // namespace jage::streaming
