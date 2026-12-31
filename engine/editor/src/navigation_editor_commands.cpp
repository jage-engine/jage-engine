// Navigation in the editor (manual 47, "Editor"): settings, agents, obstacles, links, modifiers and volumes as undoable document edits,
// the bake the view draws and path, sample and ray queries on it; each a `jage edit` and MCP command.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include "document_world.hpp"
#include "navigation_view.hpp"
#include "world_audit.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace nav = jage::navigation;
using schema::Vec3;

constexpr std::string_view kStateKey = "nav";
constexpr std::size_t kMaxOverlayPolygons = 60000;

// The kept bake (a scene's or the edited world's tiles as meshes), the view's switches and a link handle's drag.
struct NavState final : CommandState {
    bool show = false;      // a bake that is kept switches it on, once the user chose (nav.view) his choice stays
    bool chosen = false;
    std::uint32_t profile = 0;
    std::string document;  // what the kept bake is of: the scene's or the world's name
    bool world = false;
    bool fresh = false;  // made for the query that runs next
    std::uint64_t project = 0;  // the session's project_revision it was made in
    std::map<std::string, std::uint64_t> contents;  // the open documents' content hashes the bake read; 0: it read another, saved content
    nav::TileSet set;
    std::vector<std::unique_ptr<nav::Mesh>> meshes;
    std::vector<nav::MeshOutline> outlines;
    NavOverlay overlay;
    std::uint64_t overlay_of = 0;  // Mesh::revision of the polygons in it
    bool overlay_shifted = false;
    scene::WorldSpace overlay_space = scene::WorldSpace::Geodetic;
    core::Vec3d overlay_ecef{}, overlay_frame{};
    const scene::Document* marked_doc = nullptr;  // the document, in its revision, whose links and obstacles `marked` lists
    std::uint64_t marked_revision = 0;
    std::size_t marked_of = 0;
    std::vector<scene::LocalId> marked;
    std::uint64_t links_for = ~0ull;  // the session's version the link tables were set from
    struct LinkRef { std::string document; scene::LocalId id; };
    std::vector<LinkRef> links;  // link table entity k + 1
    bool dragging = false;
    LinkHandle drag;
    Vec3 drag_point{};
};

NavState& state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state(kStateKey);
    if (slot == nullptr || static_cast<NavState&>(*slot).project != s.project_revision()) {
        slot = std::make_unique<NavState>();
        static_cast<NavState&>(*slot).project = s.project_revision();
    }
    return static_cast<NavState&>(*slot);
}

std::string hex16(std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); return buf; }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value vec(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
bool vector_arg(const Value* v, Vec3& out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != 3) return false;
    double d[3];
    for (std::size_t i = 0; i < 3; ++i) {
        if (!v->as_array()[i].is_number() || !std::isfinite(v->as_array()[i].as_double())) return false;
        d[i] = v->as_array()[i].as_double();
    }
    out = Vec3{static_cast<float>(d[0]), static_cast<float>(d[1]), static_cast<float>(d[2])};
    return true;
}
scene::LocalId id_arg(Session& s, const CommandArgs& a) {
    const std::string v = a.str("id");
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}
const Value* component(const scene::Entity& e, std::string_view type) {
    const auto it = e.components.find(std::string(type));
    return it != e.components.end() ? &it->second : nullptr;
}
template <class T> Value to_value(std::string_view type, const T& v) { return schema::to_json(*schema::find_type(type), &v, scene::scene_ref_codec()); }
// a JSON object read by its schema type: false naming the first field that does not fit
template <class T> bool read_as(std::string_view type, const Value& in, T& out, std::string& error) {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) { error = std::string(type) + " is not registered"; return false; }
    out = T{};
    std::vector<schema::Issue> issues;
    if (schema::from_json(*t, in, &out, issues, scene::scene_ref_codec())) return true;
    for (const schema::Issue& i : issues)
        if (i.error) { error = std::string(type) + (i.field.empty() ? "" : "." + i.field) + ": " + i.message; return false; }
    error = std::string(type) + ": does not read";
    return false;
}
// The entity's component (its defaults when it has none) with the params named in `fields` set, as its schema reads it.
template <class T> bool merged(const scene::Entity* e, std::string_view type, const CommandArgs& a, std::span<const std::string_view> fields, Value base, T& out, std::string& error) {
    const Value* have = e != nullptr ? component(*e, type) : nullptr;
    Value v = have != nullptr && have->type() == Type::Object ? *have : base.type() == Type::Object ? std::move(base) : Value(Object{});
    for (const std::string_view f : fields)
        if (const Value* p = a.get(f); p != nullptr && !p->is_null()) v.set(f, *p);
    return read_as(type, v, out, error);
}
Vec3 apply(const scene::Mat4& m, Vec3 p) { return m.transform_point(p); }

// ---- the documents the commands read and edit -----------------------------------------------------------------------------------

// The edited streamed world when the active document belongs to it, else the active scene: what nav.bake bakes and the view shows.
std::string target_name(Session& s, bool& world) {
    OpenDocument* d = s.active();
    world = d != nullptr && s.world_editing() != nullptr && s.in_edited_world(d->name);
    return world ? s.world_editing()->world : d != nullptr ? d->name : std::string();
}
std::uint64_t content_hash(const scene::Document& d) {
    std::uint64_t h = core::fnv1a64("jage-nav-document");
    const auto mix = [&h](const std::string& text) { h = core::xxh64(text.data(), text.size(), h); };
    for (const auto& [type, v] : d.singletons()) { mix(type); mix(core::json::write_line(v)); }
    for (const scene::LocalId id : d.all()) {
        const scene::Entity& e = *d.find(id);
        mix(id.str() + e.parent.str());
        for (const auto& [type, v] : e.components) { mix(type); mix(core::json::write_line(v)); }
    }
    return h;
}
// The documents whose links and obstacles count: the scene, or every open document of the edited world.
std::vector<const OpenDocument*> target_documents(Session& s) {
    bool world = false;
    const std::string name = target_name(s, world);
    std::vector<const OpenDocument*> out;
    for (const std::unique_ptr<OpenDocument>& d : s.documents())
        if (world ? s.in_edited_world(d->name) : d->name == name) out.push_back(d.get());
    return out;
}
// Whether the kept bake is of the target and its open documents hold what the bake read.
bool bake_current(Session& s, const NavState& st) {
    bool world = false;
    if (st.meshes.empty() || st.document != target_name(s, world) || st.world != world) return false;
    for (const OpenDocument* d : target_documents(s)) {
        const auto it = st.contents.find(d->name);
        if (it != st.contents.end() ? it->second != content_hash(*d->doc) : d->revision != 0) return false;
    }
    return true;
}
// The document that holds NavSettings: the world document of the edited world, else the active scene (manual 47, "Settings and profiles").
const scene::Document* settings_document(Session& s) {
    bool world = false;
    const std::string name = target_name(s, world);
    const OpenDocument* d = s.document(name);
    return d != nullptr ? d->doc.get() : nullptr;
}
bool read_settings(const scene::Document* doc, nav::NavSettings& out, bool& present, std::string& error) {
    out = nav::NavSettings{};
    present = false;
    if (doc == nullptr) return true;
    const auto it = doc->singletons().find("NavSettings");
    if (it == doc->singletons().end()) return true;
    present = true;
    return read_as("NavSettings", it->second, out, error);
}
// Settings edits go to the world document only: a chunk of the edited world holding them is a validator issue.
bool settings_editable(Session& s, std::string& error) {
    OpenDocument* d = s.active();
    if (d == nullptr) { error = "no active scene"; return false; }
    if (s.world_editing() != nullptr && s.in_edited_world(d->name) && d->name != s.world_editing()->world) {
        error = "NavSettings live on the world document only: activate '" + s.world_editing()->world + "' (scene.activate) to edit them";
        return false;
    }
    return true;
}
double world_cell(Session& s) {
    bool world = false;
    (void)target_name(s, world);
    const StreamedWorld* w = world ? scene_view(s).streamed() : nullptr;
    return w != nullptr ? w->index.grid().cell : 0.0;
}

// ---- the bake ----------------------------------------------------------------------------------------------------------------------

void count(const nav::TileSet& set, std::uint64_t& tiles, std::uint64_t& polygons) {
    tiles = polygons = 0;
    for (const nav::TileSetProfile& p : set.profiles)
        for (const nav::BakedTile& t : p.tiles) { ++tiles; polygons += t.polygons; }
}

// the tiles that could not be baked, as `jage nav bake --json` lists them
Array gaps_of(const std::vector<nav::MissingTile>& missing) {
    Array out;
    for (const nav::MissingTile& m : missing)
        out.emplace_back(Value(Object{{"x", Value(static_cast<std::int64_t>(m.tile.x))}, {"z", Value(static_cast<std::int64_t>(m.tile.z))}, {"profile", whole(m.profile)}, {"reason", Value(m.reason)}}));
    return out;
}

