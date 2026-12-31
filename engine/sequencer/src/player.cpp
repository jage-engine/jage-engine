#include "playback.hpp"
#include "simulation_source.hpp"
#include "jage/core/saturate.hpp"
#include "jage/sequencer/simulation.hpp"

#include <algorithm>
#include <utility>
#include <cmath>
#include <mutex>

#include "jage/character/camera.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/presentation.hpp"
#include "jage/sim/sim.hpp"

JAGE_SYSTEM("sequencer.sample", "sequencer") {
    s.group(jage::schema::SystemGroup::Presentation).order(490)
        .doc("advances the presentation clock and submits clip weights before animation.pose");
}

JAGE_SYSTEM("sequencer.present", "sequencer") {
    s.group(jage::schema::SystemGroup::Presentation).order(600)
        .doc("composes the presented hierarchy after animation.pose");
}

namespace jage::sequencer {
using detail::Entity;
using detail::Playback;
using detail::Time;
using detail::World;

Entity detail::prefab_template(World& world, std::uint64_t id, std::shared_ptr<const void>& keep) {
    auto* database = scripting::bindings::bound_assets();
    if (!database) return {};
    const auto record = database->lookup(assets::AssetId{id});
    if (!record) return {};
    std::string name, error;
    if (!read_prefab(database->checked_file(record->path), name, error)) {
        fail(error);
        return {};
    }
    return scripting::bindings::prefab_by_name(world, name, keep);
}

namespace {
struct Registry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::unique_ptr<Stage>> stages;
    std::unordered_map<std::uint64_t, sim::Simulation*> simulations;
};

Registry& registry() {
    static auto* table = new Registry;
    return *table;
}

void destroyed(World& world) {
    std::unique_ptr<Stage> removed;
    auto& table = registry();
    const std::lock_guard lock(table.mutex);
    auto entry = table.stages.extract(world.id());
    if (entry) removed = std::move(entry.mapped());
    table.simulations.erase(world.id());
}

Time scaled(const sim::Simulation& sim, Time real) {
    if (sim.paused() || sim.held() || real <= 0) return 0;
    const std::uint64_t num = sim.scale_num(), den = std::max(1u, sim.scale_den());
    const auto ns = static_cast<std::uint64_t>(real);
    const auto tail = (ns % den) * num / den;
    if (num && ns / den > (INT64_MAX - tail) / num) return INT64_MAX;
    return static_cast<Time>((ns / den) * num + tail);
}

struct System {
    sim::Simulation& simulation;
    ecs::Query directors;
    ecs::Query cameras;
    std::unordered_map<std::uint64_t, Handle> started;
    std::vector<Entity> start, fixed;
    struct Projection { Handle handle; std::uint64_t asset = 0; bool finished = false; };
    std::unordered_map<std::uint64_t, Projection> views;

    explicit System(sim::Simulation& sim) : simulation(sim), directors(sim.world(), [] {
        ecs::QueryDesc desc;
        desc.all.push_back(ecs::type_id<SequenceDirector>());
        return desc;
    }()), cameras(sim.world(), [] {
        ecs::QueryDesc desc;
        desc.all.push_back(ecs::type_id<VirtualCamera>());
        return desc;
    }()) {
        auto& table = registry();
        const std::lock_guard lock(table.mutex);
        table.simulations[sim.world().id()] = &sim;
    }
    ~System() {
        auto& table = registry();
        const std::lock_guard lock(table.mutex);
        const auto it = table.simulations.find(simulation.world().id());
        if (it != table.simulations.end() && it->second == &simulation) table.simulations.erase(it);
    }

