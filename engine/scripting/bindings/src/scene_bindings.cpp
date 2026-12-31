#include "jage/scripting/presentation.hpp"
// The scene service: the scene flow of chapter 11 per world (SceneManager of the bound project).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <cstdlib>
#include <vector>

#include "internal.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/water/dry.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting::bindings::detail {

struct ProjectRead {
    std::shared_ptr<scene::Project> project;
    std::unordered_map<std::string_view, const scene::DocumentEntry*> documents;
    std::uint64_t revision = 0;
    platform::FileIdentity identity;
    std::string error;
    std::atomic<bool> done{false};

    void open(const std::shared_ptr<const platform::ResolvedRoot>& root, const scene::LeftOutFiles& omitted) {
        auto opened = std::make_shared<scene::Project>();
        if (!opened->open(root, error)) return;
        omitted.take_from(*opened);
        documents.reserve(opened->documents().size());
        for (const auto& entry : opened->documents()) documents.emplace(entry.name, &entry);
        project = std::move(opened);
    }
};

struct RunProject {
    std::shared_ptr<scene::detail::ProjectSource> source = std::make_shared<scene::detail::ProjectSource>();
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<scene::detail::ProjectRevision> revision;
    platform::MountWatch mount;
    std::uint64_t opened_at = 0;
    std::shared_ptr<ProjectRead> opening, check;
    std::unordered_map<std::string_view, const scene::DocumentEntry*> documents;
    std::shared_ptr<const scene::LeftOutFiles> omitted = std::make_shared<const scene::LeftOutFiles>(scene::left_out_files());
    platform::FileIdentity identity;
    std::string file;
    std::int64_t next_check = 0;
    std::set<std::uint32_t> refused;  // prefab handles this opened project does not list
    std::set<std::string> told;       // what it said about prefabs that did not load

    RunProject() {
        const std::string folder = project_folder();
        root = host().project_root;
        if (!root) root = std::make_shared<const platform::ResolvedRoot>(folder);
        revision = scene::detail::watch_project_file(folder);
        if (!platform::read_only_root(folder).empty()) {
            mount = platform::watch_mount(folder, [signal = revision] { signal->fetch_add(1, std::memory_order_release); });
        } else file = platform::join(folder, "project.json");
    }

    void publish(ProjectRead& read, std::uint64_t version) {
        documents = std::move(read.documents);
        source->current = std::move(read.project);
        identity = read.identity;
        opened_at = version;
        check.reset();
        refused.clear();
        told.clear();
    }

    const scene::DocumentEntry* document(std::string_view name) const {
        const auto it = documents.find(name);
        if (it != documents.end()) return it->second;
        return file.empty() ? source->current->document(name) : nullptr;
    }

    void poll() {
        if (file.empty() || !source->current || opening || !(host().editor || host().development)) return;
        const auto version = revision->load(std::memory_order_acquire);
        if (version != opened_at) return;
        if (check) {
            if (!check->done.load(std::memory_order_acquire)) return;
            if (check->project) publish(*check, version);
            else check.reset();
        }
        const auto now = core::now();
        if (now < next_check || !jobs::started()) return;
        next_check = now + 500'000'000;
        JAGE_PROFILE_ZONE("scene.project.schedule-check", "scene");
        check = std::make_shared<ProjectRead>();
        jobs::JobDesc job;
        job.name = "project-file-check";
        job.subsystem = "script-scene";
        job.background = job.top_level = true;
        job.fn = [read = check, path = file, before = identity, from = root, left = omitted] {
            if (platform::file_identity(path, read->identity) && before != read->identity) read->open(from, *left);
            read->done.store(true, std::memory_order_release);
        };
        jobs::run(std::move(job));
    }
};

// Only the request and its root cross the unlocked open. Look up world and service state after publication.
std::shared_ptr<scene::Project> run_project(std::string& error) {
    auto& active = host().run;
    if (!active) active = std::make_shared<RunProject>();
    const auto& revision = *active->revision;
    if (active->source->current && active->opened_at == revision.load(std::memory_order_acquire)) return active->source->current;
    const auto run = active;
    for (;;) {
        const auto version = revision.load(std::memory_order_acquire);
        if (run->source->current && run->opened_at == version) return run->source->current;
        const bool start = !run->opening;
        if (start) {
            run->opening = std::make_shared<ProjectRead>();
            run->opening->revision = version;
        }
        const auto read = run->opening;
        const bool watch = host().editor || host().development;
        const auto depth = ServicesMutex::held_here();
        for (std::uint32_t i = 0; i < depth; ++i) services_mutex().unlock();
        if (start) {
            if (watch && !run->file.empty()) (void)platform::file_identity(run->file, read->identity);
            read->open(run->root, *run->omitted);
            read->done.store(true, std::memory_order_release);
            read->done.notify_all();
        } else if (!read->done.load(std::memory_order_acquire)) {
            const core::LoadWait wait("the running project", run->root->as_given());
            read->done.wait(false, std::memory_order_acquire);
        }
        if (depth != 0 && !services_mutex().try_lock()) {
            const core::LoadWait wait("publishing the running project", run->root->as_given());
            services_mutex().lock();
        }
        for (std::uint32_t i = 1; i < depth; ++i) services_mutex().lock();
        if (active != run) { error = "the bound project changed"; return {}; }
        if (run->opening != read) continue;
        run->opening.reset();
        if (read->revision != revision.load(std::memory_order_acquire)) continue;
        if (!read->project) { error = read->error; return {}; }
        run->publish(*read, read->revision);
        return run->source->current;
    }
}

