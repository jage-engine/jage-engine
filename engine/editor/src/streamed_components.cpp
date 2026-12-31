// The project's components on the objects of a streamed world's chunks, for the systems that run while editing: the packages lack them.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "streamed_world.hpp"

namespace jage::editor {

namespace {
using core::json::Value;
using Names = std::set<std::string, std::less<>>;
using Holds = std::map<std::string, bool, std::less<>>;  // by a prefab's path: whether it holds a component of the project
constexpr std::size_t kReads = 2;                  // chunks read at once
constexpr std::int64_t kReadNs = 2'000'000;        // a frame's share for reading an open document
constexpr std::int64_t kFrameNs = 1'000'000;       // for the rows and values of a chunk that came in
constexpr std::int64_t kShownNs = 5'000'000;       // of one that had them and whose rows were made again: systems see it whole again soon
constexpr std::int64_t kNoEnd = std::numeric_limits<std::int64_t>::max();

// An object that holds components of the project, or one such an object hangs below or refers to.
struct Object {
    scene::Entity entity;      // its stable id and the project's components, their references by stable id
    scene::LocalId of;         // the document's entity it is part of
    std::uint64_t parent = 0;  // the stable id, 0 for a root
    Value transform, affine;   // null without
    std::vector<std::uint64_t> refs;    // the stable ids its components name
    std::uint64_t sum = 0, place = 0;   // of the components' text, and of the parent, the placement and `off`
    bool off = false, written = false;  // written: its row holds the components
    std::uint32_t depth = 0;
};

// What an edit of values gives an object.
struct Edited {
    std::map<std::string, Value> components;
    Value transform, affine;
    std::vector<std::uint64_t> refs;
    std::uint64_t sum = 0;
};
void lay_over(Object& o, Edited e) {
    o.entity.components = std::move(e.components);
    o.transform = std::move(e.transform);
    o.affine = std::move(e.affine);
    o.refs = std::move(e.refs);
    o.sum = e.sum;
}

std::uint64_t sum_of(const std::map<std::string, Value>& components) {
    std::string text;
    for (const auto& [type, v] : components) text += type + core::json::write(v);
    return core::xxh64(text.data(), text.size());
}
std::uint64_t place_of(const Object& o) {
    const std::string text = std::to_string(o.parent) + (o.off ? "-" : "+") + core::json::write(o.transform) + core::json::write(o.affine);
    return core::xxh64(text.data(), text.size());
}

std::string_view override_type(std::string_view path) {
    const std::size_t field = path.rfind('/');
    if (field == std::string_view::npos || field == 0) return {};
    const std::size_t before = path.rfind('/', field - 1);
    return path.substr(before == std::string_view::npos ? 0 : before + 1, field - (before == std::string_view::npos ? 0 : before + 1));
}

Value part(const scene::Entity& e, const char* type) {
    const auto it = e.components.find(type);
    return it != e.components.end() ? it->second : Value();
}

// The project's components of `e`; `stable_of` gives the stable id of a local one, and each is told to `target`.
std::map<std::string, Value> own_components(const scene::Entity& e, const Names& names, const std::function<std::uint64_t(scene::LocalId)>& stable_of, const std::function<void(scene::LocalId, std::uint64_t)>& target) {
    std::map<std::string, Value> out;
    for (const auto& [type, value] : e.components) {
        if (!names.contains(type)) continue;
        Value& v = out.emplace(type, value).first->second;
        const schema::ReadScope read("editor");
        const schema::Type* t = schema::find_type(type);
        if (t == nullptr) continue;
        scene::visit_entity_refs(*t, v, [&](std::string_view, Value& cell) {
            std::uint64_t stable = 0;
            if (cell.type() != core::json::Type::String || cell.as_string().empty()) return;
            if (scene::parse_stable_ref(cell.as_string(), stable)) { target({}, stable); return; }
            const scene::LocalId local = scene::LocalId::parse(cell.as_string());
            stable = local.valid() ? stable_of(local) : 0;
            if (stable == 0) return;
            target(local, stable);
            cell = Value(scene::stable_ref_text(stable));
        });
    }
    return out;
}

struct Reader {
    const scene::Document& doc;
    const scene::PrefabLoader& load;
    const Names& names;
    Holds& prefabs;
    const std::atomic<bool>* stop = nullptr;
    std::vector<scene::LocalId> ids;                   // the document's when the read began
    std::size_t next = 0;
    std::unordered_map<std::uint64_t, scene::LocalId> by_stable;
    std::map<scene::LocalId, scene::Document> pieces;  // the document's entities as they expand, each alone
    std::set<std::pair<scene::LocalId, scene::LocalId>> wanted;
    std::vector<std::pair<scene::LocalId, scene::LocalId>> work;  // the document's entity and the one it expands to