    void project(World& world, const sim::Tick& tick) {
        std::erase_if(views, [&](const auto& pair) {
            const auto entity = Entity::from_id(pair.first);
            const auto* player = world.get_read<SequencePlayer>(entity);
            const auto* director = world.get_read<SequenceDirector>(entity);
            if (player && player->sequence.id == pair.second.asset && (!pair.second.finished || player->finished) &&
                director && director->clock == Clock::Simulation && world.enabled(entity))
                return false;
            if (auto* stage = Stage::find(world)) stage->stop(pair.second.handle);
            return true;
        });
        for (auto entity : fixed) {
            const auto* p = world.get_read<SequencePlayer>(entity);
            const auto* d = world.get_read<SequenceDirector>(entity);
            if (!p || !d || p->time_ns < 0) continue;
            auto& stage = Stage::of(world);
            auto [it, fresh] = views.try_emplace(entity.id());
            auto& projection = it->second;
            if (fresh) {
                Settings settings;
                settings.simulation_view = true;
                settings.director = entity;
                settings.wrap = d->wrap;
                settings.load = [&world](SequenceRef ref, Document& doc, std::string& error) {
                    return detail::simulation_document(world, ref, doc, error);
                };
                for (const auto& binding : d->bindings)
                    settings.bindings.push_back({std::string(schema::intern_text(binding.name)), Entity::from_id(binding.entity.id)});
                projection.asset = p->sequence.id;
                projection.handle = stage.play(p->sequence, std::move(settings));
            }
            const auto quantum = sim::nth_frame_ns(tick.step + 1, simulation.clock().base_hz);
            const auto ahead = p->paused || p->finished || simulation.paused() ? 0 :
                core::saturate_cast<Time>(static_cast<double>(quantum) * tick.alpha * d->rate + p->remainder);
            const auto at = p->time_ns + std::clamp<Time>(ahead, -p->time_ns, INT64_MAX - p->time_ns);
            projection.finished = p->finished;
            stage.present_simulation(projection.handle, at, p->cycle, p->finished);
        }
    }

    void sample(World& world, const sim::Tick& tick) {
        const auto real = tick.dt_ns;
        JAGE_PROFILE_ZONE("sequencer.sample", "sequencer");
        auto* stage = Stage::find(world);
        std::erase_if(started, [&](const auto& item) {
            if (world.has<SequenceDirector>(Entity::from_id(item.first))) return false;
            if (stage) stage->stop(item.second);
            return true;
        });
        if (!stage && cameras.any()) stage = &Stage::of(world);
        if (stage) stage->advance(scaled(simulation, real), real);
        start.clear();
        fixed.clear();
        directors.each_chunk([&](ecs::ChunkView& chunk) {
            const auto entries = chunk.get_read<SequenceDirector>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                const auto entity = chunk.entities()[i];
                if (entries[i].clock == Clock::Simulation) { fixed.push_back(entity); continue; }
                if (!entries[i].play_on_start) continue;
                if (!started.contains(entity.id())) start.push_back(entity);
            }
        });
        for (auto entity : start) {
            auto& owner = Stage::of(world);
            const auto running = owner.playing_director(entity);
            started.emplace(entity.id(), running.valid() ? running : owner.play(entity));
        }
        project(world, tick);
        if (auto* active = Stage::find(world)) active->queue_poses();
    }
};

std::shared_ptr<void> attach(sim::Simulation& sim) {
    auto driver = std::make_shared<System>(sim);
    auto system = sim::declared("sequencer.sample");
    system.user = driver.get();
    system.main = [](World& world, const sim::Tick& tick, void* user) {
        static_cast<System*>(user)->sample(world, tick);
    };
    std::string error;
    auto compose = sim::declared("sequencer.present");
    compose.main = [](World& world, const sim::Tick&, void*) {
        JAGE_PROFILE_ZONE("sequencer.present", "sequencer");
        if (Stage::find(world)) (void)scripting::bindings::presented_frame(world);
    };
    const auto sample = sim.add(std::move(system), &error);
    if (sample == sim::kNoSystem || sim.add(std::move(compose), &error) == sim::kNoSystem) {
        if (sample != sim::kNoSystem) (void)sim.remove(sample);
        detail::fail("cannot attach sequencer.present: " + error);
        return {};
    }
    return driver;
}

}  // namespace