bool bake_scene(Session& s, nav::TileSet& set, std::vector<nav::MissingTile>& missing, std::string& error) {
    nav::link_navigation_components();
    DocumentWorld w;
    if (!w.build(s, error)) return false;
    scene::TransformSystem transforms;
    (void)transforms.update(w.world);
    physics::sync(w.world);
    return nav::bake_world_tiles(w.world, set, missing, error);
}

// `jage nav bake`'s path: each unit's tiles through the section baker, from the saved documents, merged into one tile set.
bool bake_streamed(const scene::Project& project, const std::string& world, const std::string& only, nav::TileSet& out, Array& units, std::uint64_t& bytes, std::vector<nav::MissingTile>& missing, std::string& error) {
    nav::link_navigation_assets();
    streaming::BuildResult built;
    if (!streaming::build_world_index(project, world, streaming::BuildOptions{}, built, error)) { error = world + " is not a world of the project: " + error; return false; }
    streaming::WorldIndex index;
    if (!streaming::WorldIndex::parse(built.bytes, index, error)) return false;
    const streaming::BakeWorld bake(project, world, index, built);
    bool present = false, any = false;
    out = nav::TileSet{};
    for (std::uint32_t k = 0; k < index.chunk_count(); ++k) {
        if (!index.unit_present(k) || (!only.empty() && index.unit_name(k) != only)) continue;
        const std::int64_t t0 = platform::monotonic_ns();
        nav::TileSet set;
        std::vector<nav::MissingTile> gaps;
        if (!nav::bake_unit_tiles(bake, k, set, present, gaps, error)) { error = "chunk " + index.unit_name(k) + ": " + error; return false; }
        if (!present) { error = "world " + world + " has no NavSettings singleton: it bakes no navigation"; return false; }
        any = true;
        std::uint64_t tiles = 0, polygons = 0;
        count(set, tiles, polygons);
        const std::uint64_t written = nav::write_tile_set(set).size();
        bytes += written;
        units.emplace_back(Value(Object{{"chunk", Value(index.unit_name(k))}, {"tiles", whole(tiles)}, {"polygons", whole(polygons)}, {"bytes", whole(written)},
                                        {"seconds", Value(static_cast<double>(platform::monotonic_ns() - t0) / 1e9)}, {"missing", Value(gaps_of(gaps))}}));
        missing.insert(missing.end(), gaps.begin(), gaps.end());
        out.settings_hash = set.settings_hash;
        for (std::size_t p = 0; p < set.profiles.size(); ++p) {
            if (out.profiles.size() <= p) out.profiles.push_back(nav::TileSetProfile{set.profiles[p].profile, {}});
            for (nav::BakedTile& t : set.profiles[p].tiles) out.profiles[p].tiles.push_back(std::move(t));
        }
    }
    if (!any) { error = only.empty() ? "world " + world + " has no chunk to bake" : "world " + world + " has no chunk " + only; return false; }
    for (nav::TileSetProfile& p : out.profiles)
        std::sort(p.tiles.begin(), p.tiles.end(), [](const nav::BakedTile& a, const nav::BakedTile& b) { return std::tie(a.z, a.x, a.layer) < std::tie(b.z, b.x, b.layer); });
    return true;
}

bool install(NavState& st, nav::TileSet set, std::string& error) {
    std::vector<std::unique_ptr<nav::Mesh>> meshes;
    std::vector<nav::MeshOutline> outlines;
    const nav::NavSettings settings = nav::settings_of(set);
    for (std::uint32_t p = 0; p < set.profiles.size(); ++p) {
        std::unique_ptr<nav::Mesh> m = nav::Mesh::create(settings, p, std::max<std::uint32_t>(1, static_cast<std::uint32_t>(set.profiles[p].tiles.size())), error);
        if (m == nullptr) return false;
        for (const nav::BakedTile& t : set.profiles[p].tiles)
            if (!m->add_tile_copy(t.mesh_data, error)) return false;
        outlines.emplace_back();
        m->outline(outlines.back());
        meshes.push_back(std::move(m));
    }
    st.set = std::move(set);
    st.meshes = std::move(meshes);
    st.outlines = std::move(outlines);
    st.show = st.show || !st.chosen;
    st.links_for = ~0ull;
    return true;
}

// One bake, of a scene or of a world's saved documents.
struct Made {
    std::string name, only, error;
    bool world = false, ok = false;
    std::int64_t start = platform::monotonic_ns();
    nav::TileSet set;
    Array units, unsaved;
    std::uint64_t bytes = 0;
    std::vector<nav::MissingTile> missing;
    std::map<std::string, std::uint64_t> contents;  // as they were when it began
};

bool begin_bake(Session& s, const std::string& only, Made& out) {
    out.name = target_name(s, out.world);
    out.only = only;
    if (out.name.empty()) { out.error = "no active scene"; return false; }
    for (const OpenDocument* d : target_documents(s)) out.contents[d->name] = out.world && d->dirty ? 0 : content_hash(*d->doc);
    if (out.world)
        for (const std::unique_ptr<OpenDocument>& d : s.documents())
            if (s.in_edited_world(d->name) && d->dirty) out.unsaved.emplace_back(Value(d->name));
    return true;
}

// Takes a bake into the kept state: the answer nav.bake gives.
bool keep_bake(Session& s, NavState& st, Made& made, Value& answer, std::string& error) {
    if (!made.ok) { error = made.error; return false; }
    for (const nav::MissingTile& m : made.missing) s.log(core::Severity::Error, "navigation", "nav.bake leaves a tile out: " + m.reason);
    std::uint64_t tiles = 0, polygons = 0;
    count(made.set, tiles, polygons);
    if (!made.world) made.bytes = nav::write_tile_set(made.set).size();
    const std::size_t profiles = made.set.profiles.size();
    if (!install(st, std::move(made.set), error)) return false;
    st.document = made.name;
    st.world = made.world;
    st.contents = std::move(made.contents);
    if (st.profile >= profiles) st.profile = 0;
    if (!made.unsaved.empty()) s.log(core::Severity::Warning, "navigation", "nav.bake read the saved documents of " + made.name + ": " + std::to_string(made.unsaved.size()) + " open documents have unsaved edits (world.save)");
    answer = Value(Object{{made.world ? "world" : "scene", Value(made.name)}, {"profiles", whole(profiles)}, {"tiles", whole(tiles)}, {"polygons", whole(polygons)}, {"bytes", whole(made.bytes)},
                          {"seconds", Value(static_cast<double>(platform::monotonic_ns() - made.start) / 1e9)}, {"missing", whole(made.missing.size())}, {"units", Value(std::move(made.units))}, {"unsaved", Value(std::move(made.unsaved))}});
    return true;
}

bool bake_into(Session& s, NavState& st, const std::string& only, Value& answer, std::string& error) {
    Made made;
    if (!begin_bake(s, only, made)) { error = made.error; return false; }
    if (made.world && !s.settle_project_files(error)) return false;  // it reads the saved documents
    made.ok = made.world ? bake_streamed(*s.project(), made.name, only, made.set, made.units, made.bytes, made.missing, made.error) : bake_scene(s, made.set, made.missing, made.error);
    return keep_bake(s, st, made, answer, error);
}

// The kept bake of the target, baked first when there is none: false naming why there is no mesh.
bool ensure_bake(Session& s, NavState& st, std::string& mesh, std::string& error) {
    bool world = false;
    const std::string name = target_name(s, world);
    if (!st.meshes.empty() && st.document == name && st.world == world) { mesh = std::exchange(st.fresh, false) ? "baked" : "kept"; return true; }
    Value ignored;
    if (!bake_into(s, st, "", ignored, error)) { error = "no navigation mesh: " + error; return false; }
    mesh = "baked";
    return true;
}

// A world's bake reads every saved document of it: in a window on a job, after the save that runs. `then` has the mesh, or the reason there is none.
CommandResult bake_world_first(Session& s, const CommandArgs& a, const std::string& only, std::function<CommandResult(Session&, Made&)> then) {
    nav::link_navigation_assets();
    return saved_first(s, a.command, a, SaveRequest{}, false, [a, only, then = std::move(then)](Session& to) {
        const auto made = std::make_shared<Made>();
        if (!begin_bake(to, only, *made)) return CommandResult::fail(made->error);
        if (!made->world) return CommandResult::fail("the world was closed");
        return answer_beside(to, a, "Bake the navigation of " + made->name, [made, root = to.project()->resolved_root()] {
            const schema::ReadScope scope("editor");
            scene::Project own;
            made->ok = own.open(root, made->error) && bake_streamed(own, made->name, made->only, made->set, made->units, made->bytes, made->missing, made->error);
            return CommandResult::success();
        }, [made, then](Session& in, CommandResult) { return then(in, *made); });
    });
}

// A window without a mesh for its world bakes one, then `query` runs again. Nothing where the query goes on at once.
std::optional<CommandResult> mesh_first(Session& s, const CommandArgs& a, CommandResult (*query)(Session&, const CommandArgs&)) {
    const NavState& st = state(s);
    bool world = false;
    const std::string name = target_name(s, world);
    if (!world || !s.saves_beside() || (!st.meshes.empty() && st.document == name && st.world)) return std::nullopt;
    return bake_world_first(s, a, "", [a, query](Session& to, Made& made) {
        Value ignored;
        std::string error;
        if (!keep_bake(to, state(to), made, ignored, error)) return CommandResult::fail("no navigation mesh: " + error);
        state(to).fresh = true;
        return query(to, a);
    });
}

