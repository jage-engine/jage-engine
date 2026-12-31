#include "playback.hpp"

#include <algorithm>
#include <utility>

#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::sequencer::detail {

void Playback::preload(std::span<const Binding> bindings) {
    std::vector<Entity> pending;
    for (const auto& binding : bindings) pending.push_back(binding.entity);
    std::unordered_set<std::uint64_t> seen;
    while (!pending.empty()) {
        const auto entity = pending.back();
        pending.pop_back();
        if (!world.alive(entity) || !seen.insert(entity.id()).second) continue;
        if (const auto* mesh = world.get_read<renderer::MeshRenderer>(entity)) {
            if (mesh->mesh.id) models.push_back(mesh->mesh.id);
            if (mesh->material.id) models.push_back(mesh->material.id);
            for (const auto& material : mesh->materials) if (material.id) models.push_back(material.id);
        }
        for (auto child : ecs::children_of(world, entity)) pending.push_back(Entity::from_id(child.id));
    }
}

void Playback::preload_clips() {
    auto* db = scripting::bindings::bound_assets();
    if (!db || poses.empty()) return;
    std::unordered_set<std::uint64_t> seen;
    auto wanted = std::make_shared<ClipReads>();
    for (const auto& track : poses) {
        for (const auto& take : track.clips) {
            const auto id = take.sample.clip;
            if (!seen.insert(id).second) continue;
            std::string sub;
            const auto entry = db->lookup(assets::AssetId{id}, &sub);
            if (!entry || db->checked_file(entry->path).empty()) continue;
            wanted->ids.push_back(id);
            wanted->takes.push_back({entry->path, sub.starts_with("clip:") ? sub.substr(5) : sub});
        }
    }
    if (wanted->ids.empty()) return;
    reads = wanted;
    jobs::run({.name = "sequence.clips", .subsystem = "sequencer", .fn = [wanted, project = std::string(db->root())] {
        animation::project_takes_of(project, wanted->takes, [&](std::size_t, animation::Clip& clip, const std::string& failure) {
            wanted->clips.push_back(std::move(clip));
            wanted->failures.push_back(failure);
            return !wanted->stop.load(std::memory_order_relaxed);
        });
        wanted->done.store(true, std::memory_order_release);
        jobs::wake(wanted.get());
    }, .background = true, .ahead = true});
}

// False while the takes are read; then they are the animation system's, and what failed is said once.
bool Playback::clips_read() {
    if (!reads) return true;
    if (!reads->done.load(std::memory_order_acquire)) return false;
    for (std::size_t i = 0; i < reads->clips.size(); ++i) {
        const auto& take = reads->takes[i];
        if (reads->failures[i].empty()) animation::register_clip(reads->ids[i], reads->clips[i]);
        else warn("cannot prepare " + take.path + (take.take.empty() ? "" : " " + take.take) + ": " + reads->failures[i]);
    }
    reads.reset();
    return true;
}

void Playback::unpin() {
    if (!group) return;
    const auto lock = scripting::bindings::lock_services();
    scripting::api().assets_bind_release(std::exchange(group, 0));
}

bool Playback::ready() {
    if (bound || notified) return bound;
    JAGE_PROFILE_ZONE("sequencer.prepare", "sequencer");
    if (!models.empty()) {
        if (!group && settings.renderer_ready && !settings.renderer_ready()) return false;
        const auto lock = scripting::bindings::lock_services();
        const auto& api = scripting::api();
        if (!group) group = api.assets_bind(models.data(), static_cast<std::uint32_t>(models.size()));
        std::uint32_t failed = 0;
        if (api.assets_bind_state(group, &failed)) return false;
        if (failed) warn("failed to bind " + std::to_string(failed) + " sequence assets");
        models.clear();
    }
    if (!clips_read()) return false;
    if (settings.preview_audio && audio::engine().opening()) {
        audio::engine().take_opened();
        if (audio::engine().opening()) return false;
    }
    for (const auto& track : tracks) if (track.sound && track.sound->pending()) return false;
    if (settings.ready && !settings.ready()) return false;
    bound = true;
    return true;
}

void Playback::begin() {
    if (started || state != State::Playing || !ready()) return;
    started = true;
    hold_ui(panels);
    const auto start = std::clamp<Time>(settings.start_ns, 0, duration);
    rewind_waits(start);
    move(start, start == 0 ? Move::Play : Move::Seek);
    if (!notified && !blocked(start, 0) && !settings.preview && duration == 0) finish(Result::Finished);
}

void Playback::rewind_waits(Time time) {
    cursor = 0;
    waiting = false;
    elapsed = waited = 0;
    latched.clear();
    while (cursor < waits.size() && waits[cursor].at < time) ++cursor;
    for (auto i = cursor; i < waits.size(); ++i) waits[i].released = false;
}

bool Playback::release_wait(std::string_view name) {
    if (notified || name.empty()) return false;
    const auto custom = [&](const Wait& w) { return w.condition == Wait::Condition::Custom && w.name == name && !w.released; };
    if (waiting && custom(waits[cursor])) {
        waits[cursor].released = true;
        return true;
    }
    const auto from = waiting ? cursor + 1 : cursor;
    if (!std::any_of(waits.begin() + static_cast<std::ptrdiff_t>(std::min(from, waits.size())), waits.end(), custom) ||
        std::ranges::find(latched, name) != latched.end()) return false;
    latched.emplace_back(name);
    return true;
}

bool Playback::blocked(Time to, Time delta, Time real) {
    while (cursor < waits.size() && waits[cursor].at <= to) {
        auto& w = waits[cursor];
        bool done = w.released;
        if (w.condition == Wait::Condition::Custom && !done) {
            if (const auto it = std::ranges::find(latched, w.name); it != latched.end()) {
                latched.erase(it);
                done = w.released = true;
            }
        } else if (w.condition == Wait::Condition::Scene) {
            const auto names = scripting::bindings::loaded_scenes(world);
            done = std::ranges::find(names, w.name) != names.end();
        } else if (w.condition == Wait::Condition::Chunks) {
            const bool source = world.alive(w.entity) && world.has<streaming::StreamingSource>(w.entity);
            done = !residency || !source || residency->resident(w.entity);
            if ((!residency || !source) && !w.warned) {
                w.warned = true;
                warn("sequence wait on " + w.name + (residency ? " has no live streaming source" : " has no client residency") +
                     ", continuing");
            }
        }
        if (!done && waiting) {
            const bool bounded = w.timeout > 0;
            auto& spent = bounded ? elapsed : waited;
            const auto limit = bounded ? w.timeout : kDefaultWaitNs;
            spent += std::clamp<Time>(bounded ? delta : real, 0, limit - spent);
            if (spent >= limit) {
                warn("sequence wait timed out: " + w.name + "; input, HUD and save holds released");
                drop_holds();
                done = true;
            }
        }
        if (!done) {
            if (!waiting) {
                waiting = true;
                if (position != w.at) move(w.at, Move::Play);
                suspend_audio();
            }
            return true;
        }
        const bool resume = waiting;
        ++cursor;
        elapsed = waited = 0;
        waiting = false;
        if (resume && master) move(position, Move::Seek);
    }
    return false;
}

}  // namespace jage::sequencer::detail