bool frame_write_allowed(const World& world, Entity entity) {
    if (!world.alive(entity)) return false;
    auto& table = registry();
    {
        const std::lock_guard lock(table.mutex);
        const auto it = table.simulations.find(world.id());
        if (it != table.simulations.end() && it->second->recording()) return false;
    }
    for (const auto& a : world.archetypes()) {
        if (!a->has(ecs::type_id<replication::NetCommandTarget>())) continue;
        for (std::uint32_t c = 0; c < a->chunk_count(); ++c) {
            for (std::uint32_t r = 0; r < a->chunk_rows(c); ++r) {
                const auto* connection = world.get_read<replication::NetCommandTarget>(a->entity_at(c, r));
                if (connection && connection->target.id == entity.id()) return false;
            }
        }
    }
    for (auto e = entity; e.valid(); e = ecs::parent_of(world, e))
        if (world.has<replication::NetGhost>(e) || world.has<replication::NetCommandTarget>(e) ||
            world.has<replication::NetPredicted>(e) || world.has<replication::NetPredictedSpawn>(e)) return false;
    return true;
}

namespace {

bool client_world(const World& world) {
    for (const auto& a : world.archetypes())
        if (a->has(ecs::type_id<replication::NetTime>()) && a->entity_count() != 0) return true;
    return false;
}

bool visual(ecs::TypeId field) {
    const auto* type = schema::find_type(field);
    if (!type || type->engine_owned) return false;
    if (type->client || type->presentation) return true;
    for (const auto animation : {"Animator", "LookAt", "FootPlacement", "StrideWarp", "OrientationWarp",
                                 "FootLock", "MotionWarp", "TransformConstraint", "Appearance", "Attachment", "CrowdMember",
                                 "IkGoals", "FullBodyIk", "IkChains", "RotationLimits", "BoneSpaceAdjuster", "TwistBones"})
        if (type->name == animation) return true;
    return false;
}

bool allowed(const World& world, const detail::Track& track) {
    if (!frame_write_allowed(world, track.target)) return false;
    const auto field = track.field.type;
    const bool property = track.mode == detail::Mode::Property;
    if (property && replication::is_input(field)) return false;
    if (!client_world(world)) return true;
    if (property && !visual(field)) return false;
    auto& table = registry();
    const std::lock_guard lock(table.mutex);
    const auto it = table.simulations.find(world.id());
    const auto controlled = [&](ecs::TypeId type) {
        return it != table.simulations.end() && it->second->accesses(sim::Group::Predicted, track.target, type);
    };
    if (property) return !controlled(field);
    const auto* archetype = world.archetype_of(track.target);
    if (!archetype) return false;
    for (const auto& column : archetype->columns())
        if (controlled(column.type) || replication::is_input(column.type)) return false;
    return true;
}

std::uint64_t write_gate(World& world) {
    bool recording = false;
    {
        auto& table = registry();
        const std::lock_guard lock(table.mutex);
        const auto it = table.simulations.find(world.id());
        recording = it != table.simulations.end() && it->second->recording();
    }
    std::uint64_t key = world.structure() * 2 + (recording ? 1 : 0);
    for (const auto type : {ecs::type_id<ecs::Parent>(), ecs::type_id<replication::NetCommandTarget>(), ecs::type_id<replication::NetTime>(),
                            ecs::type_id<replication::NetGhost>(), ecs::type_id<replication::NetPredicted>(),
                            ecs::type_id<replication::NetPredictedSpawn>()})
        key = (key ^ world.writes(type)) * 0x100000001b3ull;
    world.arm_writes();
    return key;
}

}  // namespace

bool detail::allow_write(const Playback& play, Track& track) {
    const auto* archetype = play.world.archetype_of(track.target);
    const auto gate = play.gate ? *play.gate : write_gate(play.world);
    if (!track.gated || track.gate != gate || track.archetype != archetype) {
        track.gated = true;
        track.gate = gate;
        track.archetype = archetype;
        track.allowed = allowed(play.world, track);
    }
    if (track.allowed) return true;
    if (!track.refused) fail("frame write refused on track " + std::to_string(track.id) + " for entity " +
                             std::to_string(track.target.id()) + " field " + track.field_path);
    track.refused = true;
    return false;
}