// The link tables from the target's NavLink entities and the area costs from its settings, again when its documents changed.
void prepare(Session& s, NavState& st) {
    if (st.links_for == s.version()) return;
    st.links_for = s.version();
    st.links.clear();
    std::vector<nav::LinkDesc> descs;
    for (const OpenDocument* d : target_documents(s)) {
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity* e = d->doc->find(id);
            const Value* v = e != nullptr ? component(*e, "NavLink") : nullptr;
            nav::NavLink l;
            std::string error;
            if (v == nullptr || !read_as("NavLink", *v, l, error) || !l.enabled) continue;
            const scene::Mat4 m = prefab_world_matrix(s, *d->doc, id);
            nav::LinkDesc desc;
            desc.start = apply(m, l.start);
            desc.end = apply(m, l.end);
            desc.width = l.width;
            desc.cost = l.cost;
            desc.area = static_cast<std::uint8_t>(std::clamp<std::uint32_t>(l.area, 1, 63));
            desc.kind = l.kind;
            desc.traverse = l.traverse;
            desc.bidirectional = l.bidirectional;
            desc.stable = e->stable;
            st.links.push_back(NavState::LinkRef{d->name, id});
            desc.entity = st.links.size();
            descs.push_back(desc);
        }
    }
    nav::NavSettings settings;
    bool present = false;
    std::string error;
    const bool costs = read_settings(settings_document(s), settings, present, error);
    for (std::unique_ptr<nav::Mesh>& m : st.meshes) {
        if (costs) m->set_costs(settings);
        m->set_links(descs);
    }
}

// The query of a command's params: profile, extents, allowed areas, node budget.
bool query_arg(const NavState& st, const CommandArgs& a, nav::NavQuery& q, std::string& error) {
    std::uint64_t profile = 0, nodes = 0;
    if (!a.whole("profile", 0, 0, st.meshes.empty() ? 0 : st.meshes.size() - 1, profile, error) || !a.whole("max_nodes", 0, 0, nav::kMaxSearchNodes, nodes, error)) return false;
    q.profile = static_cast<std::uint32_t>(profile);
    q.max_nodes = static_cast<std::uint32_t>(nodes);
    if (a.get("extents") != nullptr && !vector_arg(a.get("extents"), q.extents)) { error = "extents: [x, y, z] half extents in metres"; return false; }
    if (const Value* areas = a.get("areas"); areas != nullptr && !areas->is_null()) {
        if (areas->type() != Type::Array) { error = "areas: an array of the area numbers a query may walk, 1 to 63"; return false; }
        for (const Value& v : areas->as_array()) {
            if (!v.is_number() || v.as_double() < 1 || v.as_double() > 63) { error = "areas: area numbers 1 to 63"; return false; }
            q.areas |= std::uint64_t{1} << static_cast<std::uint32_t>(v.as_int());
        }
    }
    return true;
}

// An end must lie within the profile's snap box of a polygon of the kept mesh (manual 47, "Links").
bool end_on_mesh(const NavState& st, std::uint32_t profile, Vec3 world, const char* which, nav::NavHit& hit, std::string& error) {
    const nav::Mesh& m = *st.meshes[profile];
    nav::NavQuery q;
    q.profile = profile;
    if (m.sample(world, q, hit)) return true;
    const Vec3 snap = m.profile().snap;
    char buf[256];
    std::snprintf(buf, sizeof buf, "%s: no polygon of profile %u within its snap box (%g, %g, %g) of (%g, %g, %g): put the end on the navigation mesh or bake again (nav.bake)", which, profile,
                  static_cast<double>(snap.x), static_cast<double>(snap.y), static_cast<double>(snap.z), static_cast<double>(world.x), static_cast<double>(world.y), static_cast<double>(world.z));
    error = buf;
    return false;
}

const char* status_name(nav::NavStatus s) {
    switch (s) {
        case nav::NavStatus::Pending: return "pending";
        case nav::NavStatus::Complete: return "complete";
        case nav::NavStatus::NoPath: return "no-path";
        case nav::NavStatus::NoMesh: return "no-mesh";
    }
    return "?";
}
const char* kind_name(nav::NavLinkKind k) {
    switch (k) {
        case nav::NavLinkKind::Jump: return "jump";
        case nav::NavLinkKind::Ladder: return "ladder";
        case nav::NavLinkKind::Teleport: return "teleport";
        case nav::NavLinkKind::Custom: return "custom";
    }
    return "?";
}

// A new entity a command makes: its local id and stable id from `entity` and `stable` when given, so a replay makes the same document.
struct Created { scene::LocalId id; std::uint64_t stable = 0; };
bool create_entity(Session& s, const CommandArgs& a, std::string_view name, Vec3 position, Created& c, std::vector<scene::Command>& batch, std::string& error) {
    const scene::Document& d = *s.active()->doc;
    c.id = a.str("entity").empty() ? d.next_id() : scene::LocalId::parse(a.str("entity"));
    if (!c.id.valid() || d.find(c.id) != nullptr) { error = "entity: " + a.str("entity") + " is not a free local id"; return false; }
    const std::string stable = a.str("stable");
    const auto [end, issue] = std::from_chars(stable.data(), stable.data() + stable.size(), c.stable, 16);
    if (stable.empty()) c.stable = scene::random_stable_id();
    else if (issue != std::errc{} || end != stable.data() + stable.size() || c.stable == 0) { error = "stable: " + stable + " is no stable id (up to 16 hexadecimal digits, not 0)"; return false; }
    scene::Command create = scene::cmd_create(a.str("name", std::string(name)), scene::LocalId{}, 0xFFFFFFFFu, c.id);
    create.stable = c.stable;
    batch.push_back(create);
    scene::Transform t;
    t.position = position;
    batch.push_back(scene::cmd_set_component(c.id, "Transform", to_value("Transform", t)));
    return true;
}
void record_ids(Session& s, CommandResult& r, const CommandArgs& a, const Created& c) {
    if (!r.ok || !c.id.valid()) return;
    Object o = a.params.type() == Type::Object ? a.params.as_object() : Object{};
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "entity" || kv.first == "stable"; }), o.end());
    o.emplace_back("entity", Value(c.id.str()));
    o.emplace_back("stable", Value(hex16(c.stable)));
    const Value at(s.landed(c.id).id.str());  // a streamed world may have put it into another chunk
    r.value.set("id", at);
    r.value.set("created", at);
    r.resolved = Value(std::move(o));
}
CommandResult commit(Session& s, std::vector<scene::Command> batch, Object answer) {
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(std::move(answer)));
}
// The entity a component command edits: `id` or the primary, with a Transform added when it has none.
const scene::Entity* edited_entity(Session& s, const CommandArgs& a, scene::LocalId& id, std::vector<scene::Command>& batch, std::string& error) {
    id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) { error = "no entity " + id.str() + ": pass id or select one"; return nullptr; }
    if (component(*e, "Transform") == nullptr) batch.push_back(scene::cmd_set_component(id, "Transform", to_value("Transform", scene::Transform{})));
    return e;
}

// ---- settings ----------------------------------------------------------------------------------------------------------------------

constexpr std::string_view kProfileFields[] = {"name", "height", "radius", "climb", "slope", "cell", "cell_height", "tile", "snap", "max_water_depth", "layers", "edge_error"};
constexpr std::string_view kBudgetFields[] = {"paths_per_tick", "max_nodes", "carves_per_tick"};

// Writes the settings JSON after reading and validating it; the answer names the document, the profile count and the settings hash.
CommandResult write_settings(Session& s, Value settings, Object answer) {
    nav::NavSettings parsed;
    std::string error;
    if (!read_as("NavSettings", settings, parsed, error)) return CommandResult::fail(error);
    if (!nav::validate(parsed, world_cell(s), error)) return CommandResult::fail("NavSettings: " + error);
    // a block that is there keeps its text but for what was set; a new one is written whole
    if (!s.active()->doc->singletons().contains("NavSettings")) settings = to_value("NavSettings", parsed);
    const scene::Result r = s.apply(scene::cmd_set_singleton("NavSettings", std::move(settings)));
    if (!r.ok) return CommandResult::fail(r.reason);
    answer.emplace(answer.begin(), "document", Value(s.active()->name));
    answer.emplace_back("profiles", whole(nav::profile_count(parsed)));
    answer.emplace_back("settings_hash", Value(hex16(nav::settings_hash(parsed))));
    return CommandResult::success(Value(std::move(answer)));
}

Value current_settings(Session& s) {
    const auto it = s.active()->doc->singletons().find("NavSettings");
    Value settings = it != s.active()->doc->singletons().end() && it->second.type() == Type::Object ? it->second : Value(Object{});
    if (const schema::Type* const type = schema::find_type("NavSettings"); type != nullptr) schema::migrate_in_place(*type, settings);
    return settings;
}