    Reader(const scene::Document& of, const scene::PrefabLoader& loader, const Names& types, Holds& known) : doc(of), load(loader), names(types), prefabs(known), ids(of.all()) {}
    [[nodiscard]] bool ends(std::int64_t until) const { return platform::monotonic_ns() >= until || (stop != nullptr && stop->load(std::memory_order_relaxed)); }
    [[nodiscard]] bool holds(const scene::Entity& e) {
        if (std::any_of(e.components.begin(), e.components.end(), [&](const auto& c) { return names.contains(c.first); })) return true;
        if (e.prefab == nullptr) return false;
        return std::any_of(e.prefab->overrides.begin(), e.prefab->overrides.end(), [&](const scene::Override& o) { return names.contains(override_type(o.path)); }) || prefab_holds(e.prefab->path);
    }
    [[nodiscard]] bool prefab_holds(const std::string& path) {
        const auto [it, fresh] = prefabs.emplace(path, false);  // a cycle ends here
        if (!fresh) return it->second;
        const scene::Document* prefab = load(path);
        if (prefab == nullptr) return false;
        for (const scene::LocalId id : prefab->all()) if (holds(*prefab->find(id))) return prefabs[path] = true;
        return false;
    }
    [[nodiscard]] const scene::Document& piece(scene::LocalId id) {
        const auto [it, fresh] = pieces.try_emplace(id);
        std::vector<scene::Issue> ignored;  // the chunk's bake says them
        if (fresh) (void)scene::expand_entity(doc, id, load, it->second, ignored);
        return it->second;
    }
    void want(scene::LocalId of, scene::LocalId id) { if (wanted.emplace(of, id).second) work.emplace_back(of, id); }