namespace {

struct SceneContent {
    std::vector<physics::ColliderMesh> colliders;
    bool colliders_read = false, bound = false;
    std::shared_ptr<const renderer::StreamedAssets::ScenePlan> plan;
    std::shared_ptr<renderer::StreamedAssets::SceneBind> bind;
    std::vector<std::shared_ptr<const void>> effects;
};

struct Placement {
    assets::Database* database = nullptr;
    assets::detail::ImportWait imports;
    std::vector<std::uint64_t> models;
    scene::Document document;
    std::map<scene::LocalId, scene::Transform> original;
    std::map<std::uint64_t, scene::LocalId> copies;
};
struct Placements {
    std::mutex mutex;
    std::map<JageWorld*, std::vector<Placement>> worlds;
    std::atomic<bool> active{false};
};
Placements& placements() {
    static auto* p = new Placements;
    return *p;
}

void track_copy(ecs::World& world, ecs::Entity source, ecs::Entity copy) {
    auto& p = placements();
    if (!p.active.load()) return;
    const std::lock_guard lock(p.mutex);
    const auto at = p.worlds.find(handle(world));
    if (at == p.worlds.end()) return;
    for (auto& pending : at->second)
        if (const auto it = pending.copies.find(source.id()); it != pending.copies.end()) pending.copies.emplace(copy.id(), it->second);
}

void drop_placements(JageWorld* world) {
    auto& p = placements();
    const std::lock_guard lock(p.mutex);
    if (world) p.worlds.erase(world);
    else p.worlds.clear();
    p.active.store(!p.worlds.empty());
}

void finish_placements() {
    auto& p = placements();
    if (!p.active.load()) return;
    const std::lock_guard lock(p.mutex);
    const auto* type = schema::find_type("Transform");
    for (auto& [world, requests] : p.worlds) {
        auto& w = world_of(world);
        std::erase_if(requests, [&](Placement& pending) {
            if (pending.database != host().assets) return true;
            if (!pending.imports.ready()) return false;
            finish_prefab_models(pending.document, pending.models);
            for (const auto& [id, local] : pending.copies) {
                const auto e = ecs::Entity::from_id(id);
                const auto* node = pending.document.find(local);
                if (!type || !node || !w.alive(e) || !node->components.contains("Transform")) continue;
                auto* pose = w.get<scene::Transform>(e);
                if (!pose) continue;
                std::vector<schema::Issue> issues;
                scene::Transform next;
                if (!schema::from_json(*type, node->components.at("Transform"), &next, issues)) continue;
                const auto& old = pending.original.at(local);
                const auto unchanged = [](const auto& a, const auto& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
                if (unchanged(pose->position, old.position)) pose->position = next.position;
                if (unchanged(pose->scale, old.scale)) pose->scale = next.scale;
                if (unchanged(pose->rotation, old.rotation) && pose->rotation.w == old.rotation.w) pose->rotation = next.rotation;
            }
            return true;
        });
    }
    std::erase_if(p.worlds, [](const auto& entry) { return entry.second.empty(); });
    p.active.store(!p.worlds.empty());
}

struct PendingDraw {
    JageWorld* world;
    assets::Database* database;
    renderer::Renderer* renderer;
    assets::detail::ImportWait imports;
    scene::Document document;
    std::string name;
    bool prefab;
};
std::vector<PendingDraw>& pending_draws() {
    static auto* draws = new std::vector<PendingDraw>;
    return *draws;
}

bool draw_document(const scene::Project& project, const scene::Document& doc, std::string_view name, bool prefab) {
    if (prefab) return render_bind_document(project, doc, "prefab " + std::string(name), nullptr);
    renderer::DrawBindings draws;
    if (!render_bind_document(project, doc, "scene " + std::string(name), &render_settings_bound(), &draws)) return false;
    if (host().on_scene_bound && !name.empty()) host().on_scene_bound(name, draws, host().on_scene_bound_user);
    return true;
}

// false when nothing is bound yet: without a renderer, or while a model still imports
bool request_draw(JageWorld* world, const scene::Project& project, const scene::Document& doc, std::string_view name, bool prefab) {
    if (!host().built_project && host().renderer && core::on_frame_thread()) {
        assets::detail::ImportWait imports;
        {
            const assets::detail::ImportWait::Watch watch(imports);
            request_document_models(project, doc);
        }
        if (imports.requested()) {
            pending_draws().push_back({world, host().assets, host().renderer, std::move(imports), doc.copy(), std::string(name), prefab});
            return false;
        }
    }
    std::optional<core::LoadWait> held;
    if (prefab) held.emplace("a prefab's meshes and materials", name);
    return draw_document(project, doc, name, prefab);
}

void finish_draws() {
    auto& draws = pending_draws();
    if (draws.empty()) return;
    std::vector<PendingDraw> ready;
    std::erase_if(draws, [&](PendingDraw& draw) {
        if (draw.database != host().assets || draw.renderer != host().renderer) return true;
        if (!draw.imports.ready()) return false;
        ready.push_back(std::move(draw));
        return true;
    });
    if (ready.empty()) return;
    std::string error;
    const auto project = run_project(error);
    if (!project) return;
    for (const auto& draw : ready) {
        if (draw.database == host().assets && draw.renderer == host().renderer)
            (void)draw_document(*project, draw.document, draw.name, draw.prefab);
    }
}

struct Flow {
    std::unique_ptr<scene::SceneManager> manager;
    std::set<std::string, std::less<>> worlds, chunk_worlds;
    std::map<std::string, SceneContent> starts;
    std::string failure;  // why the last load returned no scene
    std::set<std::uint64_t> collider_meshes;  // bound to physics by this flow's loads
    std::map<std::uint32_t, bool> screen_loads;  // loads that asked for the loading screen, and whether a frame was told so
    std::vector<scene::SceneEvent> events;        // taken from the manager, not yet read through scene_events
    std::map<std::uint32_t, std::uint32_t> frame_polls;  // same-frame polls per in-flight load, reset in scenes_frame
    std::set<std::uint32_t> poll_warned;                 // loads that already warned about same-frame polling
};

constexpr std::uint32_t kSameFrameLoadPollWarnLimit = 64;

std::uint64_t g_last_release_rows = 0;  // entity rows the last release's count visited

void trim_templates(JageWorld* world, const std::set<std::string, std::less<>>& used);
std::vector<std::uint64_t> release_candidates();
ReleasedAssets finish_release(JageWorld* counted_flow, scene::AssetUsers& users);

std::map<JageWorld*, Flow>& flows() {
    static auto* f = new std::map<JageWorld*, Flow>();
    return *f;
}

Flow* flow(JageWorld* world, bool create) {
    if (world == nullptr) return nullptr;
    std::string error;
    const auto opened = create ? run_project(error) : nullptr;
    auto& all = flows();
    auto it = all.find(world);
    // on a fixed clock (scripting::set_fixed_clock) a load comes in at the frame after its request
    if (it != all.end() && (!create || it->second.manager)) {
        if (create && !opened) { it->second.failure = error; return nullptr; }
        if (it->second.manager) it->second.manager->set_deterministic(scripting::fixed_clock());
        return &it->second;
    }
    if (!create) return nullptr;
    keep_world(world_of(world));
    Flow& f = all[world];
    if (!opened) {
        f.failure = "no project at " + project_folder() + ": " + error;
        return &f;
    }
    const auto source = host().run->source;
    f.failure.clear();
    f.manager = std::make_unique<scene::SceneManager>(world_of(world), source);
    f.manager->set_deterministic(scripting::fixed_clock());
    // Intact meshes bind before the entities exist. An importing collider holds physics until its reader ends.
    f.manager->set_before_instantiate([&f, world](scene::Project& project, std::string_view scene_name, const scene::Document& expanded, const std::shared_ptr<void>& content) {
        if (expanded.kind() == scene::DocumentKind::World) f.worlds.emplace(scene_name);
        if (expanded.kind() == scene::DocumentKind::Chunk) {
            std::string_view key;
            if (const auto* parent = project.world_of_chunk(scene_name, key)) f.chunk_worlds.insert(parent->name);
        }
        std::vector<std::string> issues;
        constexpr auto owner = physics::MeshOwner::Scenes;
        auto* prepared = static_cast<SceneContent*>(content.get());
        if (prepared != nullptr && prepared->colliders_read) {
            (void)physics::bind_collider_meshes(prepared->colliders, f.collider_meshes, issues, owner);
        } else {
            (void)(host().assets != nullptr ? physics::bind_document_meshes(*host().assets, expanded, f.collider_meshes, issues, owner) : physics::bind_document_meshes(project, expanded, f.collider_meshes, issues, owner));
        }
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "script-scene", "scene " + std::string(scene_name) + ": " + i);
        if (host().renderer && host().renderer->coarse_loading() && host().on_scene_bound &&
            !host().prefab_streamer && !scene_name.empty() && !core::on_frame_thread()) {
            auto& start = f.starts[std::string(scene_name)];
            start.plan = prepared && prepared->plan ? prepared->plan : renderer::StreamedAssets::prepare_scene(project, expanded);
            renderer::DrawBindings draws;
            host().on_scene_bound(scene_name, draws, host().on_scene_bound_user);
            return;
        }
        if (prepared != nullptr && prepared->bound) {
            if (host().renderer == nullptr) return;
            renderer::DrawBindings draws;
            draws.loaded = prepared->plan && !prepared->plan->ids.empty();
            if (host().on_scene_bound != nullptr && !scene_name.empty()) host().on_scene_bound(scene_name, draws, host().on_scene_bound_user);
            return;
        }
        // a strict spawn finds its particle assets also while a model imports (manual 31, "Particle assets")
        if (request_draw(world, project, expanded, scene_name, false)) return;
        if (std::string why; !vfx_bind_document(expanded, why)) core::emit(core::Severity::Warning, "script-scene", "scene " + std::string(scene_name) + ": " + why);
    });
    f.manager->set_content_reader([&f, source]() -> scene::SceneManager::ContentReader {
        const bool real_time = !scripting::fixed_clock(), headless = host().renderer == nullptr;
        return [project = source->current, bound = f.collider_meshes, real_time, headless](const scene::Document& expanded) -> std::shared_ptr<void> {
            std::vector<std::uint64_t> skins;
            for (const scene::LocalId id : expanded.all()) {
                const scene::Entity* e = expanded.find(id);
                if (e == nullptr || !e->components.contains("SkinnedMesh")) continue;
                const auto drawn = e->components.find("MeshRenderer");
                const core::json::Value* mesh = drawn != e->components.end() ? drawn->second.find("mesh") : nullptr;
                if (mesh != nullptr && mesh->type() == core::json::Type::String) skins.push_back(std::strtoull(mesh->as_string().c_str(), nullptr, 16));
            }
            animation::read_ahead(scene::document_asset_ids(expanded), skins);
            auto read = std::make_shared<SceneContent>();
            read->colliders_read = physics::read_document_meshes(*project, expanded, bound, read->colliders);
            if (real_time && !headless) read->plan = renderer::StreamedAssets::prepare_scene(*project, expanded);
            if (real_time && headless) {
                read->bound = true;
                const auto extra = renderer::extra_document(expanded, true, true);
                if (!extra->all().empty()) {
                    assets::Database db(project->resolved_root());
                    if (db.open()) for (const auto& sink : renderer::document_sinks_beside()) {
                        std::vector<renderer::SinkDocument> emitters;
                        std::string why;
                        if (!sink.read(db, *extra, emitters, {}, read->effects, why)) core::emit(core::Severity::Warning, "script-scene", why);
                    }
                }
            }
            return read;
        };
    }, [](const std::shared_ptr<void>& content, std::string& error) {
        auto& read = *static_cast<SceneContent*>(content.get());
        if (!read.colliders_read) { error = "the scene collider database did not open"; return true; }
        if (!read.plan) return true;
        if (host().renderer) {
            auto* streamer = host().prefab_streamer;
            if (!streamer && host().renderer->awaiter_follows()) return false;
            if (streamer) {
                if (streamer->scene_pending(read.bind)) return false;
                gate();
                if (!streamer->poll_scene(*read.plan, read.bind, render_settings_bound(), error)) return false;
            } else if (!core::on_frame_thread()) return true;
            else if (read.plan->extra || !read.plan->ids.empty()) {
                error = "the scene needs a running asset streamer";
                return true;
            }
        }
        read.bound = true;
        return true;
    });
    // what an unload or a Single load left unused goes after the flow's own release (manual 11, "Releasing assets")
    scene::SceneManager::ReleaseHooks hooks;
    hooks.trim_templates = [world](const auto& used) { trim_templates(world, used); };
    hooks.candidates = &release_candidates;
    hooks.finish = [world](scene::AssetUsers& users) { (void)finish_release(world, users); };
    f.manager->set_release_hooks(std::move(hooks));
    return &f;
}

std::uint32_t load_queued(JageWorld* world, const char* name, std::uint32_t n, std::int32_t single, bool activate) {
    Flow* f = flow(world, true);
    if (f == nullptr || !f->manager) return 0;
    const auto& project = f->manager->project();
    std::string_view key;
    if (project.document(view(name, n)) == nullptr && project.world_of_chunk(view(name, n), key) == nullptr) {
        f->failure = scene::missing_scene_text(project_folder(), view(name, n), scene::loaded_project_host());
        return 0;
    }
    return f->manager->load_async(view(name, n), single != 0 ? scene::LoadMode::Single : scene::LoadMode::Additive, activate).id;
}
std::uint32_t load(JageWorld* world, const char* name, std::uint32_t n, std::int32_t single, std::int32_t async) {
    if (async != 0) return load_queued(world, name, n, single, true);
    Flow* f = flow(world, true);
    if (f == nullptr || !f->manager) return 0;
    const scene::LoadMode mode = single != 0 ? scene::LoadMode::Single : scene::LoadMode::Additive;
    std::vector<scene::Issue> issues;
    const scene::SceneHandle h = f->manager->load(view(name, n), mode, issues);
    if (!h.valid()) {
        f->failure = !f->manager->project().loadable(view(name, n)) ? scene::missing_scene_text(project_folder(), view(name, n), scene::loaded_project_host()) + "\n" : std::string();
        for (const scene::Issue& i : issues) f->failure += i.text() + "\n";
    }
    return h.id;
}
std::uint32_t load_held(JageWorld* world, const char* name, std::uint32_t n, std::int32_t single) { return load_queued(world, name, n, single, false); }
std::int32_t allow_activation(JageWorld* world, std::uint32_t id, std::int32_t allow) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager && f->manager->allow_activation(scene::SceneHandle{id}, allow != 0) ? 1 : 0;
}
float progress(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager ? f->manager->progress(scene::SceneHandle{id}) : 1.0f;
}
std::int32_t unload_async(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager && f->manager->unload_async(scene::SceneHandle{id}) ? 1 : 0;
}
std::int32_t keep_across_loads(JageWorld* world, std::uint64_t entity) {
    Flow* f = flow(world, true);
    return f != nullptr && f->manager && f->manager->keep_across_loads(ecs::Entity::from_id(entity)) ? 1 : 0;
}
// four words an event: kind, scene, previous scene, mode; what does not fit stays for the next call
std::uint32_t events(JageWorld* world, std::uint32_t* out, std::uint32_t capacity) {
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return 0;
    std::vector<scene::SceneEvent>& held = f->events;
    for (const scene::SceneEvent& e : f->manager->take_events()) held.push_back(e);
    const std::size_t n = std::min<std::size_t>(held.size(), capacity / 4);
    for (std::size_t i = 0; i < n && out != nullptr; ++i) {
        const scene::SceneEvent& e = held[i];
        out[i * 4 + 0] = e.kind == scene::SceneEventKind::Loaded ? JAGE_SCENE_EVENT_LOADED : e.kind == scene::SceneEventKind::Unloaded ? JAGE_SCENE_EVENT_UNLOADED : JAGE_SCENE_EVENT_ACTIVE_CHANGED;
        out[i * 4 + 1] = e.scene.id;
        out[i * 4 + 2] = e.previous.id;
        out[i * 4 + 3] = e.mode == scene::LoadMode::Single ? 1u : 0u;
    }
    if (out == nullptr) return static_cast<std::uint32_t>(held.size());
    held.erase(held.begin(), held.begin() + static_cast<std::ptrdiff_t>(n));
    return static_cast<std::uint32_t>(n);
}
std::uint32_t state(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return JAGE_SCENE_NONE;
    f->manager->poll();
    const scene::LoadedScene* s = f->manager->scene(scene::SceneHandle{id});
    if (s == nullptr) return JAGE_SCENE_NONE;
    if (s->state == scene::SceneState::Loading || s->state == scene::SceneState::Ready) {
        if (is_development_build() && !f->poll_warned.contains(id)) {
            const std::uint32_t polls = ++f->frame_polls[id];
            if (polls > kSameFrameLoadPollWarnLimit) {
                f->poll_warned.insert(id);
                core::emit(core::Severity::Warning, "script-scene",
                    "scene '" + s->name + "' load (id " + std::to_string(id) + ") polled IsDone more than "
                    + std::to_string(kSameFrameLoadPollWarnLimit)
                    + " times within one frame: an async scene load completes only as frames run; await the SceneLoad or poll IsDone across frames (manual 11)");
            }
        }
    } else {
        f->frame_polls.erase(id);
    }
    switch (s->state) {
        case scene::SceneState::Loading: return JAGE_SCENE_LOADING;
        case scene::SceneState::Loaded: return JAGE_SCENE_LOADED;
        case scene::SceneState::Failed: return JAGE_SCENE_FAILED;
        case scene::SceneState::Ready: return JAGE_SCENE_READY;
        case scene::SceneState::Unloading: return JAGE_SCENE_UNLOADING;
    }
    return JAGE_SCENE_NONE;
}
void load_screen(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    if (f != nullptr && f->manager && f->manager->scene(scene::SceneHandle{id}) != nullptr) f->screen_loads.emplace(id, false);
}
std::uint32_t active(JageWorld* world) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager ? f->manager->active().id : 0;
}
std::int32_t set_active(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager && f->manager->set_active(scene::SceneHandle{id}) ? 1 : 0;
}
std::int32_t unload(JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    return f != nullptr && f->manager && f->manager->unload(scene::SceneHandle{id}) ? 1 : 0;
}
std::uint32_t name(scripting::TextOutput out, JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return 0;
    return copy_out(f->manager->scene_name(scene::SceneHandle{id}), out);
}
std::uint32_t issues(scripting::TextOutput out, JageWorld* world, std::uint32_t id) {
    Flow* f = flow(world, id == 0);
    if (f == nullptr) return 0;
    if (id == 0) return copy_out(f->failure, out);
    if (!f->manager) return 0;
    const scene::LoadedScene* s = f->manager->scene(scene::SceneHandle{id});
    if (s == nullptr) return 0;
    std::string text;
    for (const scene::Issue& i : s->issues) text += i.text() + "\n";
    return copy_out(text, out);
}
std::uint32_t list(JageWorld* world, std::uint32_t* out, std::uint32_t cap) {
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return 0;
    const std::vector<scene::SceneHandle> all = f->manager->scenes();
    for (std::size_t i = 0; i < all.size() && i < cap; ++i) if (out != nullptr) out[i] = all[i].id;
    return static_cast<std::uint32_t>(all.size());
}
std::int32_t adopt(JageWorld* world, std::uint64_t entity, std::uint32_t id) {
    Flow* f = flow(world, true);
    return f != nullptr && f->manager && f->manager->adopt(ecs::Entity::from_id(entity), scene::SceneHandle{id}) ? 1 : 0;
}