CommandResult profile_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!settings_editable(s, error)) return CommandResult::fail(error);
    Value settings = current_settings(s);
    Array profiles = settings.find("profiles") != nullptr && settings.find("profiles")->type() == Type::Array ? settings.find("profiles")->as_array() : Array{};
    std::uint64_t index = 0;
    if (!a.whole("profile", 0, 0, nav::kMaxProfiles - 1, index, error)) return CommandResult::fail(error);
    if (a.flag("remove")) {
        if (index >= profiles.size()) return CommandResult::fail("profile: there is no profile " + std::to_string(index) + " to remove");
        profiles.erase(profiles.begin() + static_cast<std::ptrdiff_t>(index));
    } else {
        if (index > profiles.size()) return CommandResult::fail("profile: the next new profile is " + std::to_string(profiles.size()) + ", not " + std::to_string(index));
        Value p = index < profiles.size() ? profiles[static_cast<std::size_t>(index)] : to_value("NavProfile", nav::NavProfile{});
        for (const std::string_view f : kProfileFields)
            if (const Value* v = a.get(f); v != nullptr && !v->is_null()) p.set(f, *v);
        if (index < profiles.size()) profiles[static_cast<std::size_t>(index)] = std::move(p);
        else profiles.push_back(std::move(p));
    }
    settings.set("profiles", Value(std::move(profiles)));
    for (const std::string_view f : kBudgetFields)
        if (const Value* v = a.get(f); v != nullptr && !v->is_null()) settings.set(f, *v);
    return write_settings(s, std::move(settings), Object{{"profile", whole(index)}, {"removed", Value(a.flag("remove"))}});
}

CommandResult area_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!settings_editable(s, error)) return CommandResult::fail(error);
    std::uint64_t id = 0;
    if (a.get("area") == nullptr) return CommandResult::fail("area: the area's number, 1 to 63");
    if (!a.whole("area", 0, 1, 63, id, error)) return CommandResult::fail(error);
    Value settings = current_settings(s);
    Array areas = settings.find("areas") != nullptr && settings.find("areas")->type() == Type::Array ? settings.find("areas")->as_array() : Array{};
    const auto it = std::find_if(areas.begin(), areas.end(), [&](const Value& v) { return v.find("id") != nullptr && v.find("id")->is_number() && v.find("id")->as_double() == static_cast<double>(id); });
    if (a.flag("remove")) {
        if (it == areas.end()) return CommandResult::fail("area: " + std::to_string(id) + " is not listed");
        areas.erase(it);
    } else {
        nav::NavArea fresh;
        fresh.id = static_cast<std::uint32_t>(id);
        Value v = it != areas.end() ? *it : to_value("NavArea", fresh);
        if (const Value* n = a.get("name"); n != nullptr && !n->is_null()) v.set("name", *n);
        if (const Value* c = a.get("cost"); c != nullptr && !c->is_null()) {
            if (c->is_number()) {
                Array all;
                for (std::uint32_t p = 0; p < nav::kMaxProfiles; ++p) all.emplace_back(*c);
                v.set("cost", Value(std::move(all)));
            } else {
                v.set("cost", *c);
            }
        }
        if (it != areas.end()) *it = std::move(v);
        else areas.push_back(std::move(v));
    }
    settings.set("areas", Value(std::move(areas)));
    return write_settings(s, std::move(settings), Object{{"area", whole(id)}, {"removed", Value(a.flag("remove"))}});
}

// ---- components --------------------------------------------------------------------------------------------------------------------

constexpr std::string_view kAgentFields[] = {"profile", "areas", "speed", "acceleration", "angular_speed", "stopping_distance", "repath_distance", "auto_brake", "rotate", "avoidance", "priority", "time_horizon", "drive"};
constexpr std::string_view kObstacleFields[] = {"shape", "center", "size", "move_threshold"};
constexpr std::string_view kLinkFields[] = {"width", "cost", "bidirectional", "area", "kind", "enabled", "traverse"};
constexpr std::string_view kModifierFields[] = {"area", "ignore", "water"};
constexpr std::string_view kVolumeFields[] = {"shape", "size", "points", "height", "area"};

CommandResult agent_add(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    scene::LocalId id;
    std::string error;
    const scene::Entity* e = edited_entity(s, a, id, batch, error);
    if (e == nullptr) return CommandResult::fail(error);
    nav::NavAgent agent;
    if (!merged(e, "NavAgent", a, kAgentFields, Value(), agent, error)) return CommandResult::fail(error);
    nav::NavSettings settings;
    bool present = false;
    if (read_settings(settings_document(s), settings, present, error) && agent.profile >= nav::profile_count(settings))
        return CommandResult::fail("profile: the settings have " + std::to_string(nav::profile_count(settings)) + " profiles, no profile " + std::to_string(agent.profile));
    const Value written = to_value("NavAgent", agent);
    batch.push_back(scene::cmd_set_component(id, "NavAgent", written));
    return commit(s, std::move(batch), Object{{"id", Value(id.str())}, {"agent", written}});
}

// An obstacle fitted to the entity's collider: a box stays a box, a sphere, capsule or cylinder becomes an upright cylinder of its size.
Value fitted_obstacle(const scene::Entity& e, bool& fitted) {
    const Value* c = component(e, "Collider");
    fitted = c != nullptr;
    if (c == nullptr) return Value(Object{});
    const Value* sh = c->find("shape");
    const std::string shape = sh != nullptr && sh->type() == Type::String ? sh->as_string() : "Box";
    Vec3 size{1, 1, 1}, center{};
    (void)vector_arg(c->find("size"), size);
    (void)vector_arg(c->find("center"), center);
    const bool round = shape == "Sphere" || shape == "Cylinder" || shape == "Capsule";
    const Vec3 fit = shape == "Sphere" ? Vec3{size.x, size.x, size.x} : round ? Vec3{size.x, size.y, size.x} : size;
    return Value(Object{{"shape", Value(round ? "Cylinder" : "Box")}, {"center", vec(center)}, {"size", vec(fit)}});
}

CommandResult obstacle_add(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    scene::LocalId id;
    std::string error;
    const scene::Entity* e = edited_entity(s, a, id, batch, error);
    if (e == nullptr) return CommandResult::fail(error);
    bool fitted = false;
    const bool has = component(*e, "NavObstacle") != nullptr;
    Value base = has ? Value() : fitted_obstacle(*e, fitted);
    nav::NavObstacle obstacle;
    if (!merged(e, "NavObstacle", a, kObstacleFields, std::move(base), obstacle, error)) return CommandResult::fail(error);
    const Value written = to_value("NavObstacle", obstacle);
    batch.push_back(scene::cmd_set_component(id, "NavObstacle", written));
    return commit(s, std::move(batch), Object{{"id", Value(id.str())}, {"obstacle", written}, {"fitted", Value(fitted)}});
}

CommandResult modifier_add(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    scene::LocalId id;
    std::string error;
    const scene::Entity* e = edited_entity(s, a, id, batch, error);
    if (e == nullptr) return CommandResult::fail(error);
    nav::NavModifier modifier;
    if (!merged(e, "NavModifier", a, kModifierFields, Value(), modifier, error)) return CommandResult::fail(error);
    const Value written = to_value("NavModifier", modifier);
    batch.push_back(scene::cmd_set_component(id, "NavModifier", written));
    return commit(s, std::move(batch), Object{{"id", Value(id.str())}, {"modifier", written}, {"collider", Value(component(*e, "Collider") != nullptr)}});
}

CommandResult volume_add(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    std::string error;
    Created created;
    scene::LocalId id;
    const scene::Entity* e = nullptr;
    if (a.str("id").empty() && a.get("position") != nullptr) {
        Vec3 at{};
        if (!vector_arg(a.get("position"), at)) return CommandResult::fail("position: [x, y, z]");
        if (!create_entity(s, a, "NavModifierVolume", at, created, batch, error)) return CommandResult::fail(error);
        id = created.id;
    } else if ((e = edited_entity(s, a, id, batch, error)) == nullptr) {
        return CommandResult::fail(error);
    }
    nav::NavModifierVolume volume;
    if (!merged(e, "NavModifierVolume", a, kVolumeFields, Value(), volume, error)) return CommandResult::fail(error);
    if (volume.shape == nav::NavVolumeShape::Prism && volume.points.size() < 3) return CommandResult::fail("points: a prism needs three to eight points [x, z] of a convex footprint");
    const Value written = to_value("NavModifierVolume", volume);
    batch.push_back(scene::cmd_set_component(id, "NavModifierVolume", written));
    CommandResult r = commit(s, std::move(batch), Object{{"id", Value(id.str())}, {"volume", written}});
    record_ids(s, r, a, created);
    return r;
}

// ---- links -------------------------------------------------------------------------------------------------------------------------