    // One object at least, then on until `until`; true once `out` is whole. What the document lost meanwhile is passed over: the change has it read again.
    [[nodiscard]] bool read(std::vector<Object>& out, std::int64_t until) {
        while (next < ids.size()) {
            const scene::LocalId id = ids[next++];
            if (const scene::Entity* e = doc.find(id); e != nullptr && holds(*e)) {
                const scene::Document& made = piece(id);
                for (const scene::LocalId m : made.all()) if (holds(*made.find(m))) want(id, m);
            }
            if (ends(until)) return false;
        }
        if (!work.empty() && by_stable.empty()) for (const scene::LocalId id : ids) if (const scene::Entity* e = doc.find(id)) by_stable.emplace(e->stable, id);
        while (!work.empty()) {
            const auto [of, id] = work.back();
            work.pop_back();
            const scene::Document& made = piece(of);
            const scene::Entity* e = made.find(id);
            const scene::Entity* top = doc.find(of);
            if (e == nullptr || top == nullptr) continue;
            Object o;
            o.of = of;
            o.entity.id = e->id;
            o.entity.stable = e->stable;
            o.entity.name = e->name;
            o.transform = part(*e, "Transform");
            o.affine = part(*e, "AffineTransform");
            o.off = !scene::enabled_in_hierarchy(made, id);
            const auto stable_of = [&, root = of](scene::LocalId l) {
                if (const scene::Entity* x = made.find(l)) { want(root, l); return x->stable; }
                const scene::Entity* x = doc.find(l);
                return x != nullptr ? x->stable : std::uint64_t{0};
            };
            o.entity.components = own_components(*e, names, stable_of, [&](scene::LocalId, std::uint64_t stable) {
                o.refs.push_back(stable);
                if (const auto at = by_stable.find(stable); at != by_stable.end()) want(at->second, at->second);
            });
            o.sum = sum_of(o.entity.components);
            const scene::Entity* above = doc.find(top->parent);
            if (e->parent.valid()) { want(of, e->parent); o.parent = made.find(e->parent)->stable; }
            else if (above != nullptr) { want(top->parent, top->parent); o.parent = above->stable; }
            for (scene::LocalId a = e->parent; a.valid(); a = made.find(a)->parent) ++o.depth;
            for (scene::LocalId a = top->parent; above != nullptr; a = above->parent, above = doc.find(a)) { ++o.depth; o.off = o.off || !scene::enabled_in_hierarchy(piece(a), a); }
            o.place = place_of(o);
            if (o.entity.stable != 0) out.push_back(std::move(o));
            if (!work.empty() && ends(until)) return false;
        }
        std::sort(out.begin(), out.end(), [](const Object& a, const Object& b) { return a.depth != b.depth ? a.depth < b.depth : a.entity.stable < b.entity.stable; });
        return true;
    }
};

constinit thread_local const std::function<ecs::Entity(std::uint64_t)>* t_find = nullptr;

bool ref_from_text(std::string_view text, std::uint64_t& id) {
    std::uint64_t stable = 0;
    const ecs::Entity at = t_find != nullptr && *t_find && scene::parse_stable_ref(text, stable) ? (*t_find)(stable) : ecs::Entity{};
    id = at.valid() ? at.id() : 0;
    return true;  // an object that is not in reads as none, as in a game whose chunk is away
}

void read_value(const schema::Type& t, const Value& value, void* row, const std::function<ecs::Entity(std::uint64_t)>& find) {
    const schema::RefCodec codec{nullptr, &ref_from_text, nullptr, scene::scene_ref_codec().asset_from_text};
    std::vector<schema::Issue> issues;
    t_find = &find;
    (void)schema::from_json(t, value, row, issues, codec);
    t_find = nullptr;
}

// The row's component as `value` says it, the type's defaults for what that leaves out; false when it does not fit the row.
bool set_component(ecs::World& world, ecs::Entity row, const schema::Type& t, const Value& value, const std::function<ecs::Entity(std::uint64_t)>& find) {
    const bool had = world.has(row, t.hash);
    if (!had && !world.add(row, t.hash)) return false;
    void* at = world.get(row, t.hash);
    if (had && t.defaults != nullptr) {
        if (t.trivial) std::memcpy(at, t.defaults, t.size);
        else { t.destroy(at); t.copy(at, t.defaults); }
    }
    read_value(t, value, at, find);
    return true;
}
}  // namespace

struct StreamedWorld::Own::State {
    struct Unit {
        std::vector<Object> objects;
        std::unordered_map<std::uint64_t, std::size_t> at;    // by stable id
        std::vector<ecs::Entity> rows;                        // of the objects, none for one without a row yet
        std::unordered_map<std::uint64_t, ecs::Entity> held;  // the chunk's rows by stable id, while the objects look for theirs
        std::unordered_map<std::uint64_t, std::uint64_t> mine;  // the rows made here by stable id, with the Object::place they have
        std::map<std::uint64_t, Edited> late;                 // values that changed while its read goes on
        ecs::Entity first;                                    // of the chunk's rows when they were placed: another one, and the rows were made again
        std::uint64_t change = 0, read = 0;                   // of the chunk's document, and the one `objects` are from
        std::size_t made = 0, next = 0;                       // the object whose row, whose values come next
        bool begun = false, placed = false, shown = false;
        bool sweep = false;                                   // rows may hold components their objects lost
    };
    // The project as the jobs read it, for one state of its prefabs.
    struct Disk {
        scene::Project project;
        scene::PrefabCache prefabs;
        std::uint64_t revision = 0;
        std::once_flag once;
        bool ok = false;
        std::string error;
    };
    struct Read {
        std::uint32_t unit = 0;
        std::uint64_t change = 0;
        std::string folder, dir, error;
        std::shared_ptr<const Names> names;
        std::shared_ptr<Disk> disk;
        std::map<std::string, std::vector<Value>, std::less<>> unsaved;  // open prefabs by path, as their files would read
        Holds prefabs;  // those known already, and what this read adds
        std::vector<Object> objects;
        double ms = 0;
        std::atomic<bool> stop{false};
        jobs::Counter done;
        void run();
    };
    // The read of an open document on the frame's thread, a share of each frame.
    struct Opened {
        std::uint32_t unit;
        std::uint64_t change;
        std::shared_ptr<const Names> names;
        scene::PrefabLoader load;
        Reader reader;
        std::vector<Object> objects;
        double ms = 0;
        Opened(std::uint32_t u, std::uint64_t c, const scene::Document& doc, std::shared_ptr<const Names> n, scene::PrefabLoader l, Holds& known) : unit(u), change(c), names(std::move(n)), load(std::move(l)), reader(doc, load, *names, known) {}
    };
    ~State() {
        for (auto& [unit, r] : reading) r->stop.store(true, std::memory_order_relaxed);
        for (auto& [unit, r] : reading) jobs::wait(r->done);
    }