struct Stage::Impl {
    World& world;
    std::uint64_t serial = 0;
    std::vector<std::shared_ptr<Playback>> plays;
    std::unordered_map<std::uint64_t, scene::Mat4> worlds;
    std::unordered_map<std::uint64_t, std::uint64_t> seen;
    std::vector<std::uint64_t> hidden;
    std::vector<Entity> stack;
    std::vector<const detail::Track*> transforms;
    std::uint64_t frame = 0;
    const streaming::Residency* client = nullptr;
    std::uint64_t gate = 0;
    bool dirty = true, pose_dirty = false, had_poses = false;

    void refresh_gate() { gate = write_gate(world); }

    detail::Brain brain;
    explicit Impl(World& w) : world(w), brain(w) {}

    std::shared_ptr<Playback> find(Handle h) const {
        if (h.valid() && h.world == world.id())
            for (const auto& play : plays) if (play->handle == h) return play;
        return {};
    }

    scene::Mat4 shown(Entity entity) const {
        const auto it = worlds.find(entity.id());
        const auto stamp = seen.find(entity.id());
        if (it != worlds.end() && stamp != seen.end() && stamp->second == frame) return it->second;
        return entity.valid() ? scene::world_of(world, entity) : scene::Mat4{};
    }

    void hide(Entity root) {
        stack.push_back(root);
        while (!stack.empty()) {
            const Entity entity = stack.back();
            stack.pop_back();
            hidden.push_back(entity.id());
            for (auto ref : ecs::children_of(world, entity)) stack.push_back(Entity::from_id(ref.id));
        }
    }

    void transform(const detail::Track& track) {
        const auto parent = track.path ? track.path->entity : ecs::parent_of(world, track.target);
        const auto matrix = shown(parent) * scene::local_matrix(track.transform);
        const auto delta = matrix * shown(track.target).inverse();
        stack.push_back(track.target);
        while (!stack.empty()) {
            const Entity entity = stack.back();
            stack.pop_back();
            const auto value = entity == track.target ? matrix : delta * shown(entity);
            worlds[entity.id()] = value;
            seen[entity.id()] = frame;
            for (auto ref : ecs::children_of(world, entity)) stack.push_back(Entity::from_id(ref.id));
        }
    }

    bool queue_poses() {
        pose_dirty = false;
        const bool previous = had_poses;
        had_poses = false;
        for (auto& play : plays) {
            if (!play->started || play->reads) continue;
            for (auto& track : play->poses) {
                if (!world.alive(track.entity) || (play->state == State::Finished && !track.hold)) continue;
                if (!std::exchange(track.checked, true) &&
                    std::any_of(track.clips.begin(), track.clips.end(), [](const auto& take) { return take.sample.mirror; }) &&
                    !animation::can_mirror(world, track.entity)) {
                    detail::warn("animation track " + std::to_string(track.id) + " plays unmirrored: entity " +
                                 std::to_string(track.entity.id()) + " has no avatar that pairs left and right bones");
                    for (auto& take : track.clips) take.sample.mirror = false;
                }
                const auto t = play->position;
                track.samples.clear();
                Time tail = 0;
                for (const auto& clip : track.clips) {
                    if (clip.begin > t) break;
                    const bool held = track.hold || play->state == State::Held;
                    if (t >= clip.end && !(held && clip.end == track.end)) continue;
                    auto sample = clip.sample;
                    const auto elapsed = std::min(t, clip.end) - clip.begin;
                    sample.seconds = static_cast<float>((static_cast<double>(elapsed) + static_cast<double>(clip.offset)) / 1e9);
                    if (tail > clip.begin) {
                        const double ratio = static_cast<double>(elapsed) / static_cast<double>(tail - clip.begin);
                        const auto weight = static_cast<float>(tween::evaluate(clip.ease, std::min(1.0, ratio)));
                        sample.weight = std::clamp(weight, 0.0f, 1.0f);
                        for (auto& item : track.samples) item.weight *= 1 - sample.weight;
                    }
                    tail = std::max(tail, clip.end);
                    track.samples.push_back(sample);
                }
                if (track.samples.empty()) continue;
                if (animation::set_pose_override(world, track.entity, track.samples)) had_poses = true;
                else if (!track.warned) {
                    detail::warn("cannot pose entity " + std::to_string(track.entity.id()) + " from animation track " + std::to_string(track.id));
                    track.warned = true;
                }
            }
        }
        return previous || had_poses;
    }