// Checks the ends a call places against the kept mesh and writes the link; the answer holds both ends in world space and their polygons.
CommandResult write_link(Session& s, const CommandArgs& a, scene::LocalId id, const scene::Mat4& m, const nav::NavLink& link, bool check_start, bool check_end, std::vector<scene::Command> batch,
                         const Created& created, CommandResult (*again)(Session&, const CommandArgs&)) {
    if (std::optional<CommandResult> r = mesh_first(s, a, again)) return std::move(*r);
    NavState& st = state(s);
    std::string mesh, error;
    if (!ensure_bake(s, st, mesh, error)) return CommandResult::fail(error);
    std::uint64_t profile = 0;
    if (!a.whole("profile", 0, 0, st.meshes.size() - 1, profile, error)) return CommandResult::fail(error);
    const Vec3 start = apply(m, link.start), end = apply(m, link.end);
    nav::NavHit a_hit, b_hit;
    const bool a_ok = end_on_mesh(st, static_cast<std::uint32_t>(profile), start, "start", a_hit, error);
    if (check_start && !a_ok) return CommandResult::fail(error);
    const bool b_ok = end_on_mesh(st, static_cast<std::uint32_t>(profile), end, "end", b_hit, error);
    if (check_end && !b_ok) return CommandResult::fail(error);
    const Value written = to_value("NavLink", link);
    batch.push_back(scene::cmd_set_component(id, "NavLink", written));
    CommandResult r = commit(s, std::move(batch), Object{{"id", Value(id.str())}, {"link", written}, {"start", vec(start)}, {"end", vec(end)},
                                                         {"start_polygon", a_ok ? Value(hex16(a_hit.polygon.value)) : Value()}, {"end_polygon", b_ok ? Value(hex16(b_hit.polygon.value)) : Value()}, {"mesh", Value(mesh)}});
    record_ids(s, r, a, created);
    return r;
}

CommandResult link_add(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    std::string error;
    Created created;
    scene::LocalId id;
    const scene::Entity* e = nullptr;
    scene::Mat4 m;
    if (a.str("id").empty()) {
        Vec3 at{};
        if (a.get("position") != nullptr && !vector_arg(a.get("position"), at)) return CommandResult::fail("position: [x, y, z]");
        if (!create_entity(s, a, "NavLink", at, created, batch, error)) return CommandResult::fail(error);
        id = created.id;
        m = scene::Mat4::translation(at.x, at.y, at.z);
    } else {
        if ((e = edited_entity(s, a, id, batch, error)) == nullptr) return CommandResult::fail(error);
        m = prefab_world_matrix(s, *s.active()->doc, id);
    }
    nav::NavLink link;
    constexpr std::string_view kEnds[] = {"start", "end"};
    for (const std::string_view k : kEnds)
        if (a.get(k) != nullptr) { Vec3 v; if (!vector_arg(a.get(k), v)) return CommandResult::fail(std::string(k) + ": [x, y, z] in the entity's space"); }
    std::vector<std::string_view> fields(std::begin(kLinkFields), std::end(kLinkFields));
    fields.insert(fields.end(), std::begin(kEnds), std::end(kEnds));
    if (!merged(e, "NavLink", a, fields, Value(), link, error)) return CommandResult::fail(error);
    return write_link(s, a, id, m, link, true, true, std::move(batch), created, &link_add);
}

CommandResult link_set(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    std::string error;
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr || component(*e, "NavLink") == nullptr) return CommandResult::fail("no NavLink entity " + id.str() + ": pass id or select one");
    const std::string space = a.str("space", "entity");
    if (space != "entity" && space != "world") return CommandResult::fail("space: entity or world, not '" + space + "'");
    const scene::Mat4 m = prefab_world_matrix(s, *s.active()->doc, id);
    nav::NavLink link;
    if (!merged(e, "NavLink", a, kLinkFields, Value(), link, error)) return CommandResult::fail(error);
    bool moved[2] = {false, false};
    Vec3* ends[2] = {&link.start, &link.end};
    const char* names[2] = {"start", "end"};
    for (int k = 0; k < 2; ++k) {
        if (a.get(names[k]) == nullptr) continue;
        Vec3 v;
        if (!vector_arg(a.get(names[k]), v)) return CommandResult::fail(std::string(names[k]) + ": [x, y, z]");
        *ends[k] = space == "world" ? m.inverse().transform_point(v) : v;
        moved[k] = true;
    }
    return write_link(s, a, id, m, link, moved[0], moved[1], std::move(batch), Created{}, &link_set);
}

// ---- queries -----------------------------------------------------------------------------------------------------------------------

CommandResult bake_cmd(Session& s, const CommandArgs& a) {
    const auto kept = [](Session& to, Made& made) {
        Value answer;
        std::string error;
        if (!keep_bake(to, state(to), made, answer, error)) return CommandResult::fail(error);
        state(to).show = true;
        return CommandResult::success(std::move(answer));
    };
    if (bool world = false; !target_name(s, world).empty() && world && s.saves_beside()) return bake_world_first(s, a, a.str("chunk"), kept);
    NavState& st = state(s);
    Value answer;
    std::string error;
    if (!bake_into(s, st, a.str("chunk"), answer, error)) return CommandResult::fail(error);
    st.show = true;
    return CommandResult::success(std::move(answer));
}

CommandResult path_cmd(Session& s, const CommandArgs& a) {
    Vec3 from, to;
    if (!vector_arg(a.get("from"), from) || !vector_arg(a.get("to"), to)) return CommandResult::fail("from and to: [x, y, z]");
    if (std::optional<CommandResult> r = mesh_first(s, a, &path_cmd)) return std::move(*r);
    NavState& st = state(s);
    std::string mesh, error;
    if (!ensure_bake(s, st, mesh, error)) return CommandResult::fail(error);
    nav::NavQuery q;
    if (!query_arg(st, a, q, error)) return CommandResult::fail(error);
    prepare(s, st);
    std::vector<Vec3> corners(nav::kMaxPathCorners);
    std::vector<nav::NavPathLink> taken(64);
    const nav::PathResult r = st.meshes[q.profile]->find_path(from, to, q, corners, {}, taken);
    double length = 0;
    Array list;
    for (std::uint32_t i = 0; i < r.corners && i < corners.size(); ++i) {
        list.emplace_back(vec(corners[i]));
        if (i > 0) {
            const double dx = static_cast<double>(corners[i].x - corners[i - 1].x), dy = static_cast<double>(corners[i].y - corners[i - 1].y), dz = static_cast<double>(corners[i].z - corners[i - 1].z);
            length += std::sqrt(dx * dx + dy * dy + dz * dz);
        }
    }
    Array links;
    for (std::uint32_t i = 0; i < r.links && i < taken.size(); ++i) {
        const std::uint64_t k = taken[i].link.id;
        Object o{{"kind", Value(kind_name(taken[i].kind))}, {"corner", whole(taken[i].corner)}, {"start", vec(taken[i].start)}, {"end", vec(taken[i].end)}};
        if (k >= 1 && k <= st.links.size()) {
            o.emplace(o.begin(), "document", Value(st.links[static_cast<std::size_t>(k - 1)].document));
            o.emplace(o.begin(), "link", Value(st.links[static_cast<std::size_t>(k - 1)].id.str()));
        }
        links.emplace_back(Value(std::move(o)));
    }
    return CommandResult::success(Value(Object{{"status", Value(status_name(r.status))}, {"partial", Value(r.partial)}, {"truncated", Value(r.truncated)}, {"polygons", whole(r.polygons)},
                                               {"length", Value(length)}, {"corners", Value(std::move(list))}, {"links", Value(std::move(links))}, {"mesh", Value(mesh)}}));
}

CommandResult sample_cmd(Session& s, const CommandArgs& a) {
    Vec3 point;
    if (!vector_arg(a.get("point"), point)) return CommandResult::fail("point: [x, y, z]");
    if (std::optional<CommandResult> r = mesh_first(s, a, &sample_cmd)) return std::move(*r);
    NavState& st = state(s);
    std::string mesh, error;
    if (!ensure_bake(s, st, mesh, error)) return CommandResult::fail(error);
    nav::NavQuery q;
    if (!query_arg(st, a, q, error)) return CommandResult::fail(error);
    nav::NavHit hit;
    if (!st.meshes[q.profile]->sample(point, q, hit)) return CommandResult::success(Value(Object{{"hit", Value(false)}, {"mesh", Value(mesh)}}));
    return CommandResult::success(Value(Object{{"hit", Value(true)}, {"point", vec(hit.point)}, {"polygon", Value(hex16(hit.polygon.value))}, {"tile", Value(Array{Value(static_cast<std::int64_t>(hit.polygon.x())), Value(static_cast<std::int64_t>(hit.polygon.z())), whole(hit.polygon.layer())})},
                                               {"mesh", Value(mesh)}}));
}