    std::map<std::uint32_t, Unit> units;
    std::map<std::uint32_t, std::unique_ptr<Read>> reading;
    std::shared_ptr<Disk> disk;
    std::shared_ptr<const Names> names;
    Holds prefabs;                                 // of prefabs_of, a revision of the session's prefabs
    std::unique_ptr<scene::PrefabCache> loaded;    // without a window: those an open chunk reads
    std::unique_ptr<Opened> opened;                // of `names`, `prefabs` and `loaded`: gone before one of them changes
    std::uint64_t prefabs_of = 0;
    std::uint64_t types = 0, changes = 0;
    scene::TransformSystem transforms;
    std::unordered_map<std::uint64_t, ecs::Entity> found;  // the always loaded objects that components of the chunks name
    bool waits = false;
    std::size_t made = 0;
    double read_ms = 0, place_ms = 0;  // the longest

    void take(Unit& u, std::vector<Object> objects) {
        const std::vector<Object> before = std::exchange(u.objects, std::move(objects));
        const std::vector<ecs::Entity> had = std::exchange(u.rows, {});
        const std::unordered_map<std::uint64_t, std::size_t> was = std::exchange(u.at, {});
        for (std::size_t i = 0; i < u.objects.size(); ++i) u.at.emplace(u.objects[i].entity.stable, i);
        bool again = false;
        for (auto& [stable, l] : u.late) {
            const auto it = u.at.find(stable);
            if (it == u.at.end()) { again = again || !l.components.empty(); continue; }
            again = again || std::any_of(l.refs.begin(), l.refs.end(), [&](std::uint64_t id) { return !u.at.contains(id); });
            Object& o = u.objects[it->second];
            lay_over(o, std::move(l));
            o.place = place_of(o);
        }
        u.late.clear();
        // what its row holds already is not written again: a system may have gone on with it
        u.rows.assign(u.objects.size(), {});
        for (std::size_t i = 0; i < u.objects.size(); ++i) {
            const auto it = was.find(u.objects[i].entity.stable);
            if (it == was.end() || it->second >= had.size()) continue;
            const Object& old = before[it->second];
            u.rows[i] = had[it->second];
            u.objects[i].written = old.written && old.sum == u.objects[i].sum;
        }
        u.sweep = u.read != 0;
        u.read = u.change;
        if (again) u.change = ++changes;  // an object came to its first component or named another meanwhile
        begin(u);
    }
    static void begin(Unit& u) {
        u.held.clear();
        u.made = u.next = 0;
        u.begun = u.placed = false;
    }
    [[nodiscard]] ecs::Entity find(const Unit& u, std::uint64_t stable) const {
        if (const auto it = u.at.find(stable); it != u.at.end()) return u.rows[it->second];
        const auto it = found.find(stable);
        return it != found.end() ? it->second : ecs::Entity{};
    }
    void write(ecs::World& world, const Unit& u, Object& o, ecs::Entity row, Session& session) {
        const std::function<ecs::Entity(std::uint64_t)> by_id = [&](std::uint64_t stable) { return find(u, stable); };
        o.written = true;
        for (const auto& [component, value] : o.entity.components) {
            const schema::Type* t = schema::find_type(component);
            if (t == nullptr || !t->is_component) continue;
            if (!set_component(world, row, *t, value, by_id)) session.log(core::Severity::Warning, "script", component + " of " + o.entity.name + " does not fit its row, so systems in Edit Mode do not find it");
        }
    }
    // Off the row what its object has no more.
    void take_off(ecs::World& world, const Object& o, ecs::Entity row) const {
        for (const std::string& type : *names) {
            const schema::Type* t = o.entity.components.contains(type) ? nullptr : schema::find_type(type);
            if (t != nullptr && world.has(row, t->hash)) world.remove(row, t->hash);
        }
    }
    // The same for a whole chunk, found by the components: an object that lost its last one is in no list.
    void sweep(ecs::World& world, std::uint32_t unit, const Unit& u) const {
        std::vector<std::pair<ecs::Entity, ecs::TypeId>> gone;
        for (const auto& a : world.archetypes()) {
            const int owner = a->column_index(ecs::type_id<scene::SceneOwner>()), stable = a->column_index(ecs::type_id<ecs::StableId>());
            if (owner < 0 || stable < 0) continue;
            for (const ecs::Archetype::Column& c : a->columns()) {
                if (!names->contains(c.schema->name)) continue;
                for (std::uint32_t k = 0; k < a->chunk_count(); ++k)
                    for (std::uint32_t r = 0; r < a->chunk_rows(k); ++r) {
                        scene::SceneOwner in;
                        ecs::StableId id;
                        std::memcpy(&in, a->chunk_data(k) + a->columns()[static_cast<std::size_t>(owner)].offset + std::size_t{r} * sizeof in, sizeof in);
                        std::memcpy(&id, a->chunk_data(k) + a->columns()[static_cast<std::size_t>(stable)].offset + std::size_t{r} * sizeof id, sizeof id);
                        if (in.scene != scene::chunk_owner(unit)) continue;
                        const auto it = u.at.find(id.value);
                        if (it == u.at.end() || !u.objects[it->second].entity.components.contains(std::string(c.schema->name))) gone.emplace_back(a->entity_at(k, r), c.type);
                    }
            }
        }
        for (const auto& [e, type] : gone) world.remove(e, type);
    }
    // `refs` in `found`; a reference leaves its chunk only into the always loaded set, and new rows of that set have every chunk make its own again.
    void look_up(const ecs::World& world, const Unit& u, std::span<const std::uint64_t> refs, std::span<const ecs::Entity> set) {
        bool any = false;
        for (const std::uint64_t stable : refs) if (!u.at.contains(stable)) { found[stable] = {}; any = true; }
        if (!any) return;
        for (const ecs::Entity e : set)
            if (const auto* id = world.alive(e) ? world.get_read<ecs::StableId>(e) : nullptr)
                if (const auto it = found.find(id->value); it != found.end()) it->second = e;
    }
};

StreamedWorld::Own::Own() : state(std::make_unique<State>()) {}
StreamedWorld::Own::~Own() = default;

void StreamedWorld::Own::State::Read::run() {
    JAGE_PROFILE_ZONE("editor.world.components.read", "editor");
    const core::Work working("Reading the project's components of a chunk");  // its end wakes a waiting editor
    const std::int64_t start = platform::monotonic_ns();
    if (stop.load(std::memory_order_relaxed)) return;
    std::call_once(disk->once, [&] { disk->ok = disk->project.open(folder, disk->error); });
    if (!disk->ok) { error = disk->error; return; }
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (stop.load(std::memory_order_relaxed) || !disk->project.load_folder(dir, doc, issues, error)) return;
    std::map<std::string, scene::Document, std::less<>> open;
    for (const auto& [path, values] : unsaved) {
        scene::Document& d = open[path];
        d.set_prefab(true);
        for (const Value& v : values) (void)d.entity_from_json(v, {}, path, issues);
    }
    const scene::PrefabLoader load = [&](std::string_view path) -> const scene::Document* {
        const auto it = open.find(path);
        return it != open.end() ? &it->second : disk->prefabs.get(disk->project, path);
    };
    Reader reader(doc, load, *names, prefabs);
    reader.stop = &stop;
    (void)reader.read(objects, kNoEnd);
    ms = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
}

void StreamedWorld::close_components() {
    for (auto& [unit, r] : project_rows.state->reading) r->stop.store(true, std::memory_order_relaxed);
}

bool StreamedWorld::components_closed() const {
    const auto& reading = project_rows.state->reading;
    return std::all_of(reading.begin(), reading.end(), [](const auto& r) { return r.second->done.done(); });
}

bool StreamedWorld::components_wait() const {
    const Own::State& o = *project_rows.state;
    return o.waits || std::any_of(o.reading.begin(), o.reading.end(), [](const auto& r) { return r.second->done.done(); });
}

void StreamedWorld::components_changed(std::uint32_t unit) {
    const auto it = project_rows.state->units.find(unit);
    if (it == project_rows.state->units.end()) return;
    it->second.change = ++project_rows.state->changes;
    it->second.late.clear();  // the read that begins now has them
}

StreamedWorld::ComponentCounts StreamedWorld::component_counts() const {
    const Own::State& o = *project_rows.state;
    ComponentCounts c;
    for (const auto& [unit, u] : o.units) c.objects += static_cast<std::size_t>(std::count_if(u.objects.begin(), u.objects.end(), [](const Object& x) { return !x.entity.components.empty(); }));
    c.made = o.made;
    c.read_ms = o.read_ms;
    c.place_ms = o.place_ms;
    return c;
}

void StreamedWorld::follow_components(ecs::World& world, std::uint32_t unit, const scene::Entity& e, const std::function<std::uint64_t(scene::LocalId)>& stable_of) {
    Own::State& o = *project_rows.state;
    const auto it = o.units.find(unit);
    if (it == o.units.end() || o.names == nullptr) return;
    Own::State::Unit& u = it->second;
    const bool reads = u.read != u.change;
    bool lacks = false;
    Edited now;
    now.components = own_components(e, *o.names, stable_of, [&](scene::LocalId local, std::uint64_t stable) { now.refs.push_back(stable); lacks = lacks || (local.valid() && !u.at.contains(stable)); });
    now.transform = part(e, "Transform");
    now.affine = part(e, "AffineTransform");
    now.sum = sum_of(now.components);
    if (reads) u.late[e.stable] = now;  // the read on its way may have it as it was
    const auto at = u.at.find(e.stable);
    if (at == u.at.end()) { if (!reads && !now.components.empty()) u.change = ++o.changes; return; }
    Object& ob = u.objects[at->second];
    const bool same = now.sum == ob.sum;
    lay_over(ob, std::move(now));
    ob.place = place_of(ob);
    if (same) return;
    ob.written = false;
    if (lacks && !reads) u.change = ++o.changes;  // it names an object that has no row yet
    const ecs::Entity row = u.rows[at->second];
    if (!world.alive(row)) return;
    o.take_off(world, ob, row);
    o.look_up(world, u, ob.refs, always);
    o.write(world, u, ob, row, s);
}

void StreamedWorld::show_components(ecs::World& world, bool finish) {
    JAGE_PROFILE_ZONE("editor.world.components", "editor");
    const std::int64_t began = platform::monotonic_ns();
    bool read_one = false;
    Own::State& o = *project_rows.state;
    if (o.names == nullptr || o.types != s.component_types()) {
        o.types = s.component_types();
        o.opened.reset();
        auto names = std::make_shared<Names>();
        for (const schema::Type* t : schema::types()) if (t->is_component && scripting::script_type(t->hash)) names->insert(std::string(t->name));
        o.names = std::move(names);
        for (auto& [unit, u] : o.units) u.change = ++o.changes;
        o.loaded.reset();
    }
    if (o.loaded == nullptr || o.prefabs_of != s.prefab_revision()) {
        o.opened.reset();
        o.prefabs.clear();
        o.loaded = std::make_unique<scene::PrefabCache>();
        o.prefabs_of = s.prefab_revision();
    }
    // kept while the chunk is loaded: an edited one goes out and in again within a few frames
    std::erase_if(o.units, [&](const auto& e) { const streaming::ChunkState at = residency.state(e.first); return at == streaming::ChunkState::Unloaded || at == streaming::ChunkState::Failed; });
    for (auto& [unit, u] : o.units) if (residency.state(unit) == streaming::ChunkState::Deactivating) u.shown = false;
    if (o.names->empty()) { o.opened.reset(); o.units.clear(); return; }
    if (o.opened != nullptr) {
        const OpenDocument* d = s.document(unit_document(o.opened->unit));
        const auto u = o.units.find(o.opened->unit);
        if (d == nullptr || d->doc.get() != &o.opened->reader.doc || u == o.units.end() || u->second.change != o.opened->change || !residency.activated(o.opened->unit)) o.opened.reset();
    }
    const std::int64_t read_end = finish ? kNoEnd : platform::monotonic_ns() + kReadNs;
    for (;;) {
        o.waits = false;
        for (auto it = o.reading.begin(); it != o.reading.end();) {
            if (finish) jobs::wait(it->second->done);
            if (!it->second->done.done()) { ++it; continue; }
            const std::unique_ptr<Own::State::Read> r = std::move(it->second);
            it = o.reading.erase(it);
            if (r->names == o.names && r->disk->revision == o.prefabs_of) o.prefabs.merge(r->prefabs);
            const auto u = o.units.find(r->unit);
            if (u == o.units.end() || u->second.change != r->change) continue;  // the chunk went on without it
            if (!r->error.empty()) s.log(core::Severity::Warning, "script", "systems in Edit Mode do not find the project's components in chunk " + index.unit_name(r->unit) + ": " + r->error);
            o.read_ms = std::max(o.read_ms, r->ms);
            o.take(u->second, std::move(r->objects));
        }
        for (std::uint32_t unit = 0; unit < index.unit_count(); ++unit) {
            if (!residency.activated(unit)) continue;
            Own::State::Unit& u = o.units[unit];
            if (u.change == 0) u.change = ++o.changes;
            if (u.read == u.change || o.reading.contains(unit)) continue;
            const std::string document = unit_document(unit);
            if (const OpenDocument* d = s.document(document); d != nullptr && d->doc != nullptr) {
                if (o.opened != nullptr && o.opened->unit != unit) { o.waits = true; continue; }
                if (std::exchange(read_one, true) && platform::monotonic_ns() >= read_end) { o.waits = true; continue; }
                if (o.opened == nullptr) o.opened = std::make_unique<Own::State::Opened>(unit, u.change, *d->doc, o.names, s.prefab_loader(s.in_window() ? s.held_prefabs() : *o.loaded), o.prefabs);
                const std::int64_t from = platform::monotonic_ns();
                const bool over = o.opened->reader.read(o.opened->objects, read_end);
                o.opened->ms += static_cast<double>(platform::monotonic_ns() - from) / 1e6;
                if (!over) { o.waits = true; continue; }
                o.read_ms = std::max(o.read_ms, o.opened->ms);
                const std::unique_ptr<Own::State::Opened> done = std::move(o.opened);
                o.take(u, std::move(done->objects));
                continue;
            }
            if (o.reading.size() >= kReads) continue;  // the end of one starts the next
            auto r = std::make_unique<Own::State::Read>();
            r->unit = unit;
            r->change = u.change;
            r->names = o.names;
            r->prefabs = o.prefabs;
            r->folder = std::string(project->folder());
            if (std::string why; !project->scene_path(document, "", r->dir, why)) { o.take(u, {}); continue; }
            if (o.disk == nullptr || o.disk->revision != s.prefab_revision()) { o.disk = std::make_shared<Own::State::Disk>(); o.disk->revision = s.prefab_revision(); }
            r->disk = o.disk;
            for (const auto& d : s.documents()) {
                const scene::DocumentEntry* entry = d->dirty && d->doc != nullptr && d->doc->is_prefab() ? project->document(d->name) : nullptr;
                if (entry == nullptr) continue;
                std::vector<Value>& values = r->unsaved[entry->path];
                for (const scene::LocalId root : d->doc->roots()) values.push_back(d->doc->entity_json(root));
            }
            jobs::JobDesc job;
            job.name = "editor.world.components";
            job.subsystem = "editor";
            job.background = true;
            job.signal = &r->done;
            job.fn = [r = r.get()] { r->run(); };
            o.reading.emplace(unit, std::move(r));
            jobs::run(std::move(job));
        }
        if (o.reading.empty()) o.disk.reset();
        const bool all = std::none_of(o.units.begin(), o.units.end(), [&](const auto& e) { return e.second.read != e.second.change && residency.activated(e.first); });
        if (!finish || all) break;
    }
    const std::int64_t start = platform::monotonic_ns();
    bool moved = false, made = false;
    const auto moves = [&] { if (!std::exchange(moved, true)) world.advance_tick(); };
    for (auto& [unit, u] : o.units) {
        if (u.read == 0 || !residency.activated(unit)) continue;
        // until the next read is over the objects of the last one stand in, but none the document has no more
        const OpenDocument* d = u.read != u.change ? s.document(unit_document(unit)) : nullptr;
        const auto gone = [&](const Object& ob) { return d != nullptr && d->doc != nullptr && d->doc->find(ob.of) == nullptr; };
        const auto front = [&] { const std::span<const ecs::Entity> now = residency.rows(unit); return now.empty() ? ecs::Entity{} : now.front(); };
        if (front() != u.first) {
            u.rows.assign(u.objects.size(), {});
            for (Object& ob : u.objects) ob.written = false;
            u.mine.clear();
            o.begin(u);
        }
        if (u.placed) continue;
        const std::int64_t until = finish ? kNoEnd : start + (u.shown ? kShownNs : kFrameNs);
        const auto over = [&] { return platform::monotonic_ns() >= until; };
        if (!u.begun && !u.objects.empty() && over()) { o.waits = true; continue; }
        if (!u.objects.empty() || u.sweep) moves();
        if (!u.begun) {
            u.begun = true;
            std::vector<std::uint64_t> refs;
            for (const Object& ob : u.objects) refs.insert(refs.end(), ob.refs.begin(), ob.refs.end());
            o.look_up(world, u, refs, always);
            if (!u.objects.empty()) for (const ecs::Entity e : residency.rows(unit)) if (const auto* id = world.get_read<ecs::StableId>(e)) u.held.emplace(id->value, e);
        }
        for (; u.made < u.objects.size() && !over(); ++u.made) {
            ecs::Entity& row = u.rows[u.made];
            const Object& ob = u.objects[u.made];
            if (const auto it = u.held.find(ob.entity.stable); !world.alive(row) && it != u.held.end()) row = it->second;
            if (world.alive(row)) {
                const auto it = u.mine.find(ob.entity.stable);
                if (it != u.mine.end() && std::exchange(it->second, ob.place) != ob.place) { place_row(world, unit, u.made, row); made = true; }
                continue;
            }
            row = gone(ob) ? ecs::Entity{} : make_row(world, unit, u.made);
            if (!row.valid()) continue;
            u.mine.emplace(ob.entity.stable, ob.place);
            made = true;
            ++o.made;
        }
        u.first = front();
        if (u.made == u.objects.size())
            for (; u.next < u.objects.size() && !over(); ++u.next)
                if (Object& ob = u.objects[u.next]; !ob.written && world.alive(u.rows[u.next])) o.write(world, u, ob, u.rows[u.next], s);
        u.placed = u.made == u.objects.size() && u.next == u.objects.size();
        o.waits = o.waits || !u.placed;
        if (!u.placed) continue;
        u.held.clear();
        u.shown = true;
        if (u.sweep && u.read == u.change) { o.sweep(world, unit, u); u.sweep = false; }
    }
    if (made) (void)o.transforms.update(world);
    if (moved) ++revision;
    if (!finish) o.place_ms = std::max(o.place_ms, static_cast<double>(platform::monotonic_ns() - began) / 1e6);
}

// The row of an object the package dropped, as nothing of it is drawn: its placement, below its parent's row.
ecs::Entity StreamedWorld::make_row(ecs::World& world, std::uint32_t unit, std::size_t object) {
    const Own::State::Unit& u = project_rows.state->units.at(unit);
    const Object& o = u.objects[object];
    if (o.parent != 0 && !world.alive(project_rows.state->find(u, o.parent))) return {};
    const ecs::Entity e = world.create<ecs::StableId>();
    if (!e.valid()) return {};
    world.get<ecs::StableId>(e)->value = o.entity.stable;
    if (!residency.adopt(world, unit, e)) { world.destroy(e); return {}; }
    place_row(world, unit, object, e);
    return e;
}

void StreamedWorld::place_row(ecs::World& world, std::uint32_t unit, std::size_t object, ecs::Entity row) {
    const Own::State::Unit& u = project_rows.state->units.at(unit);
    const Object& o = u.objects[object];
    const std::function<ecs::Entity(std::uint64_t)> none;
    const auto place = [&](const char* type, const Value& value) {
        const schema::Type* t = schema::find_type(type);
        if (t == nullptr) return;
        if (value.type() == core::json::Type::Object) (void)set_component(world, row, *t, value, none);
        else if (world.has(row, t->hash)) world.remove(row, t->hash);
    };
    place("Transform", o.transform);
    place("AffineTransform", o.affine);
    if (const ecs::Entity parent = o.parent != 0 ? project_rows.state->find(u, o.parent) : ecs::Entity{}; parent.valid()) (void)ecs::set_parent(world, row, parent);
    else (void)ecs::detach(world, row);
    if (world.enabled(row) == o.off) world.set_enabled(row, !o.off);
}

}  // namespace jage::editor