std::uint32_t entity_name(scripting::TextOutput out, JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (const auto* n = world_of(world).get_read<scene::EntityName>(e); n != nullptr && n->name.hash != 0) return copy_out(schema::intern_text(n->name), out);
    Flow* f = flow(world, false);
    return f != nullptr && f->manager ? copy_out(f->manager->name_of(e), out) : 0;
}

std::uint32_t scene_load_assets_snapshot(JageWorld* world, std::uint32_t id, void** data) {
    Flow* f = flow(world, false);
    const auto ids = f && f->manager ? f->manager->load_assets(scene::SceneHandle{id}) : std::span<const std::uint64_t>{};
    return static_cast<std::uint32_t>(owned_array<std::uint64_t>(ids, data));
}
std::uint32_t scene_list_snapshot(JageWorld* world, void** data) {
    Flow* f = flow(world, false);
    std::vector<std::uint32_t> ids;
    if (f != nullptr && f->manager)
        for (const scene::SceneHandle h : f->manager->scenes()) ids.push_back(h.id);
    return static_cast<std::uint32_t>(owned_array<std::uint32_t>(ids, data));
}

}  // namespace

void poll_start_scenes(renderer::StreamedAssets& stream) {
    for (auto& pair : flows()) {
        auto& flow = pair.second;
        std::erase_if(flow.starts, [&](const auto& entry) {
            auto& load = flow.starts.at(entry.first);
            if (stream.scene_pending(load.bind)) return false;
            gate();
            std::string error;
            if (!stream.poll_scene(*load.plan, load.bind, render_settings_bound(), error)) return false;
            if (!error.empty()) core::emit(core::Severity::Warning, "script-scene", error);
            return true;
        });
    }
}