CommandResult raycast_cmd(Session& s, const CommandArgs& a) {
    Vec3 from, to;
    if (!vector_arg(a.get("from"), from) || !vector_arg(a.get("to"), to)) return CommandResult::fail("from and to: [x, y, z]");
    if (std::optional<CommandResult> r = mesh_first(s, a, &raycast_cmd)) return std::move(*r);
    NavState& st = state(s);
    std::string mesh, error;
    if (!ensure_bake(s, st, mesh, error)) return CommandResult::fail(error);
    nav::NavQuery q;
    if (!query_arg(st, a, q, error)) return CommandResult::fail(error);
    nav::RayResult r;
    if (!st.meshes[q.profile]->raycast(from, to, q, r)) return CommandResult::fail("no polygon under the ray's start within the profile's snap box");
    return CommandResult::success(Value(Object{{"hit", Value(r.hit)}, {"t", Value(static_cast<double>(r.t))}, {"point", vec(r.point)}, {"normal", vec(r.normal)}, {"polygon", Value(hex16(r.polygon.value))}, {"mesh", Value(mesh)}}));
}

CommandResult view_cmd(Session& s, const CommandArgs& a) {
    NavState& st = state(s);
    std::string error;
    if (!asked_state(a, "show", st.show, st.show, error)) return CommandResult::fail(error);
    st.chosen = st.chosen || a.get("show") != nullptr || a.flag("toggle");
    if (a.get("profile") != nullptr) {
        std::uint64_t p = 0;
        if (!a.whole("profile", 0, 0, nav::kMaxProfiles - 1, p, error)) return CommandResult::fail(error);
        st.profile = static_cast<std::uint32_t>(p);
    }
    if (!a.params.as_object().empty()) s.camera_moved();
    Object o{{"show", Value(st.show)}, {"profile", whole(st.profile)}};
    const scene::Document* doc = s.playing() ? s.play_document() : s.active() != nullptr ? s.active()->doc.get() : nullptr;
    if (const NavOverlay* drawn = doc != nullptr ? navigation_overlay(s, *doc) : nullptr; drawn != nullptr) {
        const NavOverlay& overlay = *drawn;
        std::uint32_t off = 0;
        for (const NavOverlay::Link& l : overlay.links) off += (l.start_ok ? 0u : 1u) + (l.end_ok ? 0u : 1u);
        o.emplace_back("mesh", Value(overlay.mesh));
        o.emplace_back("tiles", whole(overlay.tiles));
        o.emplace_back("polygons", whole(overlay.polygons.size()));
        o.emplace_back("open_edges", whole(overlay.open_lines.size() / 2));
        o.emplace_back("links", whole(overlay.links.size()));
        o.emplace_back("ends_off_mesh", whole(off));
        o.emplace_back("obstacles", whole(overlay.obstacles));
    }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult info_cmd(Session& s, const CommandArgs&) {
    nav::NavSettings settings;
    bool present = false;
    std::string error;
    const scene::Document* sd = settings_document(s);
    if (!read_settings(sd, settings, present, error)) return CommandResult::fail(error);
    Array profiles;
    for (std::uint32_t p = 0; p < nav::profile_count(settings); ++p) profiles.emplace_back(to_value("NavProfile", nav::profile_of(settings, p)));
    Array areas;
    for (const nav::NavArea& ar : settings.areas) areas.emplace_back(to_value("NavArea", ar));
    std::uint64_t agents = 0, obstacles = 0, links = 0, modifiers = 0, volumes = 0;
    for (const OpenDocument* d : target_documents(s))
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity* e = d->doc->find(id);
            agents += component(*e, "NavAgent") != nullptr ? 1u : 0u;
            obstacles += component(*e, "NavObstacle") != nullptr ? 1u : 0u;
            links += component(*e, "NavLink") != nullptr ? 1u : 0u;
            modifiers += component(*e, "NavModifier") != nullptr ? 1u : 0u;
            volumes += component(*e, "NavModifierVolume") != nullptr ? 1u : 0u;
        }
    bool world = false;
    const std::string name = target_name(s, world);
    const NavState& st = state(s);
    Value bake;
    if (!st.meshes.empty()) {
        std::uint64_t tiles = 0, polygons = 0, bytes = 0;
        count(st.set, tiles, polygons);
        for (const nav::TileSetProfile& p : st.set.profiles) for (const nav::BakedTile& t : p.tiles) bytes += t.layer_data.size() + t.mesh_data.size();
        bake = Value(Object{{"document", Value(st.document)}, {"tiles", whole(tiles)}, {"polygons", whole(polygons)}, {"bytes", whole(bytes)},
                            {"current", Value(bake_current(s, st))}});
    }
    return CommandResult::success(Value(Object{{"document", Value(name)}, {"world", Value(world)}, {"settings", Value(present)}, {"settings_hash", Value(hex16(nav::settings_hash(settings)))},
                                               {"profiles", Value(std::move(profiles))}, {"areas", Value(std::move(areas))}, {"paths_per_tick", whole(settings.paths_per_tick)},
                                               {"max_nodes", whole(settings.max_nodes)}, {"carves_per_tick", whole(settings.carves_per_tick)}, {"agents", whole(agents)}, {"obstacles", whole(obstacles)},
                                               {"links", whole(links)}, {"modifiers", whole(modifiers)}, {"volumes", whole(volumes)}, {"bake", std::move(bake)}, {"recast", Value(nav::recast_version())}}));
}

// ---- the view ----------------------------------------------------------------------------------------------------------------------

void footprint(const scene::Mat4& m, const nav::NavObstacle& o, std::vector<Vec3>& lines) {
    const float y = o.center.y - o.size.y * 0.5f;
    std::vector<Vec3> ring;
    if (o.shape == nav::NavObstacleShape::Box) {
        const float hx = o.size.x * 0.5f, hz = o.size.z * 0.5f;
        for (const Vec3 q : {Vec3{-hx, y, -hz}, Vec3{hx, y, -hz}, Vec3{hx, y, hz}, Vec3{-hx, y, hz}}) ring.push_back(apply(m, Vec3{o.center.x + q.x, q.y, o.center.z + q.z}));
    } else {
        constexpr int kSegments = 24;
        const float r = o.size.x * 0.5f;
        for (int i = 0; i < kSegments; ++i) {
            const float t = 6.2831853f * static_cast<float>(i) / static_cast<float>(kSegments);
            ring.push_back(apply(m, Vec3{o.center.x + r * std::cos(t), y, o.center.z + r * std::sin(t)}));
        }
    }
    for (std::size_t i = 0; i < ring.size(); ++i) lines.insert(lines.end(), {ring[i], ring[(i + 1) % ring.size()]});
}

void carved_footprint(const nav::NavObstacle& o, std::vector<Vec3>& lines) {
    const float y = o.carved_center.y - o.carved_half.y;
    const float yaw = o.carved_yaw * 0.017453292f, c = std::cos(yaw), sn = std::sin(yaw);
    std::vector<Vec3> ring;
    if (o.shape == nav::NavObstacleShape::Box) {
        constexpr float kCorners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (const auto& q : kCorners) {
            const float x = q[0] * o.carved_half.x, z = q[1] * o.carved_half.z;
            ring.push_back(Vec3{o.carved_center.x + x * c + z * sn, y, o.carved_center.z - x * sn + z * c});
        }
    } else {
        constexpr int kSegments = 24;
        for (int i = 0; i < kSegments; ++i) {
            const float t = 6.2831853f * static_cast<float>(i) / static_cast<float>(kSegments);
            ring.push_back(Vec3{o.carved_center.x + o.carved_half.x * std::cos(t), y, o.carved_center.z + o.carved_half.x * std::sin(t)});
        }
    }
    for (std::size_t i = 0; i < ring.size(); ++i) lines.insert(lines.end(), {ring[i], ring[(i + 1) % ring.size()]});
}

}  // namespace

bool audit_navigation(const scene::Project& project, const std::string& name, const scene::Document& expanded,
                      navigation::TileSet& set, std::string& error) {
    std::vector<navigation::MissingTile> gaps;
    if (project.document(name)->kind == "world") {
        core::json::Array units;
        std::uint64_t size = 0;
        if (!bake_streamed(project, name, "", set, units, size, gaps, error)) return false;
    } else {
        std::vector<std::uint8_t> bytes;
        bool present = false;
        if (!navigation::bake_scene_tiles(project, expanded, bytes, present, gaps, error)) return false;
        if (!present) { error = "walk lines require NavSettings"; return false; }
        if (!navigation::read_tile_set(bytes, set, error)) return false;
    }
    if (!gaps.empty()) { error = "navigation bake has missing tiles"; return false; }
    return true;
}

