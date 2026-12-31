#include "jage/scene/runtime.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <utility>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <memory>
#include <vector>
#include <unordered_map>
#include <unordered_set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/long_frames.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/scene_hooks.hpp"

namespace jage::scene {

struct SceneManager::Cache {
    PrefabCache prefabs;
};

struct SceneManager::Counting {
    AssetUsers users;
    AssetWalk walk;
};

struct SceneManager::Pending {
    std::shared_ptr<Project> project;
    std::shared_ptr<const Document> open;  // read instead of the files
    std::string name;
    LoadMode mode = LoadMode::Additive;
    std::uint32_t target = 0;  // the record that receives the entities
    jobs::Counter done;
    std::shared_ptr<Document> expanded = std::make_shared<Document>();  // read by the listeners' job too, which outlives a load that goes
    SceneBinding bind;
    std::shared_ptr<SceneAhead> ahead = std::make_shared<SceneAhead>();  // started by the preparing job
    SceneReads reads;
    bool ready() const {
        if (!done.done()) return false;
        if (cancelled) return true;
        for (const auto& flag : reads) if (!flag->load(std::memory_order_acquire)) return false;
        return ahead->ready();
    }
    void wait() {
        jobs::wait(done);
        if (cancelled) return;
        for (const auto& flag : reads) {
            if (flag->load(std::memory_order_acquire)) continue;
            const core::LoadWait held("a file a scene comes in with", name);
            flag->wait(false, std::memory_order_acquire);
        }
        ahead->wait();
    }
    void cancel() noexcept {
        cancelled = true;
        ahead->stop();
    }
    std::vector<Issue> issues;
    std::vector<std::string> prefabs;  // written by the preparing job only
    std::vector<std::uint64_t> assets;  // the expanded document's asset ids, written by the preparing job
    std::atomic<float> prepared{0};    // 0 to 1, written by the preparing job
    SceneLoadTimes times;               // up to prepare_ns written by the preparing job
    ContentReader read;                 // the owner's reads for this document, taken on the frame thread
    std::shared_ptr<void> content;      // what they gave, written by the preparing job
    bool ok = false;        // written by the preparing job: read only once `done` is
    bool content_done = false;
    bool activate = true;
    bool warned = false;
    std::int64_t requested = platform::awake_ns(), held_since = -1;
    bool cancelled = false;  // unloaded before it came in
};

namespace {

class StageTime {
public:
    explicit StageTime(std::int64_t& to) noexcept : to_(to), began_(platform::monotonic_ns()) {}
    ~StageTime() { to_ += platform::monotonic_ns() - began_; }
    StageTime(const StageTime&) = delete;
    StageTime& operator=(const StageTime&) = delete;

private:
    std::int64_t& to_;
    std::int64_t began_;
};

void count_request(core::FrameRequest& request, const Document& expanded) {
    std::set<std::string_view> meshes, materials, textures;
    const auto visit = [&](const auto& self, std::string_view field, const core::json::Value& v) -> void {
        if (v.type() == core::json::Type::Object) {
            for (const auto& [key, child] : v.as_object()) self(self, key, child);
        } else if (v.type() == core::json::Type::Array) {
            for (const auto& child : v.as_array()) self(self, field, child);
        } else if (v.type() == core::json::Type::String && v.as_string().size() == 16 && v.as_string() != "0000000000000000") {
            if (field == "mesh" || field == "meshes") meshes.insert(v.as_string());
            else if (field == "material" || field == "materials" || field == "trail_material" || field == "skybox") materials.insert(v.as_string());
            else if (field.ends_with("texture") || field == "cookie" || field == "sprite" || field == "custom_cubemap") textures.insert(v.as_string());
        }
    };
    for (const auto id : expanded.all()) if (const auto* e = expanded.find(id))
        for (const auto& [type, value] : e->components) visit(visit, type, value);
    for (const auto& [type, value] : expanded.singletons()) visit(visit, type, value);
    request.meshes = static_cast<std::uint32_t>(meshes.size());
    request.materials = static_cast<std::uint32_t>(materials.size());
    request.textures = static_cast<std::uint32_t>(textures.size());
    request.known.store(true, std::memory_order_release);
}

// the object files read are the first half of the preparation, the roots expanded the second
bool prepare(const Project& project, const PrefabLoader& loader, const PrefabCache* reasons, const std::string& name, const Document* open, Document& out, std::vector<Issue>& issues, std::atomic<float>& prepared, SceneLoadTimes& times) {
    JAGE_PROFILE_ZONE("scene.prepare", "scene");
    const auto half = [&prepared](float base) {
        return [&prepared, base](std::size_t done, std::size_t total) { prepared.store(total == 0 ? base + 0.5f : base + 0.5f * static_cast<float>(done) / static_cast<float>(total), std::memory_order_relaxed); };
    };
    Document doc;
    std::string error;
    if (open != nullptr) doc = open->copy();
    else if (!project.load_document(name, doc, issues, error, half(0.0f))) return false;
    times.text = doc.read_times();
    const StageTime stage(times.expand_ns);
    bool has_prefab = false;
    for (const LocalId id : doc.all()) if (doc.find(id)->prefab != nullptr) { has_prefab = true; break; }
    if (has_prefab) {
        (void)expand_prefabs(doc, loader, out, issues, half(0.5f), reasons);
        out.set_kind(doc.kind());
    } else out = std::move(doc);
    prepared.store(1.0f, std::memory_order_relaxed);
    return true;
}

std::array<std::pair<std::string_view, std::int64_t>, 9> stages(const SceneLoadTimes& t) {
    return {{{"read", t.text.read_ns}, {"parse", t.text.parse_ns}, {"objects", t.text.build_ns}, {"prefabs", t.expand_ns}, {"beside", t.prepare_ns},
             {"assets", t.bind_ns}, {"listeners", t.enter_ns}, {"entities", t.create_ns}, {"close", t.close_ns}}};
}

// never destroyed: a manager that outlives the statics of this file still takes its root out
struct Roots {
    struct Entry { const SceneManager* manager; std::shared_ptr<const platform::ResolvedRoot> root; };
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::vector<Entry>> of;
};
Roots& roots() {
    static Roots* r = new Roots;
    return *r;
}

}  // namespace

core::json::Value load_times_json(std::string_view scene, const SceneLoadTimes& times) {
    using core::json::Value;
    core::json::Object o{{"scene", Value(std::string(scene))}, {"entities", Value(static_cast<std::int64_t>(times.entities))},
                         {"files", Value(static_cast<std::int64_t>(times.text.files))}, {"bytes", Value(static_cast<std::int64_t>(times.text.bytes))}, {"threads", Value(static_cast<std::int64_t>(times.text.threads))}};
    for (const auto& [name, ns] : stages(times)) o.emplace_back(std::string(name) + "_ms", Value(static_cast<double>(ns / 1000) / 1e3));
    return Value(std::move(o));
}

std::string load_times_text(const SceneLoadTimes& times) {
    char text[96];
    std::snprintf(text, sizeof text, " files, %.1f MiB, on up to %u threads:", static_cast<double>(times.text.bytes) / 1048576.0, times.text.threads);
    std::string out = std::to_string(times.entities) + " entities from " + std::to_string(times.text.files) + text;
    for (const auto& [name, ns] : stages(times)) {
        std::snprintf(text, sizeof text, "%s %.*s %.1f ms", out.ends_with(':') ? "" : ",", static_cast<int>(name.size()), name.data(), static_cast<double>(ns) / 1e6);
        out += text;
    }
    return out;
}

std::shared_ptr<const platform::ResolvedRoot> project_root_of(const ecs::World& world) {
    Roots& r = roots();
    const std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = r.of.find(&world);
    return it == r.of.end() ? nullptr : it->second.back().root;
}

std::string scene_name_of_world(const ecs::World& world, std::uint32_t scene_id) {
    if (scene_id == 0) return {};
    Roots& r = roots();
    const std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = r.of.find(&world);
    if (it == r.of.end()) return {};
    return std::string(it->second.back().manager->scene_name(SceneHandle{scene_id}));
}

SceneManager::SceneManager(ecs::World& world, Project project)
    : SceneManager(world, std::make_shared<detail::ProjectSource>(detail::ProjectSource{std::make_shared<Project>(std::move(project))})) {}

SceneManager::SceneManager(ecs::World& world, std::shared_ptr<detail::ProjectSource> source)
    : world_(world), source_(std::move(source)), cache_(std::make_unique<Cache>()) {
    {
        Roots& r = roots();
        const std::lock_guard<std::mutex> lock(r.mutex);
        r.of[&world_].push_back({this, project().resolved_root()});
    }
    auto scope = std::make_unique<LoadedScene>();
    scope->handle = SceneHandle{kPersistentId};
    scope->name = "persistent";
    scope->state = SceneState::Loaded;
    scope->persistent = true;
    scenes_.push_back(std::move(scope));
}

SceneManager::~SceneManager() {
    for (const auto& p : queue_) p->cancel();
    for (const auto& p : queue_) jobs::wait(p->done);
    Roots& r = roots();
    const std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = r.of.find(&world_);
    if (it == r.of.end()) return;
    const bool current = it->second.back().manager == this;
    std::erase_if(it->second, [&](const Roots::Entry& e) { return e.manager == this; });
    if (current) set_active_scene_id(world_.id(), it->second.empty() ? 0u : it->second.back().manager->active_);
    if (it->second.empty()) r.of.erase(it);
}

LoadedScene* SceneManager::record(std::uint32_t id) noexcept JAGE_LIFETIMEBOUND {
    for (const auto& s : scenes_) if (s->handle.id == id) return s.get();
    return nullptr;
}

void SceneManager::drop(std::uint32_t id) {
    scenes_.erase(std::remove_if(scenes_.begin(), scenes_.end(), [&](const std::unique_ptr<LoadedScene>& s) { return s->handle.id == id; }), scenes_.end());
}

const LoadedScene* SceneManager::scene(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND {
    for (const auto& s : scenes_) if (s->handle == handle) return s.get();
    return nullptr;
}

std::vector<SceneHandle> SceneManager::scenes() const {
    std::vector<SceneHandle> out;
    out.reserve(scenes_.size());
    for (const auto& s : scenes_) out.push_back(s->handle);
    return out;
}

SceneHandle SceneManager::find(std::string_view name) const noexcept {
    for (const std::string& d : persistent_documents_) if (d == name) return persistent();
    for (const auto& s : scenes_) if (!s->persistent && s->state != SceneState::Failed && s->state != SceneState::Unloading && s->name == name) return s->handle;
    return {};
}

SceneHandle SceneManager::owner_of(ecs::Entity entity) const noexcept {
    const SceneOwner* o = world_.get_read<SceneOwner>(entity);
    return o == nullptr ? SceneHandle{} : SceneHandle{o->scene};
}

SceneManager::Pending* SceneManager::begin(std::string_view name, LoadMode mode, SceneHandle& handle) JAGE_LIFETIMEBOUND {
    const DocumentEntry* entry = project().document(name);
    if (!project().loadable(name)) {
        auto failed = std::make_unique<LoadedScene>();
        failed->handle = SceneHandle{next_id_++};
        failed->name = std::string(name);
        failed->state = SceneState::Failed;
        failed->issues.push_back(Issue{std::string(project().folder()), "", "", "", "a scene in project.json", entry == nullptr ? "no document or world chunk named " + std::string(name) : std::string(name) + " is a prefab, not a scene"});
        handle = failed->handle;
        scenes_.push_back(std::move(failed));
        return nullptr;
    }
    auto pending = std::make_unique<Pending>();
    pending->project = source_->current;
    pending->name = std::string(name);
    pending->mode = mode;
    if (entry != nullptr && entry->persistent) {
        handle = persistent();
        pending->activate = true;
        if (std::find(persistent_documents_.begin(), persistent_documents_.end(), name) != persistent_documents_.end()) return nullptr;
        persistent_documents_.emplace_back(name);
        pending->target = kPersistentId;
        pending->mode = LoadMode::Additive;
    } else {
        auto loading = std::make_unique<LoadedScene>();
        loading->handle = SceneHandle{next_id_++};
        loading->name = std::string(name);
        handle = loading->handle;
        pending->target = handle.id;
        scenes_.push_back(std::move(loading));
    }
    if (open_documents_) pending->open = open_documents_(name);
    queue_.push_back(std::move(pending));
    return queue_.back().get();
}

SceneHandle SceneManager::load_async(std::string_view name, LoadMode mode, bool activate) {
    SceneHandle handle;
    Pending* pending = begin(name, mode, handle);
    if (pending == nullptr) return handle;
    if (pending->target != kPersistentId) pending->activate = activate;
    const Project* project = pending->project.get();
    Cache* cache = cache_.get();
    if (read_content_) pending->read = read_content_();
    jobs::JobDesc d;
    d.name = "scene-prepare";
    d.subsystem = "scene";
    d.background = d.top_level = true;  // reads files: never picked up by a frame that helps while it waits
    d.signal = &pending->done;
    d.fn = [pending, project, cache, request = core::LongFrames::request(name)] {
        std::unordered_set<std::string> paths;
        const PrefabLoader loader = [&](std::string_view path) {
            if (paths.emplace(path).second) pending->prefabs.emplace_back(path);
            return cache->prefabs.get(*project, path);
        };
        pending->ok = prepare(*project, loader, &cache->prefabs, pending->name, pending->open.get(), *pending->expanded, pending->issues, pending->prepared, pending->times);
        if (!pending->ok || pending->ahead->stopped()) return;
        const StageTime stage(pending->times.prepare_ns);
        pending->ahead->start(pending->project, pending->expanded);
        pending->bind = prepare_scene_files(*project, *pending->expanded, false, &pending->reads);
        pending->assets = document_asset_ids(*pending->expanded);
        if (request) count_request(*request, *pending->expanded);
        if (pending->read) pending->content = pending->read(*pending->expanded);
    };
    jobs::run(std::move(d));
    return handle;
}

std::span<const std::uint64_t> SceneManager::load_assets(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND {
    const LoadedScene* rec = scene(handle);
    if (!rec || rec->state == SceneState::Failed || rec->state == SceneState::Unloading) return {};
    if (rec->state == SceneState::Loaded) return rec->assets;
    if (deterministic_ && rec->state == SceneState::Loading) return {};
    for (const auto& p : queue_)
        if (p->target == handle.id && !p->cancelled && p->done.done() && p->ok) return p->assets;
    return {};
}

bool SceneManager::allow_activation(SceneHandle handle, bool allow) {
    for (const auto& p : queue_) {
        if (p->target != handle.id || handle.id == kPersistentId) continue;
        p->activate = allow;
        if (allow) p->held_since = -1;
        return true;
    }
    return false;
}

SceneHandle SceneManager::load(std::string_view name, LoadMode mode, std::vector<Issue>& issues) {
    const core::LoadWait held("the synchronous load of a scene; load_async (Scenes.LoadAsync) loads beside the frames");
    wait_all();
    SceneHandle handle;
    Pending* pending = begin(name, mode, handle);
    if (pending != nullptr) {
        std::unordered_set<std::string> paths;
        const PrefabLoader loader = [&](std::string_view path) {
            if (paths.emplace(path).second) pending->prefabs.emplace_back(path);
            return cache_->prefabs.get(*pending->project, path);
        };
        pending->ok = prepare(*pending->project, loader, &cache_->prefabs, pending->name, pending->open.get(), *pending->expanded, pending->issues, pending->prepared, pending->times);
        if (pending->ok) {
            const StageTime stage(pending->times.prepare_ns);
            pending->bind = prepare_scene_files(*pending->project, *pending->expanded, false);
            pending->assets = document_asset_ids(*pending->expanded);
        }
        finish(*pending);
        queue_.pop_back();
    }
    const LoadedScene* rec = scene(handle);
    if (rec == nullptr) return {};
    issues.insert(issues.end(), rec->issues.begin(), rec->issues.end());
    if (rec->state != SceneState::Failed) return handle;
    drop(handle.id);
    return {};
}

namespace {
void place_scene(ecs::World& world, std::span<const ecs::Entity> rows) {
    const SceneOrigin* origin = find_scene_origin(world);
    if (origin == nullptr || !authored_frame(origin->space, origin->frame_ecef)) return;
    const core::Vec3d from = origin->space == WorldSpace::Flat ? core::Vec3d{} : origin->frame_ecef;
    const bool moved = from.x != origin->ecef.x || from.y != origin->ecef.y || from.z != origin->ecef.z;
    const OriginMap map = moved ? origin_map(origin->space, from, origin->ecef) : OriginMap{};
    const ecs::Archetype* last = nullptr;
    std::vector<ecs::TypeId> written;
    std::vector<std::string> names;
    for (const ecs::Entity e : rows) {
        place_authored(world, e);
        if (!moved || world.has<PrefabTemplate>(e)) continue;
        // A joint to the world and other stored places follow the same map as a record read under this origin.
        const ecs::Archetype* type = world.archetype_of(e);
        if (type != last) {
            written.clear();
            for (const auto& column : type->columns()) written.push_back(column.type);
            last = type;
        }
        names.clear();
        map_places(world, e, written, world.has<ecs::Parent>(e), &map, names);
    }
}
}  // namespace

void SceneManager::finish(Pending& pending) {
    JAGE_PROFILE_ZONE("scene.sync", "scene");
    LoadedScene* rec = record(pending.target);
    if (rec == nullptr || pending.cancelled) return;
    if (!pending.ok) {
        rec->issues.insert(rec->issues.end(), pending.issues.begin(), pending.issues.end());
        if (pending.target == kPersistentId) persistent_documents_.erase(std::remove(persistent_documents_.begin(), persistent_documents_.end(), pending.name), persistent_documents_.end());
        else rec->state = SceneState::Failed;
        return;
    }
    SceneLoadTimes& times = pending.times;
    if (before_instantiate_) {
        const StageTime stage(times.bind_ns);
        before_instantiate_(*pending.project, pending.name, *pending.expanded, pending.content);
    }
    {
        const StageTime stage(times.enter_ns);
        notify_scene_entering(world_, *pending.project, pending.target, *pending.expanded, pending.ahead->take());
    }
    Instantiated inst;
    {
        const StageTime stage(times.create_ns);
        inst = instantiate(*pending.expanded, world_, pending.target);
        place_scene(world_, inst.order);
    }
    times.entities = inst.order.size();
    if (pending.bind) {
        const StageTime stage(times.close_ns);
        pending.bind(world_, inst.order);
    }
    hold(*rec, std::move(inst), pending.issues, pending.prefabs, pending.assets);
    {
        const StageTime stage(times.close_ns);
        pending.expanded.reset();
    }
    rec->times = times;
    if (rec->state == SceneState::Loading || rec->state == SceneState::Ready) rec->state = SceneState::Loaded;
    if (pending.target == kPersistentId) return;
    const SceneHandle loaded = rec->handle;
    if (pending.mode == LoadMode::Single) {
        // the new scene is active before the others go, so the role never passes through one of them
        make_active(pending.target);
        std::vector<SceneHandle> others;
        for (const auto& s : scenes_) if (!s->persistent && s->handle.id != pending.target && (s->state == SceneState::Loaded || s->state == SceneState::Failed)) others.push_back(s->handle);
        for (const SceneHandle h : others) (void)unload(h);
    } else if (active_ == 0) {
        make_active(pending.target);
    }
    emit(SceneEvent{SceneEventKind::Loaded, loaded, {}, pending.mode});
}

// What came into the world with a document, in the ledger of the scene that owns it.
void SceneManager::hold(LoadedScene& rec, Instantiated made, std::vector<Issue>& issues, std::vector<std::string>& prefabs, std::vector<std::uint64_t>& assets) {
    rec.entities.insert(rec.entities.end(), made.order.begin(), made.order.end());
    for (std::size_t i = 0; i < made.order.size() && i < made.names.size(); ++i) if (!made.names[i].empty()) rec.names[made.order[i].id()] = std::move(made.names[i]);
    rec.issues.insert(rec.issues.end(), issues.begin(), issues.end());
    rec.issues.insert(rec.issues.end(), made.issues.begin(), made.issues.end());
    if (rec.prefabs.empty()) rec.prefabs = std::move(prefabs);
    else if (!prefabs.empty()) {
        std::unordered_set<std::string> paths(rec.prefabs.begin(), rec.prefabs.end());
        for (auto& path : prefabs) if (paths.insert(path).second) rec.prefabs.push_back(std::move(path));
    }
    if (rec.assets.empty()) rec.assets = std::move(assets);
    else {
        rec.assets.insert(rec.assets.end(), assets.begin(), assets.end());
        std::sort(rec.assets.begin(), rec.assets.end());
        rec.assets.erase(std::unique(rec.assets.begin(), rec.assets.end()), rec.assets.end());
    }
}

bool SceneManager::enter(MadeScene scene) {
    if (scene.owner == kPersistentId) {
        if (std::find(persistent_documents_.begin(), persistent_documents_.end(), scene.name) != persistent_documents_.end()) return false;
        hold(*record(kPersistentId), std::move(scene.made), scene.issues, scene.prefabs, scene.assets);
        persistent_documents_.push_back(std::move(scene.name));
        return true;
    }
    if (scene.owner != kFirstId || next_id_ != kFirstId) return false;
    auto rec = std::make_unique<LoadedScene>();
    rec->handle = SceneHandle{next_id_++};
    rec->name = std::move(scene.name);
    rec->state = SceneState::Loaded;
    hold(*rec, std::move(scene.made), scene.issues, scene.prefabs, scene.assets);
    scenes_.push_back(std::move(rec));
    make_active(kFirstId);
    emit(SceneEvent{SceneEventKind::Loaded, SceneHandle{kFirstId}, {}, LoadMode::Additive});
    return true;
}

std::size_t SceneManager::sync(std::size_t max_scenes) { return sync_ready(max_scenes, deterministic_); }

std::size_t SceneManager::sync_ready(std::size_t max_scenes, bool blocking) {
    const auto ready = [&](Pending& p) {
        if (!p.ready()) return false;
        if (p.cancelled || !p.ok || blocking || p.content_done || !content_ready_) return true;
        std::string error;
        if (!content_ready_(p.content, error)) return false;
        p.content_done = true;
        if (!error.empty()) {
            p.ok = false;
            p.issues.push_back(Issue{p.name, {}, {}, {}, {}, std::move(error)});
        }
        return true;
    };
    Pending* held = nullptr;
    std::size_t done = 0;
    for (std::size_t i = 0; i < queue_.size() && done < max_scenes;) {
        Pending& next = *queue_[i];
        if (next.cancelled && !next.ready()) { ++i; continue; }  // its job ends by itself: no later load waits for it
        if (!ready(next)) break;
        if (!next.activate && !next.cancelled && next.ok) { held = &next; break; }
        const std::unique_ptr<Pending> taken = std::move(queue_[i]);
        queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(i));
        finish(*taken);
        ++done;
    }
    constexpr std::int64_t kWarnAfterNs = 5'000'000'000;
    const auto now = held ? platform::awake_ns() : 0;
    if (held && held->held_since < 0) held->held_since = now;
    for (const auto& p : queue_) {
        if (p->cancelled) continue;
        if (held && p.get() != held && !p->warned && now - std::max(p->requested, held->held_since) >= kWarnAfterNs) {
            p->warned = true;
            core::emit(core::Severity::Warning, "scene", "Scene '" + p->name + "' has waited five seconds behind '" + held->name +
                       "'. Set AllowActivation to true on the held load or unload it to let later scenes enter.");
        }
        if (p->activate || !ready(*p) || !p->ok) continue;
        if (LoadedScene* rec = record(p->target); rec != nullptr && rec->state == SceneState::Loading) rec->state = SceneState::Ready;
    }
    return done;
}

void SceneManager::poll() {
    if (!deterministic_) (void)sync();
}

void SceneManager::frame() {
    JAGE_PROFILE_ZONE("scene.frame", "scene");
    if (deterministic_) for (const auto& p : queue_) p->wait();
    (void)sync();
    std::size_t budget = unload_budget_;
    std::vector<std::uint32_t> unloading;
    for (const auto& s : scenes_) if (s->state == SceneState::Unloading) unloading.push_back(s->handle.id);
    for (const std::uint32_t id : unloading) {
        LoadedScene* rec = record(id);
        if (rec == nullptr) continue;
        const std::size_t before = rec->entities.size();
        destroy_entities(*rec, budget);
        budget -= std::min(budget, before - rec->entities.size());
        if (rec->entities.empty()) gone(*rec);
        if (budget == 0) break;
    }
    release_rows_frame_ = 0;
    if (counting_) step_release();
    else if (release_due_ && drop_unused_prefabs() != static_cast<std::size_t>(-1) && release_hooks_.candidates) {
        counting_ = std::make_unique<Counting>();
        counting_->users = AssetUsers(release_hooks_.candidates());
        step_release();
    }
    for (const auto& s : scenes_) s->progress = live_progress(*s);
}

float SceneManager::live_progress(const LoadedScene& rec) const noexcept {
    switch (rec.state) {
        case SceneState::Loaded:
        case SceneState::Failed: return 1.0f;
        case SceneState::Ready: return kPreparedProgress;
        case SceneState::Unloading: return rec.unload_total == 0 ? 1.0f : 1.0f - static_cast<float>(rec.entities.size()) / static_cast<float>(rec.unload_total);
        case SceneState::Loading: break;
    }
    for (const auto& p : queue_) if (p->target == rec.handle.id) return kPreparedProgress * p->prepared.load(std::memory_order_relaxed);
    return 0.0f;
}

float SceneManager::progress(SceneHandle handle) const noexcept {
    const LoadedScene* rec = scene(handle);
    if (rec == nullptr) return 1.0f;
    if (deterministic_ && rec->state == SceneState::Loading) return rec->progress;
    return live_progress(*rec);
}

void SceneManager::wait(SceneHandle handle) {
    std::size_t last = queue_.size();
    for (std::size_t i = 0; i < queue_.size(); ++i) if (queue_[i]->target == handle.id) last = i;
    for (std::size_t i = 0; last < queue_.size() && i <= last; ++i) queue_[i]->wait();
    sync_ready(queue_.size(), true);
}

void SceneManager::wait_all() {
    for (const auto& p : queue_) p->wait();
    sync_ready(queue_.size(), true);
}

bool SceneManager::boot(std::vector<Issue>& issues) {
    const auto opened = source_->current;
    std::vector<SceneHandle> handles;
    for (const DocumentEntry& e : opened->documents()) if ((e.kind == "scene" || e.kind == "world") && e.persistent) handles.push_back(load_async(e.name));
    for (const DocumentEntry& e : opened->documents()) if ((e.kind == "scene" || e.kind == "world") && e.boot && !e.persistent) handles.push_back(load_async(e.name));
    wait_all();
    bool ok = true;
    for (const DocumentEntry& e : opened->documents()) if ((e.kind == "scene" || e.kind == "world") && e.persistent && std::find(persistent_documents_.begin(), persistent_documents_.end(), e.name) == persistent_documents_.end()) ok = false;
    for (const SceneHandle h : handles) {
        const LoadedScene* rec = scene(h);
        if (rec == nullptr || h == persistent()) continue;
        issues.insert(issues.end(), rec->issues.begin(), rec->issues.end());
        if (rec->state == SceneState::Failed) { ok = false; drop(h.id); }
    }
    issues.insert(issues.end(), scene(persistent())->issues.begin(), scene(persistent())->issues.end());
    return ok;
}

void SceneManager::destroy_entities(LoadedScene& rec, std::size_t budget) { (void)destroy_owned(world_, rec.handle.id, rec.entities, budget); }

std::size_t destroy_owned(ecs::World& world, std::uint32_t owner, std::vector<ecs::Entity>& entities, std::size_t budget) {
    const auto foreign = [&](ecs::Entity e) { const SceneOwner* o = world.get_read<SceneOwner>(e); return world.alive(e) && (o == nullptr || o->scene != owner); };
    std::vector<ecs::Entity> owned;
    std::size_t taken = 0;
    for (; budget > 0 && !entities.empty(); --budget, ++taken) {
        const ecs::Entity e = entities.back();
        entities.pop_back();
        const SceneOwner* o = world.get_read<SceneOwner>(e);
        if (o == nullptr || o->scene != owner) continue;
        owned.push_back(e);
        std::vector<ecs::Entity> surviving_children;
        for (const schema::EntityRef ref : ecs::children_of(world, e)) {
            const ecs::Entity child = ecs::Entity::from_id(ref.id);
            if (foreign(child)) surviving_children.push_back(child);
        }
        if (!surviving_children.empty()) {
            world.remove(e, ecs::type_id<ecs::Children>());
            for (const ecs::Entity child : surviving_children) (void)ecs::detach(world, child);
        }
    }
    world.destroy_entities(std::move(owned));
    return taken;
}

void SceneManager::emit(SceneEvent event) {
    events_.push_back(event);
    if (events_.size() > 1024) events_.pop_front();
}

std::vector<SceneEvent> SceneManager::take_events() {
    std::vector<SceneEvent> out(events_.begin(), events_.end());
    events_.clear();
    return out;
}

void SceneManager::make_active(std::uint32_t id) {
    if (active_ == id) return;
    const SceneHandle previous{active_};
    active_ = id;
    set_active_scene_id(world_.id(), id);
    emit(SceneEvent{SceneEventKind::ActiveChanged, SceneHandle{id}, previous, LoadMode::Additive});
}

void SceneManager::hand_over_active(std::uint32_t leaving) {
    if (active_ != leaving) return;
    std::uint32_t next = 0;
    for (auto it = scenes_.rbegin(); it != scenes_.rend(); ++it) if (!(*it)->persistent && (*it)->handle.id != leaving && (*it)->state == SceneState::Loaded) { next = (*it)->handle.id; break; }
    make_active(next);
}

// a scene that was in play: its Unloaded event, its name kept, and a release once the frame allows it
void SceneManager::gone(LoadedScene& rec) {
    const SceneHandle h = rec.handle;
    gone_names_[h.id] = rec.name;
    if (gone_names_.size() > 256) gone_names_.erase(gone_names_.begin());
    drop(h.id);
    notify_scene_left(world_, h.id);
    emit(SceneEvent{SceneEventKind::Unloaded, h, {}, LoadMode::Additive});
    release_due_ = true;
}

bool SceneManager::unload(SceneHandle handle) {
    JAGE_PROFILE_ZONE("scene.unload", "scene");
    if (!handle.valid() || handle.id == kPersistentId) return false;
    LoadedScene* rec = record(handle.id);
    if (rec == nullptr) return false;
    if (rec->state == SceneState::Loading || rec->state == SceneState::Ready) {
        // a load that never came in ends as failed, so whoever waits for it learns it
        for (const auto& p : queue_) if (p->target == handle.id) p->cancel();
        rec->state = SceneState::Failed;
        rec->issues.push_back(Issue{std::string(project().folder()), "", "", "", "", "unloaded before it came in"});
        return true;
    }
    const bool in_play = rec->state == SceneState::Loaded || rec->state == SceneState::Unloading;
    destroy_entities(*rec);
    hand_over_active(handle.id);
    if (in_play) gone(*rec);
    else drop(handle.id);
    if (release_due_) (void)release_unused();
    return true;
}

bool SceneManager::unload_async(SceneHandle handle) {
    if (!handle.valid() || handle.id == kPersistentId) return false;
    LoadedScene* rec = record(handle.id);
    if (rec == nullptr) return false;
    if (rec->state == SceneState::Unloading) return true;
    if (rec->state != SceneState::Loaded) return unload(handle);
    rec->state = SceneState::Unloading;
    rec->unload_total = rec->entities.size();
    for (const ecs::Entity e : rec->entities) {
        const SceneOwner* o = world_.get_read<SceneOwner>(e);
        if (o == nullptr || o->scene != handle.id || !world_.alive(e) || !world_.enabled(e)) continue;
        world_.set_enabled(e, false);
        rec->unload_disabled.insert(e.id());
    }
    hand_over_active(handle.id);
    return true;
}

// the cached prefab documents no scene expanded: their count, or -1 while a preparation runs (the next frame does it)
std::size_t SceneManager::drop_unused_prefabs() {
    for (const auto& p : queue_) if (!p->done.done()) { release_due_ = true; return static_cast<std::size_t>(-1); }
    release_due_ = false;
    std::set<std::string, std::less<>> used;
    for (const auto& s : scenes_) used.insert(s->prefabs.begin(), s->prefabs.end());
    for (const auto& p : queue_) used.insert(p->prefabs.begin(), p->prefabs.end());
    last_released_.clear();
    const std::size_t n = cache_->prefabs.drop_unused(used, last_released_);
    if (release_hooks_.trim_templates) release_hooks_.trim_templates(used);
    released_ += n;
    return n;
}

std::size_t SceneManager::release_unused() {
    const std::size_t n = drop_unused_prefabs();
    if (n == static_cast<std::size_t>(-1)) return 0;
    counting_.reset();
    if (release_hooks_.candidates && release_hooks_.finish) {
        AssetUsers users(release_hooks_.candidates());
        count_asset_users(users);
        release_rows_frame_ = users.rows;
        release_hooks_.finish(users);
    }
    return n;
}

// one frame's share of the world walk; the documents counted and the release finished once it is done
void SceneManager::step_release() {
    JAGE_PROFILE_ZONE("scene.release-count", "scene");
    Counting& c = *counting_;
    const std::uint64_t before = c.users.rows;
    scene::count_asset_users(world_, c.users, c.walk, release_budget_);
    release_rows_frame_ = c.users.rows - before;
    core::counter("release-rows", "scene", static_cast<std::int64_t>(release_rows_frame_));
    if (!c.walk.done) return;
    // a load still preparing names assets no count can see yet: the end recount waits for it
    for (const auto& p : queue_) if (!p->done.done()) { c.walk.done = false; return; }
    const std::unique_ptr<Counting> done = std::move(counting_);
    count_document_users(done->users);
    if (release_hooks_.finish) release_hooks_.finish(done->users);
}

void SceneManager::count_asset_users(AssetUsers& users) const {
    JAGE_PROFILE_ZONE("scene.asset-users", "scene");
    if (users.empty()) return;
    scene::count_asset_users(world_, users);
    count_document_users(users);
}

void SceneManager::count_document_users(AssetUsers& users) const {
    if (users.empty()) return;
    // an asset a loaded scene's document names stays while the scene is loaded, and so do the scene's own far-field proxies
    for (const auto& s : scenes_) {
        if (s->state == SceneState::Unloading || s->state == SceneState::Failed) continue;
        users.add(s->assets);
        if (!s->persistent) users.add(scene_asset_id(s->name));
    }
    for (const std::string& d : persistent_documents_) users.add(scene_asset_id(d));
    for (const auto& p : queue_) if (p->done.done() && p->ok && !p->cancelled) { users.add(p->assets); users.add(scene_asset_id(p->name)); }
    std::vector<std::uint64_t> held;
    cache_->prefabs.add_assets(held);
    users.add(held);
}

bool SceneManager::set_active(SceneHandle handle) {
    const LoadedScene* rec = scene(handle);
    if (rec == nullptr || rec->persistent || rec->state != SceneState::Loaded) return false;
    make_active(handle.id);
    return true;
}

std::string_view SceneManager::scene_name(SceneHandle handle) const noexcept JAGE_LIFETIMEBOUND {
    if (const LoadedScene* rec = scene(handle)) return rec->name;
    const auto it = gone_names_.find(handle.id);
    return it != gone_names_.end() ? std::string_view(it->second) : std::string_view();
}

std::string_view SceneManager::name_of(ecs::Entity entity) const noexcept JAGE_LIFETIMEBOUND {
    const LoadedScene* rec = scene(owner_of(entity));
    if (rec == nullptr) return {};
    const auto it = rec->names.find(entity.id());
    return it != rec->names.end() ? std::string_view(it->second) : std::string_view();
}

void SceneManager::forget_prefabs() {
    cache_->prefabs.clear();
}

bool SceneManager::adopt(ecs::Entity entity, SceneHandle handle) {
    LoadedScene* rec = record(handle.id);
    if (rec == nullptr || rec->state != SceneState::Loaded || !world_.alive(entity)) return false;
    if (SceneOwner* o = world_.get<SceneOwner>(entity)) {
        if (o->scene == handle.id) return true;
        if (LoadedScene* old = record(o->scene)) {
            const std::size_t before = old->entities.size();
            old->entities.erase(std::remove(old->entities.begin(), old->entities.end(), entity), old->entities.end());
            if (old->state == SceneState::Unloading) {
                old->unload_total -= std::min(old->unload_total, before - old->entities.size());
                if (old->unload_disabled.erase(entity.id()) != 0) world_.set_enabled(entity, true);
            }
        }
        o->scene = handle.id;
    } else {
        if (!world_.add(entity, ecs::type_id<SceneOwner>())) return false;
        world_.get<SceneOwner>(entity)->scene = handle.id;
    }
    rec->entities.push_back(entity);
    return true;
}

bool SceneManager::keep_across_loads(ecs::Entity entity) {
    if (!world_.alive(entity)) return false;
    std::vector<ecs::Entity> tree{entity};
    for (std::size_t i = 0; i < tree.size(); ++i)
        if (world_.has<ecs::Children>(tree[i])) for (const schema::EntityRef c : ecs::children_of(world_, tree[i])) tree.push_back(ecs::Entity::from_id(c.id));
    bool ok = true;
    for (const ecs::Entity e : tree) ok = adopt(e, persistent()) && ok;
    return ok;
}

}  // namespace jage::scene