bool scenes_pending() noexcept {
    for (const auto& entry : flows()) if (entry.second.manager && entry.second.manager->pending() != 0) return true;
    return false;
}

bool scene_detail_ready(JageWorld* world, std::uint32_t id, bool whole) {
    auto* f = flow(world, false);
    const scene::SceneHandle handle{id};
    const auto* row = f && f->manager ? f->manager->scene(handle) : nullptr;
    if (!row || row->state == scene::SceneState::Failed || row->state == scene::SceneState::Unloading) return true;
    if (auto it = f->starts.find(row->name); it != f->starts.end())
        return host().prefab_streamer && host().prefab_streamer->ready(it->second.bind, whole ? renderer::LoadDetail::Whole : renderer::LoadDetail::Coarse);
    if (row->state == scene::SceneState::Loading) return false;
    return !whole || !host().prefab_streamer || host().prefab_streamer->ready(f->manager->load_assets(handle), renderer::LoadDetail::Whole);
}

bool scenes_waiting_loads() noexcept { return scripting::fixed_clock(); }

bool scenes_screen_requested() noexcept {
    for (const auto& entry : flows()) if (!entry.second.screen_loads.empty()) return true;
    return false;
}

bool scenes_screen_loads() {
    bool any = false;
    for (auto& [world, f] : flows()) {
        if (!f.manager) { f.screen_loads.clear(); continue; }
        // in flight, or not shown yet: a load that ends at once still gets the screen it asked for, for one frame's word
        std::erase_if(f.screen_loads, [&](const std::pair<const std::uint32_t, bool>& load) {
            const scene::LoadedScene* s = f.manager->scene(scene::SceneHandle{load.first});
            return load.second && (s == nullptr || (s->state != scene::SceneState::Loading && s->state != scene::SceneState::Ready));
        });
        any = any || !f.screen_loads.empty();
        for (auto& [id, told] : f.screen_loads) told = true;
    }
    return any;
}