    renderer::Renderer::PresentedFrame compose(renderer::Renderer::PresentedFrame base) {
        if (pose_dirty && queue_poses()) {
            animation::present_world(world, 0, 0);
            const auto pose = animation::presented(world);
            base.worlds = pose.worlds;
            base.shares = pose.shares;
        }
        ++frame;
        dirty = false;
        hidden.clear();
        transforms.clear();
        for (const auto& play : plays) {
            for (auto root : play->owned) {
                const bool shown = std::any_of(play->tracks.begin(), play->tracks.end(), [root](const auto& track) {
                    return track.target == root && track.active && track.mode == detail::Mode::Visible && track.visible;
                });
                if (!shown) hide(root);
            }
            for (const auto& track : play->tracks) {
                if (!track.active || !world.alive(track.target)) continue;
                if (track.mode == detail::Mode::Visible && !track.visible) hide(track.target);
                if (track.mode == detail::Mode::Transform) transforms.push_back(&track);
            }
        }
        std::sort(hidden.begin(), hidden.end());
        hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
        base.hidden = hidden;
        if (!transforms.empty()) {
            if (base.worlds) {
                for (const auto& [id, matrix] : *base.worlds) {
                    worlds[id] = matrix;
                    seen[id] = frame;
                }
            }
            std::sort(transforms.begin(), transforms.end(), [&](const auto* a, const auto* b) {
                return ecs::depth_of(world, a->target) < ecs::depth_of(world, b->target);
            });
            for (const auto* track : transforms) transform(*track);
            base.worlds = &worlds;
        }
        std::erase_if(worlds, [&](const auto& row) { return seen.find(row.first)->second != frame; });
        std::erase_if(seen, [&](const auto& row) { return row.second != frame; });
        return base;
    }

    static renderer::Renderer::PresentedFrame compose_world(const World& world, renderer::Renderer::PresentedFrame frame) {
        auto* stage = Stage::find(world);
        if (!stage) return frame;
        auto& impl = *stage->impl_;
        const bool shots = std::any_of(impl.plays.begin(), impl.plays.end(), [](const auto& play) {
            return !play->shots.clips.empty() || play->shots.aspect > 0;
        });
        if (shots || !impl.brain.outputs.empty() || impl.brain.cameras.any()) {
            frame.view = [](const World& w, const renderer::ExtractedCamera& gameplay, float aspect, bool is_frame, bool consume) {
                return Stage::find(w)->view(gameplay, aspect, is_frame, consume);
            };
        }
        return impl.compose(frame);
    }
};

namespace {
const bool registered = [] {
    ecs::on_world_destroy(&destroyed);
    sim::register_world_systems(&attach);
    detail::set_project_prefab(&detail::prefab_template);
    scripting::bindings::set_presented_composer(&Stage::Impl::compose_world);
    return true;
}();
}  // namespace

Stage::Stage(World& world) : impl_(std::make_unique<Impl>(world)) {}
Stage::~Stage() = default;

Stage& Stage::of(World& world) {
    auto& table = registry();
    const std::lock_guard lock(table.mutex);
    auto& stage = table.stages[world.id()];
    if (!stage) stage.reset(new Stage(world));
    return *stage;
}

Stage* Stage::find(const World& world) { return find(world.id()); }

Stage* Stage::find(std::uint64_t world_id) {
    auto& table = registry();
    const std::lock_guard lock(table.mutex);
    const auto it = table.stages.find(world_id);
    return it == table.stages.end() ? nullptr : it->second.get();
}

Handle Stage::prepare(const Document& doc, Settings settings) {
    if (!std::isfinite(settings.rate)) return {};
    const Handle handle{impl_->world.id(), ++impl_->serial};
    auto play = std::make_shared<Playback>(impl_->world, handle, std::move(settings));
    play->gate = &impl_->gate;
    impl_->refresh_gate();
    if (!play->prepare(doc)) {
        play->destroy();
        detail::fail("cannot prepare presentation sequence");
        return {};
    }
    play->state = State::Paused;
    play->residency = impl_->client;
    (void)play->ready();
    impl_->plays.push_back(play);
    impl_->dirty = impl_->pose_dirty = true;
    return handle;
}