namespace {

void draw_mesh(const nav::MeshOutline& outline, NavOverlay& out) {
    out.tiles = static_cast<std::uint32_t>(outline.tiles.size());
    for (const nav::OutlineTile& t : outline.tiles) {
        const Vec3 c[4] = {{t.min.x, t.min.y, t.min.z}, {t.max.x, t.min.y, t.min.z}, {t.max.x, t.min.y, t.max.z}, {t.min.x, t.min.y, t.max.z}};
        for (int i = 0; i < 4; ++i) out.tile_lines.insert(out.tile_lines.end(), {c[i], c[(i + 1) % 4]});
    }
    const std::size_t polygons = std::min(outline.polygons.size(), kMaxOverlayPolygons);
    for (std::size_t i = 0; i < polygons; ++i) {
        const nav::OutlinePolygon& p = outline.polygons[i];
        out.polygons.push_back(NavOverlay::Polygon{p.area, static_cast<std::uint32_t>(out.corners.size()), p.count});
        for (std::uint32_t k = 0; k < p.count; ++k) {
            const Vec3 a = outline.corners[p.first + k], b = outline.corners[p.first + (k + 1) % p.count];
            out.corners.push_back(a);
            switch (outline.edges[p.first + k]) {
                case nav::NavEdge::Open: out.open_lines.insert(out.open_lines.end(), {a, b}); break;
                case nav::NavEdge::Wall: out.wall_lines.insert(out.wall_lines.end(), {a, b}); break;
                case nav::NavEdge::Inner:
                case nav::NavEdge::Joined: out.edge_lines.insert(out.edge_lines.end(), {a, b}); break;
            }
        }
    }
}

}  // namespace

const NavOverlay* navigation_overlay(Session& s, const scene::Document& doc) {
    NavState& st = state(s);
    if (!st.show) return nullptr;
    const nav::Mesh* mesh = nullptr;
    bool world = false, played = false;
    const std::string name = target_name(s, world);
    if (s.playing() && s.world() != nullptr && nav::has_mesh(*s.world())) {
        mesh = nav::mesh(*s.world(), st.profile);
        played = true;
    } else if (st.profile < st.meshes.size() && st.document == name && st.world == world) {
        mesh = st.meshes[st.profile].get();
    }
    const scene::SceneOrigin* origin = played && s.world() != nullptr ? scene::find_scene_origin(*s.world()) : nullptr;
    const scene::GridFrame grid = origin != nullptr ? scene::GridFrame(*s.world()) : scene::GridFrame{};
    const auto to_local = [&](Vec3 p) { return origin != nullptr ? scene::to_local(*s.world(), grid.to_world({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)})) : p; };
    const bool origin_changed = (origin != nullptr) != st.overlay_shifted ||
        (origin != nullptr && (origin->space != st.overlay_space || origin->ecef.x != st.overlay_ecef.x || origin->ecef.y != st.overlay_ecef.y || origin->ecef.z != st.overlay_ecef.z ||
                               origin->frame_ecef.x != st.overlay_frame.x || origin->frame_ecef.y != st.overlay_frame.y || origin->frame_ecef.z != st.overlay_frame.z));
    NavOverlay& out = st.overlay;
    if (const std::uint64_t of = mesh != nullptr ? mesh->revision() : 0; of != st.overlay_of || of == 0 || origin_changed) {
        out = NavOverlay{};
        st.overlay_of = of;
        st.overlay_shifted = origin != nullptr;
        st.overlay_space = origin != nullptr ? origin->space : scene::WorldSpace::Geodetic;
        st.overlay_ecef = origin != nullptr ? origin->ecef : core::Vec3d{};
        st.overlay_frame = origin != nullptr ? origin->frame_ecef : core::Vec3d{};
        if (mesh != nullptr) {
            out.mesh = played ? "play" : "kept";
            nav::MeshOutline outline;
            if (played) mesh->outline(outline);
            draw_mesh(played ? outline : st.outlines[st.profile], out);
            if (origin != nullptr) {
                for (Vec3& p : out.corners) p = to_local(p);
                for (Vec3& p : out.tile_lines) p = to_local(p);
                for (Vec3& p : out.edge_lines) p = to_local(p);
                for (Vec3& p : out.wall_lines) p = to_local(p);
                for (Vec3& p : out.open_lines) p = to_local(p);
            }
        }
    }
    out.links.clear();
    out.obstacle_lines.clear();
    out.obstacles = 0;
    // the entities that draw something, listed once per document revision while editing
    const OpenDocument* d = s.active();
    const bool listed = !s.playing() && d != nullptr && d->doc.get() == &doc;
    if (!listed || st.marked_doc != &doc || st.marked_revision != d->revision || st.marked_of != doc.all().size()) {
        const std::string link = "NavLink", obstacle = "NavObstacle";
        st.marked.clear();
        for (const scene::LocalId id : doc.all())
            if (const scene::Entity* e = doc.find(id); e != nullptr && (e->components.contains(link) || e->components.contains(obstacle))) st.marked.push_back(id);
        st.marked_doc = listed ? &doc : nullptr;
        st.marked_revision = listed ? d->revision : 0;
        st.marked_of = doc.all().size();
    }
    nav::NavQuery q;
    q.profile = st.profile;
    nav::NavHit hit;
    for (const scene::LocalId id : st.marked) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        const scene::Mat4 m = prefab_world_matrix(s, doc, id);
        std::string error;
        if (const Value* v = component(*e, "NavLink")) {
            nav::NavLink l;
            if (read_as("NavLink", *v, l, error)) {
                NavOverlay::Link link{id, apply(m, l.start), apply(m, l.end), false, false, std::find(s.selection().begin(), s.selection().end(), id) != s.selection().end()};
                if (st.dragging && st.drag.id == id && !s.playing()) (st.drag.end ? link.end : link.start) = st.drag_point;
                const auto to_mesh = [&](Vec3 p) {
                    if (origin == nullptr) return p;
                    const core::Vec3d a = grid.from_local(p);
                    return Vec3{static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)};
                };
                link.start_ok = mesh != nullptr && mesh->sample(to_mesh(link.start), q, hit);
                link.end_ok = mesh != nullptr && mesh->sample(to_mesh(link.end), q, hit);
                out.links.push_back(link);
            }
        }
        if (const Value* v = component(*e, "NavObstacle")) {
            nav::NavObstacle o;
            if (!read_as("NavObstacle", *v, o, error)) continue;
            const ecs::Entity pe = s.playing() && s.world() != nullptr ? s.play_entity(id) : ecs::kNullEntity;
            const nav::NavObstacle* row = pe.valid() ? s.world()->get_read<nav::NavObstacle>(pe) : nullptr;
            if (row != nullptr && row->carved) {
                const std::size_t before = out.obstacle_lines.size();
                carved_footprint(*row, out.obstacle_lines);
                if (origin != nullptr) for (std::size_t i = before; i < out.obstacle_lines.size(); ++i) out.obstacle_lines[i] = to_local(out.obstacle_lines[i]);
            } else {
                footprint(m, o, out.obstacle_lines);
            }
            ++out.obstacles;
        }
    }
    return &out;
}

bool pick_link_handle(Session& s, float width, float height, float x, float y, LinkHandle& out, float tolerance) {
    const NavState& st = state(s);
    const OpenDocument* d = s.active();
    if (!st.show || s.playing() || d == nullptr) return false;
    float best = tolerance * tolerance;
    bool found = false;
    for (const scene::LocalId id : s.selection()) {
        const scene::Entity* e = d->doc->find(id);
        const Value* v = e != nullptr ? component(*e, "NavLink") : nullptr;
        nav::NavLink l;
        std::string error;
        if (v == nullptr || !read_as("NavLink", *v, l, error)) continue;
        const scene::Mat4 m = prefab_world_matrix(s, *d->doc, id);
        for (const bool end : {false, true}) {
            const Vec3 w = apply(m, end ? l.end : l.start);
            const float p[3] = {w.x, w.y, w.z};
            float sx = 0, sy = 0, depth = 0;
            if (!world_to_view(s.camera, width, height, p, sx, sy, depth)) continue;
            const float dd = (sx - x) * (sx - x) + (sy - y) * (sy - y);
            if (dd <= best) { best = dd; out = LinkHandle{id, end, w}; found = true; }
        }
    }
    return found;
}

void drag_link_handle(Session& s, const LinkHandle& handle, float width, float height, float x, float y) {
    NavState& st = state(s);
    float o[3], dir[3];
    view_ray(s.camera, width, height, x, y, o, dir);
    if (!st.dragging || st.drag.id != handle.id || st.drag.end != handle.end) st.drag_point = handle.world;
    st.dragging = true;
    st.drag = handle;
    if (std::fabs(dir[1]) < 1e-6f) return;
    const float t = (handle.world.y - o[1]) / dir[1];
    if (t <= 0) return;
    st.drag_point = Vec3{o[0] + dir[0] * t, handle.world.y, o[2] + dir[2] * t};
}

CommandResult end_link_drag(Session& s) {
    NavState& st = state(s);
    if (!st.dragging) return CommandResult::fail("no link handle is dragged");
    st.dragging = false;
    const Value at(Array{Value(static_cast<double>(st.drag_point.x)), Value(static_cast<double>(st.drag_point.y)), Value(static_cast<double>(st.drag_point.z))});
    return s.run("nav.link.set", Value(Object{{"id", Value(st.drag.id.str())}, {st.drag.end ? "end" : "start", at}, {"space", Value("world")}}));
}

void link_navigation_editor_commands() noexcept { nav::link_navigation_components(); nav::link_navigation_assets(); }