float scenes_screen_progress() {
    float least = -1;
    for (auto& [world, f] : flows()) {
        if (!f.manager) continue;
        for (const auto& [id, told] : f.screen_loads) {
            const scene::LoadedScene* s = f.manager->scene(scene::SceneHandle{id});
            if (s == nullptr || (s->state != scene::SceneState::Loading && s->state != scene::SceneState::Ready)) continue;
            const float p = f.manager->progress(scene::SceneHandle{id});
            least = least < 0 ? p : std::min(least, p);
        }
    }
    return least;
}

void scenes_frame() {
    if (host().run) host().run->poll();
    if (host().prefab_streamer) poll_start_scenes(*host().prefab_streamer);
    if (!host().built_project) {
        finish_placements();
        finish_draws();
    }
    for (auto& [world, f] : flows()) {
        f.frame_polls.clear();
        if (!f.manager) continue;
        f.manager->set_deterministic(scripting::fixed_clock());
        f.manager->frame();
    }
}

void scenes_reset() { drop_placements(nullptr); pending_draws().clear(); flows().clear(); }

bool scenes_boot(JageWorld* world, std::string_view only, std::vector<std::string>& issues) {
    Flow* f = flow(world, true);
    if (f == nullptr || !f->manager) {
        issues.push_back(f != nullptr ? f->failure : std::string("no world"));
        return false;
    }
    std::vector<scene::Issue> found;
    bool ok = true;
    if (only.empty()) {
        ok = f->manager->boot(found);
    } else {
        // the persistent scope as at boot, then the one scene instead of the boot list
        const auto project = host().run->source->current;
        for (const scene::DocumentEntry& d : project->documents())
            if (d.persistent && d.kind == "scene") ok = f->manager->load(d.name, scene::LoadMode::Additive, found).valid() && ok;
        const scene::SceneHandle h = f->manager->load(only, scene::LoadMode::Additive, found);
        ok = h.valid() && ok;
        if (h.valid()) (void)f->manager->set_active(h);
    }
    for (const scene::Issue& i : found) issues.push_back(i.text());
    return ok;
}

bool scenes_enter(JageWorld* world, std::vector<scene::MadeScene> scenes, OpenDocuments open, std::string& error) {
    Flow* f = flow(world, true);
    if (f == nullptr || !f->manager) {
        error = f != nullptr ? f->failure : std::string("no world");
        return false;
    }
    f->manager->set_open_documents(std::move(open));
    bool ok = true;
    for (scene::MadeScene& s : scenes) {
        const std::string name = s.name;
        if (f->manager->enter(std::move(s))) continue;
        error = "scene " + name + " is in the world already";
        ok = false;
    }
    return ok;
}

std::vector<std::string> scenes_loaded(JageWorld* world) {
    std::vector<std::string> names;
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return names;
    for (const scene::DocumentEntry& d : f->manager->project().documents()) if (d.persistent && d.kind == "scene") names.push_back(d.name);
    for (const scene::SceneHandle h : f->manager->scenes())
        if (const scene::LoadedScene* s = f->manager->scene(h); s != nullptr && s->state == scene::SceneState::Loaded && !s->persistent) names.push_back(s->name);
    return names;
}

core::json::Array scenes_load_times(JageWorld* world) {
    core::json::Array out;
    Flow* f = flow(world, false);
    if (f == nullptr || !f->manager) return out;
    for (const scene::SceneHandle h : f->manager->scenes())
        if (const scene::LoadedScene* s = f->manager->scene(h); s != nullptr && s->times.entities != 0) out.push_back(scene::load_times_json(s->name, s->times));
    return out;
}

