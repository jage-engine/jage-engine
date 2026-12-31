// The static colliders of a streamed chunk after an edit in place: baked and prepared on a job, taken in one commit.
#include <algorithm>
#include <iterator>
#include <set>
#include <string>
#include <utility>

#include "held_prefabs.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "streamed_world.hpp"

namespace jage::editor {

struct StreamedWorld::GroundBuild {
    std::uint64_t revision = 0;        // of the document it is made from
    std::uint64_t writes = 0;          // package_writes_ of the unit at the start
    scene::Document document;          // expanded
    std::string dir;
    streaming::ChunkSlot slot;
    std::vector<std::uint8_t> package;  // the chunk's as shown: its terrain, and its statics to compare with
    std::string path;                   // where that package lies when no edit made one
    std::vector<std::uint8_t> statics;
    physics::PreparedBlock block;
    std::vector<streaming::LeftOut> left_out;
    bool ok = false, same = false;
    std::string error;
    jobs::Counter done;
};

StreamedWorld::Grounds::Grounds() = default;
StreamedWorld::Grounds::~Grounds() { for (auto& [unit, b] : building) if (b != nullptr) jobs::wait(b->done); }

bool StreamedWorld::Grounds::closed() const {
    return std::ranges::all_of(building, [](const auto& b) { return b.second == nullptr || b.second->done.done(); });
}

bool StreamedWorld::ground_waits() const {
    for (const auto& [unit, b] : ground.building) if (b != nullptr) return b->done.done();
    return false;
}

void StreamedWorld::rebuild_ground(ecs::World& world) {
    JAGE_PROFILE_ZONE("editor.world.ground", "editor");
    for (auto it = ground.building.begin(); it != ground.building.end();) {
        const auto [unit, build] = std::pair{it->first, it->second.get()};
        if (!build->done.done()) { ++it; continue; }
        const std::unique_ptr<GroundBuild> b = std::move(it->second);
        it = ground.building.erase(it);
        // a stroke or a bake wrote the unit's package meanwhile: built again over that ground
        if (package_writes_[unit] != b->writes) { ground.made.erase(unit); continue; }
        const OpenDocument* now = s.document(unit_document(unit));
        if (now == nullptr || now->revision != b->revision || !behind.contains(unit)) continue;  // the chunk went on without it
        std::set<std::string> said;
        std::erase_if(b->left_out, [&](const streaming::LeftOut& l) { const std::string text = l.text(); return !said.insert(text).second || ground.said[unit].contains(text); });
        streaming::report_left_out(b->left_out);
        ground.said[unit] = std::move(said);
        std::string error = b->error;
        if (!b->ok) { core::emit(core::Severity::Warning, "editor", "the colliders of chunk " + index.unit_name(unit) + ": " + error); continue; }
        if (b->same || !physics::static_block_resident(world, unit)) continue;
        const std::uint32_t units[] = {unit};
        (void)physics::remove_static_blocks(world, units);
        if (!physics::commit_static_blocks(world, {&b->block, 1}, error)) core::emit(core::Severity::Warning, "editor", "the colliders of chunk " + index.unit_name(unit) + ": " + error);
        ground.statics[unit] = std::move(b->statics);
        ++ground.revision;
    }
    std::erase_if(ground.made, [&](const auto& e) { return !behind.contains(e.first); });
    std::erase_if(ground.statics, [&](const auto& e) { return !behind.contains(e.first); });
    std::erase_if(ground.said, [&](const auto& e) { return !behind.contains(e.first); });
    if (!ground.building.empty()) return;  // one at a time: a drag's next place waits for the last
    for (const std::uint32_t unit : behind) {
        const OpenDocument* d = s.document(unit_document(unit));
        if (d == nullptr || !physics::static_block_resident(world, unit)) continue;
        if (const auto made = ground.made.find(unit); made != ground.made.end() && made->second == d->revision) continue;
        ground.made[unit] = d->revision;
        auto b = std::make_unique<GroundBuild>();
        b->revision = d->revision;
        b->writes = package_writes_[unit];
        std::string why;
        std::vector<scene::Issue> issues;
        const PrefabsNow prefabs(s);
        if (!project->scene_path(d->name, "", b->dir, why) || !scene::expand_prefabs(*d->doc, prefabs.load, b->document, issues, prefabs.cache)) continue;
        b->slot = streaming::chunk_slot(index, index.unit_chunk(unit));
        b->slot.chunk = unit;
        b->path = package_file(unit);
        {
            const std::lock_guard lock(mutex);
            if (const auto it = rebaked.find(unit); it != rebaked.end()) b->package = it->second;
        }
        if (const auto it = ground.statics.find(unit); it != ground.statics.end()) b->statics = it->second;
        jobs::JobDesc job;
        job.name = "editor.world.ground";
        job.subsystem = "editor";
        job.background = true;
        job.signal = &b->done;
        job.fn = [b = b.get(), unit, folder = std::string(project->folder()), root = project->resolved_root()] {
            JAGE_PROFILE_ZONE("editor.world.ground.bake", "editor");
            const schema::ReadScope scope("editor");
            const core::Work work("Building the colliders of an edited chunk");  // its end wakes a waiting editor
            b->slot.root = root.get();
            scene::Project in;
            if (!in.open(folder, b->error)) return;
            streaming::bind_chunk_colliders(in, b->document, b->dir, b->left_out);  // opens the asset index
            streaming::ClientPackage package;
            streaming::ServerPackage statics;
            streaming::PackageStats stats;
            std::vector<scene::Issue> found;
            if (b->package.empty() && !platform::read_file(b->path, b->package)) { b->error = "cannot read " + b->path; return; }
            if (!streaming::decode_client_package(b->package, package, b->error)) return;
            const std::vector<std::uint8_t> before = b->statics.empty() ? std::vector<std::uint8_t>(package.statics.begin(), package.statics.end()) : std::move(b->statics);
            if (!streaming::bake_client_statics(b->document, b->dir, b->slot, b->statics, stats, found)) { b->error = found.empty() ? "no bake" : found.front().text(); return; }
            b->left_out.insert(b->left_out.end(), std::make_move_iterator(stats.left_out.begin()), std::make_move_iterator(stats.left_out.end()));
            b->same = b->statics == before;
            if (!b->same && !b->statics.empty() && !streaming::decode_server_package(b->statics, statics, b->error)) return;
            bool restored = false;
            b->ok = b->same || streaming::prepare_client_block(package, statics, unit, b->block, restored, b->error);
        };
        ground.building.emplace(unit, std::move(b));
        jobs::run(std::move(job));
        return;
    }
}

}  // namespace jage::editor