Handle Stage::prepare(SequenceRef ref, Settings settings) {
    Document doc;
    if (!detail::load(settings, ref, doc)) return {};
    return prepare(doc, std::move(settings));
}

bool Stage::ready(Handle handle) const {
    const auto play = impl_->find(handle);
    return play && play->ready();
}

void Stage::finish_reading(Handle handle) {
    const auto play = impl_->find(handle);
    if (!play || !play->reads) return;
    const core::LoadWait held("a sequence's clips");
    jobs::wait_until(play->reads.get(), [&reads = *play->reads] { return reads.done.load(std::memory_order_acquire); });
}

bool Stage::black() const {
    return std::ranges::any_of(impl_->plays, [](const auto& play) {
        return !play->started && play->state == State::Playing && play->cover;
    });
}

void Stage::bind_residency(const streaming::Residency* client) {
    impl_->client = client;
    for (auto& play : impl_->plays) play->residency = client;
}

bool Stage::release(Handle handle, std::string_view name) {
    auto play = impl_->find(handle);
    return play && play->release_wait(name);
}

Handle Stage::play(const Document& doc, Settings settings) {
    const bool simulation_view = settings.simulation_view;
    const auto handle = prepare(doc, std::move(settings));
    if (handle.valid() && !simulation_view) pause(handle, false);
    return handle;
}

Handle Stage::play(SequenceRef ref, Settings settings) {
    Document doc;
    if (!detail::load(settings, ref, doc)) return {};
    return play(doc, std::move(settings));
}

Handle Stage::play(Entity director, Settings settings) {
    const auto* component = impl_->world.get_read<SequenceDirector>(director);
    if (!component || component->clock != Clock::Presentation) return {};
    settings.director = director;
    settings.wrap = component->wrap;
    settings.rate = component->rate;
    for (const auto& binding : component->bindings)
        settings.bindings.push_back({std::string(schema::intern_text(binding.name)), Entity::from_id(binding.entity.id)});
    return play(component->sequence, std::move(settings));
}

Entity Stage::binding(Handle handle, std::string_view name, std::uint32_t scope) const {
    const auto play = impl_->find(handle);
    if (!play || scope >= play->scopes.size()) return {};
    const auto entity = detail::find(play->scopes[scope], name);
    return impl_->world.alive(entity) ? entity : Entity{};
}

core::json::Array Stage::actions(Handle handle) const {
    auto play = impl_->find(handle);
    return play ? play->evaluator.actions() : core::json::Array{};
}

Handle Stage::playing_director(Entity entity) const noexcept {
    if (!entity.valid()) return {};
    for (const auto& play : impl_->plays)
        if (!play->notified && play->settings.director == entity) return play->handle;
    return {};
}