namespace {

struct Template {
    ecs::Entity root;
    std::vector<ecs::Entity> entities;
    bool borrowed = false;  // a raw entity can live as long as its world
    std::weak_ptr<scene::Project> project;
    std::shared_ptr<const void> lifetime{};
};

struct Prefabs {
    std::vector<std::string> names;  // by handle - 1
    std::map<JageWorld*, std::map<std::uint32_t, Template>> templates;
    std::map<JageWorld*, std::vector<Template>> retired;
};
Prefabs& prefabs() {
    static auto* p = new Prefabs();
    return *p;
}

std::string prefab_document(std::string_view name) { return std::string(name.starts_with("prefabs/") ? name.substr(8) : name); }

std::uint64_t prefab_handle(const char* name, std::uint32_t n) {
    const std::string doc = prefab_document(view(name, n));
    if (doc.empty()) return 0;
    Prefabs& p = prefabs();
    auto it = std::find(p.names.begin(), p.names.end(), doc);
    if (it == p.names.end()) it = p.names.insert(p.names.end(), doc);
    const auto handle = static_cast<std::uint64_t>(it - p.names.begin()) + 1;
    return (handle << 32) | kPrefabIndex;
}

std::uint32_t prefab_name(scripting::TextOutput out, std::uint64_t id) {
    const auto handle = static_cast<std::uint32_t>(id >> 32);
    const Prefabs& p = prefabs();
    if (static_cast<std::uint32_t>(id) != kPrefabIndex || handle == 0 || handle > p.names.size()) return 0;
    return copy_out("prefabs/" + p.names[handle - 1], out);
}

// the world's template of a prefab: its collider meshes bound, its document expanded and instantiated, every entity disabled and
// marked, its renderer assets bound
ecs::Entity prefab_template(JageWorld* world, std::uint32_t handle, bool borrow = false) {
    Prefabs& p = prefabs();
    if (world == nullptr || handle == 0 || handle > p.names.size()) return ecs::kNullEntity;
    std::string error;
    const auto opened = run_project(error);
    if (!opened) { core::emit(core::Severity::Error, "script-scene", "prefab " + p.names[handle - 1] + ": no project: " + error); return ecs::kNullEntity; }
    ecs::World& w = world_of(world);
    if (const auto owner = p.templates.find(world); owner != p.templates.end()) {
        auto& templates = owner->second;
        if (const auto it = templates.find(handle); it != templates.end()) {
            if (it->second.project.lock() == opened && w.alive(it->second.root)) {
                if (borrow) it->second.borrowed = true;
                return it->second.root;
            }
            if (it->second.lifetime.use_count() > 1 && !it->second.borrowed) p.retired[world].push_back(std::move(it->second));
            else if (!it->second.borrowed) w.destroy_entities(std::move(it->second.entities));
            templates.erase(it);
        }
    }
    auto& run = *host().run;
    if (run.refused.contains(handle)) return ecs::kNullEntity;
    const std::string name = p.names[handle - 1];
    scene::Project& project = *opened;
    const auto* entry = run.document(name);
    if (!entry || entry->kind != "prefab") {
        run.refused.insert(handle);
        core::emit(core::Severity::Error, "script-scene", "prefab " + name + " is not listed as a prefab in the project");
        return ecs::kNullEntity;
    }
    scene::Document doc, expanded;
    std::vector<scene::Issue> issues;
    if (!doc.load(project.resolved_root(), entry->path, issues)) {
        const auto* issue = scene::first_fault(issues);
        const std::string text = "prefab " + name + " did not load: " + (issue ? issue->text() : entry->path);
        if (run.told.insert(text).second) core::emit(core::Severity::Error, "script-scene", text);
        return ecs::kNullEntity;
    }
    scene::PrefabCache nested;
    (void)scene::expand_prefabs(doc, scene::project_prefab_loader(project, nested), expanded, issues, nested);
    expanded.singletons().clear();  // an instance brings entities, never a world-wide setting
    std::optional<Placement> placement;
    if (!host().built_project) {
        auto& request = placement.emplace();
        request.database = host().assets;
        {
            const assets::detail::ImportWait::Watch watch(request.imports);
            prepare_prefab_models(project, expanded, request.models);
        }
        if (request.models.empty()) placement.reset();
    }
    std::set<std::uint64_t> bound;
    std::vector<std::string> mesh_issues;
    constexpr auto owner = physics::MeshOwner::Scenes;
    {
        JAGE_PROFILE_ZONE("physics.bind-prefab-meshes", "physics");
        (void)(host().assets != nullptr ? physics::bind_document_meshes(*host().assets, expanded, bound, mesh_issues, owner) : physics::bind_document_meshes(project, expanded, bound, mesh_issues, owner));
    }
    for (const std::string& i : mesh_issues) core::emit(core::Severity::Warning, "script-scene", "prefab " + name + ": " + i);
    scene::Instantiated made = scene::instantiate(expanded, w);
    if (placement) {
        placement->document = expanded.copy();
        for (const auto& [local, entity] : made.entities) {
            if (const auto* tr = w.get_read<scene::Transform>(entity)) {
                placement->original.emplace(local, *tr);
                placement->copies.emplace(entity.id(), local);
            }
        }
        auto& pending = placements();
        const std::lock_guard guard(pending.mutex);
        pending.worlds[world].push_back(std::move(*placement));
        pending.active.store(true);
    }
    ecs::Entity root = ecs::kNullEntity;
    for (std::size_t i = 0; i < made.order.size(); ++i) {
        const ecs::Entity e = made.order[i];
        if (!w.alive(e)) continue;
        if (!root.valid() && !ecs::parent_of(w, e).valid()) root = e;
        // the document's names travel with the instances (Transform.Find, GameObject.name)
        if (i < made.names.size() && !made.names[i].empty() && !w.has<scene::EntityName>(e)) {
            w.add(e, ecs::type_id<scene::EntityName>());
            if (auto* n = w.get<scene::EntityName>(e)) n->name = schema::intern(made.names[i]);
        }
        if (!w.enabled(e) && !w.has<scene::PrefabTemplateHidden>(e)) w.add(e, ecs::type_id<scene::PrefabTemplateHidden>());
        if (!w.has<scene::PrefabTemplate>(e)) w.add(e, ecs::type_id<scene::PrefabTemplate>());
        w.set_enabled(e, false);
    }
    if (!scripting::fixed_clock() && host().renderer != nullptr && (host().prefab_streamer != nullptr || host().renderer->awaiter_follows())) {
        gate();
        static std::atomic<std::uint64_t> next_prefab_group{1};
        const std::uint64_t group_id = next_prefab_group.fetch_add(1, std::memory_order_relaxed);
        for (const ecs::Entity e : made.order) {
            if (w.alive(e)) host().renderer->hold_entity_group(w.id(), e.id(), group_id);
        }
        if (host().prefab_streamer == nullptr) {
            hold_prefab_for_streamer(group_id, name, std::move(expanded));
        } else if (!host().prefab_streamer->want_prefab_document(group_id, name, expanded)) {
            host().renderer->release_entity_group(group_id);
        }
    } else if (host().renderer != nullptr) {
        request_draw(world, project, expanded, name, true);
    }
    keep_world(w);
    p.templates[world][handle] = Template{root, std::move(made.order), borrow, opened};
    return root;
}

// Keep the world in the count even after its last template goes: copies can live without a scene flow.
void trim_templates(JageWorld* world, const std::set<std::string, std::less<>>& used) {
    Prefabs& p = prefabs();
    const auto owner = p.templates.find(world);
    if (owner == p.templates.end()) return;
    ecs::World& w = world_of(world);
    if (const auto held = p.retired.find(world); held != p.retired.end()) {
        std::erase_if(held->second, [&w](Template& old) {
            if (old.lifetime.use_count() > 1) return false;
            w.destroy_entities(std::move(old.entities));
            return true;
        });
        if (held->second.empty()) p.retired.erase(held);
    }
    auto& templates = owner->second;
    for (auto it = templates.begin(); it != templates.end();) {
        if (it->second.borrowed || it->second.lifetime.use_count() > 1 ||
            used.contains("prefabs/" + p.names[it->first - 1])) { ++it; continue; }
        w.destroy_entities(std::move(it->second.entities));
        it = templates.erase(it);
    }
}

}  // namespace