namespace {
constexpr CommandParam kBake[] = {{"chunk", "string", "a streamed world's one unit to bake (default: every unit)", false}};
constexpr CommandParam kProfile[] = {{"profile", "number", "the profile, 0 to 7 (default 0); the next number adds one", false}, {"remove", "bool", "removes the profile", false},
                                     {"name", "string", "the profile's name", false}, {"height", "number", "metres an agent needs above the ground", false},
                                     {"radius", "number", "metres of agent radius", false}, {"climb", "number", "metres of step it walks up", false}, {"slope", "number", "degrees of the steepest walkable ground", false},
                                     {"cell", "number", "metres of voxel edge", false}, {"cell_height", "number", "metres of voxel height", false}, {"tile", "number", "metres of tile edge; divides a world's cell size", false},
                                     {"snap", "array", "[x, y, z] half extents of the nearest-polygon box", false}, {"max_water_depth", "number", "metres of the swim rule; 0 off", false},
                                     {"layers", "number", "collider layer mask the bake reads", false}, {"edge_error", "number", "voxels a polygon border may stray", false},
                                     {"paths_per_tick", "number", "path requests served a tick", false}, {"max_nodes", "number", "polygons a search may open", false}, {"carves_per_tick", "number", "obstacles carved a tick", false}};
constexpr CommandParam kArea[] = {{"area", "number", "the area's number, 1 to 63", true}, {"name", "string", "its name", false}, {"cost", "number", "cost per metre for every profile, or an array of 8, one a profile", false},
                                  {"remove", "bool", "removes the area from the table (it costs 1 again)", false}};
constexpr CommandParam kAgent[] = {{"id", "string", "the entity (default: the primary)", false}, {"profile", "number", "the profile it walks", false}, {"areas", "number", "allowed areas, bit a for area a; 0 all", false},
                                   {"speed", "number", "metres per second", false}, {"acceleration", "number", "metres per second squared", false}, {"angular_speed", "number", "degrees per second", false},
                                   {"stopping_distance", "number", "metres short of the destination", false}, {"repath_distance", "number", "metres the destination moves before a new path", false},
                                   {"auto_brake", "bool", "", false}, {"rotate", "bool", "", false}, {"avoidance", "bool", "", false}, {"priority", "number", "0 to 99", false},
                                   {"time_horizon", "number", "seconds ahead it avoids", false}, {"drive", "string", "Transform or Velocity", false}};
constexpr CommandParam kObstacle[] = {{"id", "string", "the entity (default: the primary)", false}, {"shape", "string", "Cylinder or Box (default: fitted to the collider)", false},
                                      {"center", "array", "[x, y, z] in the entity's space (default: the collider's)", false}, {"size", "array", "[x, y, z] (default: the collider's)", false},
                                      {"move_threshold", "number", "metres it moves before it is carved again", false}};
constexpr CommandParam kLinkAdd[] = {{"id", "string", "an existing entity (default: a new entity)", false}, {"position", "array", "[x, y, z] of the new entity", false},
                                     {"start", "array", "[x, y, z] in the entity's space", false}, {"end", "array", "[x, y, z] in the entity's space", false},
                                     {"width", "number", "metres across", false}, {"cost", "number", "below 0: length times its area's cost", false}, {"bidirectional", "bool", "", false},
                                     {"area", "number", "1 to 63", false}, {"kind", "string", "Jump, Ladder, Teleport or Custom", false}, {"enabled", "bool", "", false}, {"traverse", "string", "Auto or Script", false},
                                     {"profile", "number", "the profile whose mesh the ends must reach (default 0)", false}, {"name", "string", "the new entity's name", false},
                                     {"entity", "string", "the new entity's local id (the log records it)", false}, {"stable", "string", "the new entity's stable id in hex (the log records it)", false}};
constexpr CommandParam kLinkSet[] = {{"id", "string", "the NavLink entity (default: the primary)", false}, {"start", "array", "[x, y, z]: moves the start", false}, {"end", "array", "[x, y, z]: moves the end", false},
                                     {"space", "string", "entity (default) or world: the space of start and end", false}, {"width", "number", "", false}, {"cost", "number", "", false},
                                     {"bidirectional", "bool", "", false}, {"area", "number", "", false}, {"kind", "string", "", false}, {"enabled", "bool", "", false}, {"traverse", "string", "", false},
                                     {"profile", "number", "the profile whose mesh the ends must reach (default 0)", false}};
constexpr CommandParam kModifier[] = {{"id", "string", "the entity (default: the primary)", false}, {"area", "number", "the area of its colliders' walkable ground, 0 to 63", false},
                                      {"ignore", "bool", "its colliders stay out of the bake", false}, {"water", "bool", "its colliders are a water surface, from which max_water_depth is measured, and no ground", false}};
constexpr CommandParam kVolume[] = {{"id", "string", "an existing entity (default with a position: a new entity)", false}, {"position", "array", "[x, y, z] of the new entity", false},
                                    {"shape", "string", "Box or Prism", false}, {"size", "array", "Box: [x, y, z] full extents", false}, {"points", "array", "Prism: [[x, z], ...] three to eight points", false},
                                    {"height", "number", "Prism: metres up", false}, {"area", "number", "0 to 63", false}, {"name", "string", "the new entity's name", false},
                                    {"entity", "string", "the new entity's local id", false}, {"stable", "string", "the new entity's stable id in hex", false}};
constexpr CommandParam kPath[] = {{"from", "array", "[x, y, z]", true}, {"to", "array", "[x, y, z]", true}, {"profile", "number", "default 0", false}, {"extents", "array", "nearest-polygon half extents (default: the snap)", false},
                                  {"areas", "array", "the area numbers it may walk (default: all)", false}, {"max_nodes", "number", "0: the settings'", false}};
constexpr CommandParam kSample[] = {{"point", "array", "[x, y, z]", true}, {"profile", "number", "default 0", false}, {"extents", "array", "half extents (default: the snap)", false}, {"areas", "array", "allowed area numbers", false}};
constexpr CommandParam kRay[] = {{"from", "array", "[x, y, z] on the mesh", true}, {"to", "array", "[x, y, z]", true}, {"profile", "number", "default 0", false}, {"extents", "array", "half extents the start is searched in (default: the snap)", false}, {"areas", "array", "allowed area numbers", false}};
constexpr CommandParam kView[] = {{"show", "bool", "shows or hides the navigation view", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}, {"profile", "number", "the profile it draws", false}};
}  // namespace

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("nav.bake", "Bake Navigation", "Navigation", "", "bakes the active scene's navigation tiles as the run-time bake does, or the edited streamed world's as jage nav bake does, keeps them and shows them in the view (manual 47)", kBake, &bake_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("nav.profile.set", "Set Navigation Profile", "Navigation", "", "adds, edits or removes an agent profile of the NavSettings singleton and its budgets, on the scene or the world document only", kProfile, &profile_set, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.area.set", "Set Navigation Area", "Navigation", "", "names an area of the NavSettings singleton and sets its cost per profile, or removes it", kArea, &area_set, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.agent.add", "Add Navigation Agent", "Navigation", "", "makes the entity a NavAgent or edits it: profile, speed, acceleration, avoidance and drive", kAgent, &agent_add, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.obstacle.add", "Add Navigation Obstacle", "Navigation", "", "adds a NavObstacle fitted to the entity's collider (a box stays a box, a sphere, capsule or cylinder becomes a cylinder) unless shape and size are given", kObstacle, &obstacle_add, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.link.add", "Add Navigation Link", "Navigation", "", "a NavLink on a new or given entity; each end must have a polygon within the profile's snap box of the kept bake, else it is refused naming the end", kLinkAdd, &link_add, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.link.set", "Set Navigation Link", "Navigation", "", "moves a NavLink's ends (in its space or world space, what a handle drag ends in) or edits it; a moved end without a polygon within the snap box is refused", kLinkSet, &link_set, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.modifier.add", "Add Navigation Modifier", "Navigation", "", "gives the entity's colliders an area in the bake or leaves them out of it (NavModifier)", kModifier, &modifier_add, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.volume.add", "Add Navigation Volume", "Navigation", "", "a NavModifierVolume, a box or a prism whose walkable ground gets an area in the bake, on a new or given entity", kVolume, &volume_add, true, true, true, None);
JAGE_EDITOR_COMMAND("nav.path", "Navigation Path", "Navigation", "", "a path on the kept bake with the document's links: status, corners, length and the links taken (baked first when none is kept)", kPath, &path_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("nav.sample", "Navigation Sample", "Navigation", "", "the nearest polygon of the kept bake within the box about a point: the point on it, its stable id and tile", kSample, &sample_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("nav.raycast", "Navigation Raycast", "Navigation", "", "walks the kept bake's surface from a point towards another: hit, fraction, point, wall normal and the last polygon", kRay, &raycast_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("nav.view", "Navigation View", "Navigation", "", "shows or hides the navigation view (polygons by area, tile borders, open border edges in red, links, obstacle footprints) and picks its profile; answers what it draws", kView, &view_cmd, true, false, false, None);
JAGE_EDITOR_COMMAND("nav.info", "Navigation Info", "Navigation", "", "the NavSettings of the scene or world document, the navigation components, the kept bake and whether it is current, the Recast version", {}, &info_cmd, true, true, false, None);