bool Stage::pause(Handle h, bool paused) {
    auto play = impl_->find(h);
    if (!play || (play->state != State::Playing && play->state != State::Paused)) return false;
    play->state = paused ? State::Paused : State::Playing;
    if (paused) play->suspend_audio();
    else if (!play->started) { impl_->dirty = impl_->pose_dirty = true; play->begin(); }
    else if (!play->sampling) play->hold_ui(play->panels);
    return true;
}
bool Stage::rate(Handle h, double speed) {
    auto play = impl_->find(h);
    if (!play || play->notified || !std::isfinite(speed)) return false;
    play->settings.rate = speed;
    if (speed <= 0) play->suspend_audio();
    return true;
}
double Stage::rate(Handle h) const noexcept {
    const auto play = impl_->find(h);
    return play ? play->settings.rate : 0;
}
bool Stage::advance(Handle h, Time delta_ns) {
    auto play = impl_->find(h);
    if (!play || delta_ns < 0 || play->notified || play->state != State::Playing) return false;
    impl_->dirty = true;
    impl_->refresh_gate();
    play->advance(delta_ns, delta_ns);
    return true;
}
bool Stage::sample(Handle h, Time time_ns) {
    auto play = impl_->find(h);
    if (!play || play->notified || play->state != State::Paused || time_ns < 0 || time_ns > play->duration || !play->ready()) return false;
    impl_->dirty = impl_->pose_dirty = true;
    impl_->refresh_gate();
    play->started = play->sampling = true;
    play->move(time_ns, Move::Preview);
    return true;
}
bool Stage::seek(Handle h, Time time_ns) {
    auto play = impl_->find(h);
    if (!play || play->notified) return false;
    impl_->dirty = impl_->pose_dirty = true;
    if (!play->ready()) return false;
    impl_->refresh_gate();
    play->started = true;
    play->remainder = 0;
    const auto at = std::clamp<Time>(time_ns, 0, play->duration);
    play->rewind_waits(at);
    play->move(at, Move::Seek);
    return true;
}
bool Stage::skip(Handle h) {
    auto play = impl_->find(h);
    if (!play || play->notified || play->state == State::Finished) return false;
    impl_->dirty = impl_->pose_dirty = true;
    impl_->refresh_gate();
    play->state = State::Finished;
    play->shots.skipped = true;
    play->shots.skipped_ns = play->position;
    const auto frame = impl_->brain.outputs.find(0);
    if (frame != impl_->brain.outputs.end() && frame->second.last_handle == h.serial)
        play->shots.outgoing = frame->second.displayed;
    play->move(play->duration, Move::Skip);
    if (play->state != State::Invalid) play->finish(Result::Skipped);
    return true;
}
bool Stage::stop(Handle h) {
    auto play = impl_->find(h);
    if (!play) return false;
    std::erase(impl_->plays, play);
    impl_->dirty = impl_->pose_dirty = true;
    impl_->refresh_gate();
    play->finish(Result::Stopped);
    return true;
}

State Stage::state(Handle h) const noexcept {
    const auto play = impl_->find(h);
    return play ? play->state : State::Invalid;
}
Time Stage::time(Handle h) const noexcept {
    const auto play = impl_->find(h);
    return play ? std::max<Time>(0, play->position) : 0;
}
Time Stage::duration(Handle h) const noexcept {
    const auto play = impl_->find(h);
    return play ? play->duration : 0;
}
bool Stage::hidden(Entity entity) const noexcept {
    if (impl_->dirty) (void)scripting::bindings::presented_frame(impl_->world);
    return std::binary_search(impl_->hidden.begin(), impl_->hidden.end(), entity.id());
}
scene::Mat4 Stage::world_matrix(Entity entity) const {
    if (impl_->dirty) (void)scripting::bindings::presented_frame(impl_->world);
    if (impl_->transforms.empty()) {
        const auto presented = animation::presented(impl_->world);
        if (presented.worlds) {
            const auto it = presented.worlds->find(entity.id());
            if (it != presented.worlds->end()) return it->second;
        }
    }
    return impl_->shown(entity);
}

renderer::ViewOverride Stage::view(const renderer::ExtractedCamera& gameplay, bool consume) const {
    return view(gameplay, gameplay.camera.aspect > 0 ? gameplay.camera.aspect : 16.0f / 9.0f, true, consume);
}

renderer::ViewOverride Stage::view(const renderer::ExtractedCamera& gameplay, float aspect,
                                   bool frame, bool consume) const {
    if (impl_->dirty) (void)scripting::bindings::presented_frame(impl_->world);
    return impl_->brain.view(impl_->world, *this, gameplay, aspect, frame, impl_->plays, consume);
}

void Stage::set_camera_state(schema::StringId state) { impl_->brain.camera_state = state; }
schema::StringId Stage::camera_state() const noexcept { return impl_->brain.camera_state; }