std::string entity_name_of(const ecs::World& w, ecs::Entity e) {
    if (const auto* n = w.get_read<scene::EntityName>(e); n != nullptr && n->name.hash != 0) return std::string(schema::intern_text(n->name));
    const std::lock_guard lock(services_mutex());
    Flow* f = flow(handle(const_cast<ecs::World&>(w)), false);
    return f != nullptr && f->manager ? std::string(f->manager->name_of(e)) : std::string();
}

namespace {

std::vector<std::uint64_t> release_candidates() {
    std::vector<std::uint64_t> candidates = physics::scene_mesh_ids();
    render_release_candidates(candidates);
    return candidates;
}

// the rest of one count for physics and the renderer: every other flow's world and documents, the template worlds without a
// flow; then the frees
ReleasedAssets finish_release(JageWorld* counted_flow, scene::AssetUsers& users) {
    std::vector<ecs::World*> counted;
    if (counted_flow != nullptr) counted.push_back(&world_of(counted_flow));
    for (const auto& [world, f] : flows()) if (f.manager && world != counted_flow) { f.manager->count_asset_users(users); counted.push_back(&world_of(world)); }
    for (const auto& [world, templates] : prefabs().templates) {
        ecs::World* w = &world_of(world);
        if (std::find(counted.begin(), counted.end(), w) != counted.end()) continue;
        scene::count_asset_users(*w, users);
        counted.push_back(w);
    }
    ReleasedAssets out;
    out.collider_meshes = physics::release_unused_meshes(users, counted);
    out.rows = users.rows;
    g_last_release_rows = users.rows;
    // a freed mesh binds again when a later load names it
    for (auto& [world, f] : flows()) std::erase_if(f.collider_meshes, [](std::uint64_t id) { return !physics::mesh_bound(id); });
    render_release_unused(users);
    return out;
}

}  // namespace

ReleasedAssets scenes_release_assets() {
    JAGE_PROFILE_ZONE("scene.release-assets", "scene");
    scene::AssetUsers users(release_candidates());
    return finish_release(nullptr, users);
}

std::uint64_t scenes_last_release_rows() { return g_last_release_rows; }

// a collider mesh a release freed while a collider still names it, bound again from the project (physics::set_mesh_binder)
bool physics_rebind(std::uint64_t id, const std::shared_ptr<const platform::ResolvedRoot>& root) {
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    core::json::Object c;
    c.emplace_back("shape", core::json::Value(std::string("Mesh")));
    c.emplace_back("mesh", core::json::Value(std::string(hex)));
    scene::Document doc;
    doc.create("rebind", scene::LocalId{}).components["Collider"] = core::json::Value(std::move(c));
    std::set<std::uint64_t> bound;
    std::vector<std::string> issues;
    constexpr auto owner = physics::MeshOwner::Scenes;
    if (host().assets != nullptr) (void)physics::bind_document_meshes(*host().assets, doc, bound, issues, owner);
    else {
        assets::Database db(root);
        if (db.open()) (void)physics::bind_document_meshes(db, doc, bound, issues, owner);
    }
    return physics::mesh_bound(id);
}

// the mesh a CsgBody or a cut names that no document named (csg::set_mesh_binder); a frame gets it from a background job, a snapshot's bodies at once
std::string csg_bind(std::uint64_t id, bool now, const std::shared_ptr<const platform::ResolvedRoot>& root) {
    return physics::bind_body_mesh(host().assets, root, id, now);
}

void water_bind_dry(std::span<const water::DryAsset> wanted, const std::shared_ptr<const platform::ResolvedRoot>& root) {
    if (host().assets != nullptr) { water::bind_dry_assets(*host().assets, wanted); return; }
    assets::Database db(root);
    if (db.open()) water::bind_dry_assets(db, wanted);
    else core::emit(core::Severity::Error, "water", "the meshes and masks of dry volumes do not read: the asset database did not open");
}

ReleasedAssets scenes_release_unused(JageWorld* world) {
    Flow* f = flow(world, false);
    const auto template_count = [world] {
        const auto& all = prefabs().templates;
        const auto it = all.find(world);
        return it == all.end() ? std::size_t{} : it->second.size();
    };
    const std::size_t cached = template_count();
    ReleasedAssets out;
    if (f == nullptr || !f->manager) {
        trim_templates(world, {});
        out = scenes_release_assets();
    } else {
        const std::size_t before = physics::bound_mesh_count();
        out.documents = f->manager->release_unused();
        out.collider_meshes = before - std::min(before, physics::bound_mesh_count());
        out.rows = scenes_last_release_rows();
    }
    out.templates = cached - std::min(cached, template_count());
    return out;
}

void scenes_release(JageWorld* world) {
    drop_placements(world);
    std::erase_if(pending_draws(), [world](const PendingDraw& draw) { return draw.world == world; });
    flows().erase(world);
    prefabs().templates.erase(world);
    prefabs().retired.erase(world);
}

void scenes_world_released(JageWorld* world) {
    if (world == nullptr || !world_kept(world_of(world))) return;
    const auto lock = lock_services_waiting();
    scenes_release(world);
}

void scenes_world_destroyed(ecs::World& world) {
    const auto lock = lock_services_waiting();
    scenes_release(handle(world));
}

ecs::Entity resolve_prefab(JageWorld* world, std::uint32_t handle) {
    const std::lock_guard lock(services_mutex());
    return prefab_template(world, handle);
}

namespace {
std::uint32_t release_unused(JageWorld* world) {
    const ReleasedAssets r = scenes_release_unused(world);
    return static_cast<std::uint32_t>(r.count());
}
}  // namespace

void fill_scenes(JageApi& t) {
    ecs::on_entity_instantiate(&track_copy);
    t.scene_load = serialized<&load>();
    t.scene_state = serialized<&state>();
    t.scene_load_screen = serialized<&load_screen>();
    t.scene_active = serialized<&active>();
    t.scene_set_active = serialized<&set_active>();
    t.scene_unload = serialized<&unload>();
    t.scene_name = serialized<&scripting::TextCalls<&name>::copy>();
    t.scene_name_snapshot = serialized<&scripting::TextCalls<&name>::snapshot>();
    t.scene_issues = serialized<&scripting::TextCalls<&issues>::copy>();
    t.scene_issues_snapshot = serialized<&scripting::TextCalls<&issues>::snapshot>();
    t.scene_list = serialized<&list>();
    t.scene_load_assets_snapshot = serialized<&scene_load_assets_snapshot>();
    t.scene_list_snapshot = serialized<&scene_list_snapshot>();
    t.prefab_handle = serialized<&prefab_handle>();
    t.prefab_name = serialized<&scripting::TextCalls<&prefab_name>::copy>();
    t.prefab_name_snapshot = serialized<&scripting::TextCalls<&prefab_name>::snapshot>();
    t.scene_adopt = serialized<&adopt>();
    t.entity_name = serialized<&scripting::TextCalls<&entity_name>::copy>();
    t.entity_name_snapshot = serialized<&scripting::TextCalls<&entity_name>::snapshot>();
    t.scene_load_held = serialized<&load_held>();
    t.scene_allow_activation = serialized<&allow_activation>();
    t.scene_progress = serialized<&progress>();
    t.scene_unload_async = serialized<&unload_async>();
    t.scene_events = serialized<&events>();
    t.scene_keep_across_loads = serialized<&keep_across_loads>();
    t.scene_release_unused = serialized<&release_unused>();
}

