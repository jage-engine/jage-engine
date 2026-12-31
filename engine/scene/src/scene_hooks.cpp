// The scene listeners and the files a build derives from a scene (manual 11, "Scene hooks").
#include "jage/scene/scene_hooks.hpp"

#include <utility>

#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::scene {
namespace {

// registered by static initialisers of other objects, so made on first use
std::vector<SceneListener>& listeners() {
    static auto* l = new std::vector<SceneListener>();
    return *l;
}
std::vector<SceneFile>& files() {
    static auto* f = new std::vector<SceneFile>();
    return *f;
}

}  // namespace

void add_scene_listener(SceneListener listener) noexcept { listeners().push_back(listener); }

bool scene_entering_reads(const Document& expanded) {
    for (const SceneListener& l : listeners())
        if (l.prepare != nullptr && l.reads != nullptr && l.reads(expanded)) return true;
    return false;
}

SceneArrival prepare_scene_entering(const Project& project, const Document& expanded, const std::atomic<bool>* stop) {
    std::vector<SceneArrival> made;
    for (const SceneListener& l : listeners())
        if (l.prepare != nullptr && l.reads != nullptr && l.reads(expanded))
            if (SceneArrival a = l.prepare(project, expanded, stop)) made.push_back(std::move(a));
    if (made.empty()) return {};
    return [made = std::move(made)](ecs::World& world) { for (const SceneArrival& a : made) a(world); };
}

void notify_scene_entering(ecs::World& world, const Project& project, std::uint32_t scene, const Document& expanded, SceneArrival ahead) {
    if (ahead) ahead(world);
    ahead = {};  // the last holder's world takes the result itself, not a copy
    for (const SceneListener& l : listeners())
        if (l.entering != nullptr) l.entering(world, project, scene, expanded);
}

void SceneAhead::start(const Project& project, std::shared_ptr<const Document> expanded) {
    if (!stopped() && scene_entering_reads(*expanded)) submit(std::make_shared<const Project>(project), std::move(expanded));
}

void SceneAhead::start(std::shared_ptr<const Project> project, std::shared_ptr<const Document> expanded) {
    if (!stopped() && scene_entering_reads(*expanded)) submit(std::move(project), std::move(expanded));
}

void SceneAhead::submit(std::shared_ptr<const Project> project, std::shared_ptr<const Document> expanded) {
    jobs::JobDesc job;
    job.name = "scene-ahead";
    job.subsystem = "scene";
    job.background = job.top_level = job.ahead = true;  // a person waits for the scene
    job.signal = &done_;
    job.fn = [self = shared_from_this(), own = std::move(project), doc = std::move(expanded)] {
        if (!self->stopped()) self->arrival_ = prepare_scene_entering(*own, *doc, &self->stop_);
    };
    jobs::run(std::move(job));
}

void notify_scene_left(ecs::World& world, std::uint32_t scene) {
    for (const SceneListener& l : listeners())
        if (l.left != nullptr) l.left(world, scene);
}

void add_scene_file(SceneFile file) { files().push_back(file); }
std::span<const SceneFile> scene_files() noexcept { return files(); }

SceneBinding prepare_scene_files(const Project& project, const Document& expanded, bool immediate, SceneReads* reads) {
    std::vector<SceneBinding> ready;
    for (const SceneFile& file : files()) {
        if (!file.prepare) continue;
        if (SceneBinding bind = file.prepare(project, expanded, immediate, reads)) ready.push_back(std::move(bind));
    }
    if (ready.empty()) return {};
    return [ready = std::move(ready)](ecs::World& world, std::span<const ecs::Entity> rows) {
        for (const auto& bind : ready) bind(world, rows);
    };
}

std::string scene_file_path(std::string_view folder, std::string_view scene, std::string_view extension) {
    return std::string(folder) + "/" + std::string(scene) + std::string(extension);
}

}  // namespace jage::scene