bool Stage::emit_camera_impulse(Entity camera, schema::Vec3 translation, schema::Vec3 rotation,
                                std::int64_t duration_ns, std::uint32_t seed) {
    const auto finite = [](schema::Vec3 value) {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    };
    if (!impl_->world.alive(camera) || !impl_->world.has<VirtualCamera>(camera) ||
        !impl_->world.has<character::CameraImpulse>(camera) ||
        duration_ns <= 0 || duration_ns > 10'000'000'000 || !finite(translation) || !finite(rotation) ||
        impl_->brain.impacts.size() >= 64) return false;
    impl_->brain.impacts.push_back({camera, translation, rotation, impl_->brain.elapsed, duration_ns, seed});
    return true;
}

void Stage::present_simulation(Handle h, Time time_ns, std::uint64_t cycle, bool finished) {
    auto play = impl_->find(h);
    if (!play || !play->settings.simulation_view || play->notified) return;
    impl_->refresh_gate();
    (void)play->ready();
    if (!play->started) {
        play->started = true;
        play->hold_ui(play->panels);
    }
    if (play->cycle != cycle) {
        if (play->position >= 0) play->move(play->duration, Move::Play);
        play->position = -1;
        play->cycle = cycle;
    }
    const auto at = std::clamp<Time>(time_ns, 0, play->duration);
    if (play->position != at) play->move(at, Move::Play);
    if (play->ui) play->refresh_subtitles();
    if (finished) play->finish(Result::Finished);
    impl_->dirty = impl_->pose_dirty = true;
}

void Stage::queue_poses() { (void)impl_->queue_poses(); }

void Stage::advance(Time scaled_ns, Time real_ns) {
    auto& elapsed = impl_->brain.elapsed;
    elapsed += std::clamp<Time>(real_ns, 0, INT64_MAX - elapsed);
    std::erase_if(impl_->brain.impacts, [elapsed](const detail::Brain::Impact& impact) {
        return elapsed - impact.begin >= impact.duration;
    });
    impl_->dirty = impl_->pose_dirty = true;
    impl_->refresh_gate();
    std::int64_t writes = 0, playing = 0, evaluated = 0;
    const auto limit = impl_->serial;
    std::size_t index = 0;
    while (index < impl_->plays.size()) {
        auto play = impl_->plays[index];
        if (play->handle.serial > limit) break;
        if (play->shots.skipped)
            play->shots.since_skip += std::clamp<Time>(real_ns, 0, INT64_MAX - play->shots.since_skip);
        if (play->state == State::Playing) {
            ++playing;
            play->advance(play->scaled ? scaled_ns : real_ns, real_ns);
        }
        if (play->started && play->ui && !play->sampling && !play->notified) play->refresh_subtitles();
        writes += std::exchange(play->writes, 0);
        evaluated += std::exchange(play->evaluated, 0);
        if (index >= impl_->plays.size() || impl_->plays[index] != play) continue;
        const bool viewed = std::ranges::any_of(impl_->brain.outputs, [&](const auto& row) {
            return row.second.last_handle == play->handle.serial;
        });
        if (play->notified && play->state == State::Finished && !play->lingers() && !viewed) {
            impl_->plays.erase(impl_->plays.begin() + static_cast<std::ptrdiff_t>(index));
            play->finish(Result::Stopped);
        } else ++index;
    }
    core::counter("sequencer-playing", "sequencer", playing);
    core::counter("sequencer-tracks", "sequencer", evaluated);
    core::counter("sequencer-frame-writes", "sequencer", writes);
}

namespace {
bool play_probe() {
    const auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[{"id":1,"type":"transform","target":"ship",
        "position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[8,0,0]}]}]})";
    Document document;
    std::string error;
    if (!load_document(bytes, "play.sequence.json", document, error) || !document.issues.empty()) return false;
    World world;
    auto& stage = Stage::of(world);
    const auto ship = world.create<scene::Transform>();
    Settings settings;
    settings.bindings.push_back({"ship", ship});
    const auto handle = stage.play(document, std::move(settings));
    return handle.valid() && stage.seek(handle, 50) && stage.world_matrix(ship).m[12] == 4 &&
           world.get_read<scene::Transform>(ship)->position.x == 0 && stage.stop(handle);
}
JAGE_TEST_SCENE_PROBE("play", "sequencer", play_probe);
}  // namespace
}  // namespace jage::sequencer