namespace {

void print_live(const char* when, const renderer::Renderer* r) {
    std::printf("%s: %zu collider meshes", when, physics::bound_mesh_count());
    if (r != nullptr) {
        const renderer::Renderer::AssetCounts c = r->asset_counts();
        std::printf(", renderer %zu meshes, %zu materials, %zu textures (%zu scene assets; freed %llu meshes, %llu materials, %llu textures, %llu environment)", c.meshes, c.materials, c.textures, c.scene_assets,
                    static_cast<unsigned long long>(c.freed_meshes), static_cast<unsigned long long>(c.freed_materials), static_cast<unsigned long long>(c.freed_textures), static_cast<unsigned long long>(c.freed_environment));
    }
    std::printf("\n");
}

// jage scene release-unused <project> [--load <scene>]... [--single <scene>]: boot and loads, a frame, the Single load, the hand
// release and a frame, the counts after each step
int cmd_release_unused(std::span<const std::string_view> args) {
    std::vector<std::string> loads;
    std::string single;
    bool ok_args = !args.empty() && !args[0].starts_with("--");
    for (std::size_t i = 1; ok_args && i < args.size(); ++i) {
        if (args[i] == "--load" && i + 1 < args.size()) loads.emplace_back(args[++i]);
        else if (args[i] == "--single" && i + 1 < args.size()) single = std::string(args[++i]);
        else ok_args = false;
    }
    if (!ok_args) { std::printf("usage: jage scene release-unused <project> [--load <scene>]... [--single <scene>]\n"); return 2; }
    const std::string folder = platform::normalize(args[0]);
    scene::Project project;
    std::string error;
    if (!project.open(folder, error)) { std::printf("%s\n", error.c_str()); return 1; }
    rhi::DeviceDesc dd;
    dd.name = "jage-scene-release";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start();
    std::unique_ptr<renderer::Renderer> r;
    if (dev != nullptr && dev->capabilities().backend != rhi::Backend::Null) {
        r = std::make_unique<renderer::Renderer>(*dev);
        if (!r->init(error)) { std::printf("renderer: %s\n", error.c_str()); r.reset(); }
    }
    physics::link_physics_components();
    bind_project_root(project.resolved_root());
    if (r) bind_renderer(r.get(), dev.get());
    int code = 0;
    {
        ecs::World w;
        std::vector<std::string> issues;
        if (!boot_scenes(w, "", issues)) code = 1;
        {
            const std::lock_guard lock(services_mutex());
            for (const std::string& n : loads) if (load(handle(w), n.c_str(), static_cast<std::uint32_t>(n.size()), 0, 0) == 0) { std::printf("scene %s did not load\n", n.c_str()); code = 1; }
        }
        renderer::RenderSettings settings;
        settings.width = 64;
        settings.height = 64;
        std::vector<std::uint8_t> pixels;
        const auto frame = [&] {
            if (r && !r->render_to_image(w, settings, pixels, error)) { std::printf("frame: %s\n", error.c_str()); code = 1; }
        };
        frame();
        print_live("loaded", r.get());
        if (!single.empty()) {
            {
                const std::lock_guard lock(services_mutex());
                if (load(handle(w), single.c_str(), static_cast<std::uint32_t>(single.size()), 1, 0) == 0) { std::printf("scene %s did not load\n", single.c_str()); code = 1; }
            }
            print_live(("single " + single).c_str(), r.get());
        }
        const std::size_t now = release_unused_assets(w);
        std::printf("released now: %zu (%llu entity rows counted)\n", now, static_cast<unsigned long long>(scenes_last_release_rows()));
        frame();
        print_live("after a frame", r.get());
        for (const std::string& i : issues) std::printf("  issue %s\n", i.c_str());
        const std::lock_guard lock(services_mutex());
        scenes_release(handle(w));
    }
    if (r) bind_renderer(nullptr, nullptr);
    bind_project({});
    r.reset();
    if (own_jobs) jobs::stop();
    return code;
}

[[maybe_unused]] const bool g_release_command = scene::add_scene_subcommand("release-unused", &cmd_release_unused);

}  // namespace

}  // namespace jage::scripting::bindings::detail

namespace jage::scripting::bindings {
std::vector<std::string> world_scenes(ecs::World& world) {
    const std::lock_guard lock(detail::services_mutex());
    const auto* f = detail::flow(handle(world), false);
    if (f == nullptr) return {};
    return {f->worlds.begin(), f->worlds.end()};
}

bool loads_chunks(ecs::World& world, std::string_view name) {
    const std::lock_guard lock(detail::services_mutex());
    const auto* f = detail::flow(handle(world), false);
    if (f == nullptr || !f->manager) return false;
    if (f->chunk_worlds.contains(name)) return true;
    for (const auto h : f->manager->scenes()) {
        const auto* s = f->manager->scene(h);
        if (s == nullptr || (s->state != scene::SceneState::Loading && s->state != scene::SceneState::Ready)) continue;
        std::string_view key;
        if (const auto* parent = f->manager->project().world_of_chunk(s->name, key); parent && parent->name == name) return true;
    }
    return false;
}

ecs::Entity prefab_by_name(ecs::World& world, std::string_view name) {
    const std::lock_guard lock(detail::services_mutex());
    const auto id = detail::prefab_handle(name.data(), static_cast<std::uint32_t>(name.size()));
    return detail::prefab_template(scripting::handle(world), static_cast<std::uint32_t>(id >> 32), true);
}

ecs::Entity prefab_by_name(ecs::World& world, std::string_view name, std::shared_ptr<const void>& keep) {
    const std::lock_guard lock(detail::services_mutex());
    const auto id = detail::prefab_handle(name.data(), static_cast<std::uint32_t>(name.size()));
    const auto key = static_cast<std::uint32_t>(id >> 32);
    auto* w = scripting::handle(world);
    const auto root = detail::prefab_template(w, key);
    keep.reset();
    if (root.valid()) {
        auto& lifetime = detail::prefabs().templates.at(w).at(key).lifetime;
        if (!lifetime) lifetime = std::make_shared<int>(0);
        keep = lifetime;
    }
    return root;
}
}  // namespace jage::scripting::bindings
