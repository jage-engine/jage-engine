#include "jage/sequencer/simulation.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <unordered_map>

#include "simulation_source.hpp"
#include "world_tracks.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/override.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scripting/project_assets.hpp"
#include "jage/sim/sim.hpp"

using SequenceOriginal = jage::sequencer::SequenceOriginal;
using SequencePlayer = jage::sequencer::SequencePlayer;
using SequenceSignal = jage::sequencer::SequenceSignal;
using SequenceAction = jage::sequencer::SequenceAction;

JAGE_STRUCT_IMPL(SequenceOriginal, 1) {
    JAGE_FIELD(track).doc("track id in its document");
    JAGE_FIELD(target); JAGE_FIELD(field).doc("component type and byte offset of the restored field");
    JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(w);
    JAGE_FIELD(captured);
}
JAGE_COMPONENT_IMPL(SequencePlayer, 1) {
    JAGE_FIELD(sequence).doc("asset of the current simulation play");
    JAGE_FIELD(time_ns).doc("last fixed-step time in nanoseconds, negative before the first step");
    JAGE_FIELD(remainder).doc("fractional nanoseconds carried by the signed rate");
    JAGE_FIELD(cycle).doc("number of wraps");
    JAGE_FIELD(paused); JAGE_FIELD(finished);
    JAGE_FIELD(originals).doc("captured fields of tracks that restore on release");
}
JAGE_EVENT_IMPL(SequenceSignal, 1) {
    JAGE_FIELD(director); JAGE_FIELD(name); JAGE_FIELD(payload); JAGE_FIELD(step);
}
JAGE_EVENT_IMPL(SequenceAction, 1) {
    JAGE_FIELD(director); JAGE_FIELD(name); JAGE_FIELD(args); JAGE_FIELD(step);
    JAGE_FIELD(local_ns); JAGE_FIELD(phase).doc("fire, enter, update or exit");
}

struct SequenceSpawn {
    jage::schema::EntityRef director{}, parent{}, prefab{}, instance{};
    std::uint64_t cycle = 0;
    std::int64_t start_ns = 0, end_ns = 0;
};
JAGE_COMPONENT(SequenceSpawn, 1) {
    b.internal();
    JAGE_FIELD(director); JAGE_FIELD(parent); JAGE_FIELD(prefab); JAGE_FIELD(instance);
    JAGE_FIELD(cycle); JAGE_FIELD(start_ns); JAGE_FIELD(end_ns);
}

JAGE_SYSTEM("sequencer.step", "sequencer") {
    s.group(jage::schema::SystemGroup::Simulation).order(-500)
        .reads<jage::sequencer::SequenceDirector>().writes<SequencePlayer, jage::scene::Transform, jage::scene::WorldPosition>()
        .doc("advance local simulation directors and emit their typed actions and signals");
}

JAGE_SYSTEM("sequencer.spawn", "sequencer") {
    s.group(jage::schema::SystemGroup::Simulation).order(-499)
        .reads<SequencePlayer>().writes<SequenceSpawn>().doc("resolve ordered prefab requests and release elapsed instances");
}

namespace jage::sequencer {
namespace {
using namespace detail;

struct Sources {
    const World* world = nullptr;
    assets::Database* database = nullptr;
    std::unordered_map<std::uint64_t, Document> documents;
    std::unordered_map<std::uint64_t, Entity> prefabs;
    std::unordered_map<std::uint64_t, std::vector<std::vector<Binding>>> scopes;
    std::vector<SequenceSignal> signals;
    std::vector<SequenceAction> actions;
    std::uint64_t generation = 0, frame = 0;
};
struct Registry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::unique_ptr<Sources>> worlds;
    ProjectPrefab prefab = nullptr;
};
Registry& registry() {
    static auto* instance = new Registry;
    return *instance;
}
Sources& sources(const World& world) {
    auto& r = registry();
    const std::lock_guard lock(r.mutex);
    auto& out = r.worlds[world.id()];
    if (!out) {
        out = std::make_unique<Sources>();
        out->world = &world;
    }
    return *out;
}
void release(World& world) {
    auto& r = registry();
    const std::lock_guard lock(r.mutex);
    r.worlds.erase(world.id());
}
Entity prefab(World& world, Sources& src, std::uint64_t id, std::shared_ptr<const void>& keep) {
    const auto it = src.prefabs.find(id);
    if (it != src.prefabs.end()) return it->second;
    return registry().prefab ? registry().prefab(world, id, keep) : Entity{};
}
void warning(std::string message) { core::emit(core::Severity::Warning, "sequencer", message); }

struct WorldTrack {
    Track data;
    std::vector<animation::Clip> motions;
    std::vector<bool> mirrored;
};

struct Plan {
    std::uint64_t asset_id = 0, generation = 0;
    Time duration = 0;
    Evaluator evaluator;
    std::vector<WorldTrack> tracks;
    std::vector<SequenceBinding> bindings;
    std::vector<std::vector<Binding>> scopes;
    bool valid = false;
    bool matches(const SequenceDirector& d, const Sources& src) const {
        if (d.sequence.id != asset_id || generation != src.generation || bindings.size() != d.bindings.size()) return false;
        for (std::size_t i = 0; i < bindings.size(); ++i)
            if (bindings[i].entity.id != d.bindings[i].entity.id || bindings[i].name != d.bindings[i].name) return false;
        return true;
    }
};

struct Compile {
    World& world;
    Sources& src;
    Plan& plan;
    std::vector<StateTrack> states;
    std::vector<ActionClip> actions;
    std::deque<std::string> names;
    std::vector<std::uint64_t> ancestors;
    std::size_t remaining = kMaxDocumentBytes;

    bool bind(const Json& item, WorldTrack& row, std::span<const Binding> bindings) {
        auto& t = row.data;
        const auto type = text(item, "type");
        if (type == "transform") return bind_transform(world, item, t, bindings);
        if (type == "property") {
            t.mode = Mode::Property;
            if (text(item, "after") == "restore") t.after = After::Restore;
            std::string error;
            t.field_path = text(item, "path");
            return tween::bind_field(t.field_path, t.field, error) && t.field.type != ecs::type_id<SequencePlayer>() &&
                   t.field.type != ecs::type_id<SequenceDirector>() && t.field.type != ecs::type_id<scene::LocalToWorld>() &&
                   read_keys(get(item, "keys"), t.field.kind, t.keys);
        }
        const auto mode = text(item, "mode");
        if (type == "animation") t.mode = Mode::Motion;
        else if (mode == "enabled") t.mode = Mode::Enabled;
        else if (mode == "spawn") t.mode = Mode::Spawn;
        else return false;
        const auto& clips = get(item, "clips").as_array();
        const auto limit = t.offset + (t.end - t.begin);
        for (const auto& clip : clips) {
            const auto start = get(clip, "start_ns").as_int();
            const auto stop = clip.find("end_ns") ? std::min(get(clip, "end_ns").as_int(), limit) : limit;
            const auto lo = std::max(start, t.offset);
            if (lo >= stop) continue;
            Window window{t.begin + (lo - t.offset), t.begin + (stop - t.offset)};
            window.offset = clip_offset(clip, lo - start);
            if (t.mode == Mode::Spawn) {
                window.prefab = prefab(world, src, asset(clip, "prefab"), window.keep);
                if (!world.alive(window.prefab)) return false;
            } else if (type == "animation") {
                if (text(clip, "root_motion") != "world") continue;
                if (!animation::copy_clip(asset(clip, "clip"), row.motions.emplace_back())) return false;
                row.mirrored.push_back(get(clip, "mirror").as_bool());
            }
            t.clips.push_back(window);
        }
        return true;
    }

    bool append(SequenceRef ref, std::span<const Binding> bindings, Time begin, Time length, Time skip) {
        if (ancestors.size() >= kMaxSequenceDepth || std::find(ancestors.begin(), ancestors.end(), ref.id) != ancestors.end())
            return false;
        Document doc;
        std::string error;
        if (!simulation_document(world, ref, doc, error)) { warning(error); return false; }
        if (ancestors.empty()) {
            if (text(doc.root, "clock") != "simulation") {
                warning("sequence clock mismatch: the document's clock is presentation, the director's is simulation");
                return false;
            }
            plan.duration = doc.duration_ns();
        }
        if (skip > doc.duration_ns()) {
            warning("offset past the end of sequence " + assets::AssetId{ref.id}.str());
            return true;
        }
        length = std::min(length, doc.duration_ns() - skip);
        const auto limit = skip + length;
        const auto at = [&](Time local) { return begin + (local - skip); };
        ancestors.push_back(ref.id);
        const auto scope = static_cast<std::uint32_t>(plan.scopes.size());
        plan.scopes.emplace_back(bindings.begin(), bindings.end());
        const auto& items = get(doc.root, "tracks").as_array();
        for (const auto index : doc.tracks) {
            if (index >= items.size() || remaining < sizeof(WorldTrack)) return false;
            remaining -= sizeof(WorldTrack);
            const auto& item = items[index];
            const auto type = text(item, "type");
            const auto id = get(item, "id").as_uint();
            if (type == "action" || type == "sequence") {
                const auto& clips = get(item, "clips").as_array();
                for (const auto& clip : clips) {
                    const auto from = get(clip, "start_ns").as_int();
                    const bool bounded = clip.find("end_ns") != nullptr;
                    const auto lo = std::max(from, skip);
                    const auto to = bounded ? std::min(limit, get(clip, "end_ns").as_int()) : limit;
                    if (lo > limit || (type == "action" && bounded && from == limit) || (from < skip && ((type == "action" && !bounded) || to <= skip))) continue;
                    if (type == "sequence") {
                        std::vector<Binding> mapped;
                        const auto& entries = get(clip, "bindings").as_object();
                        for (const auto& [key, name] : entries) mapped.push_back({key, find(bindings, name.as_string())});
                        if (!append(SequenceRef{asset(clip, "sequence")}, mapped, at(lo), to - lo, clip_offset(clip, lo - from))) return false;
                    } else {
                        names.emplace_back(text(clip, "action"));
                        ActionClip action{id, at(lo), at(bounded ? to : lo), names.back()};
                        action.scope = scope;
                        if (clip.find("args")) action.args = get(clip, "args");
                        actions.push_back(std::move(action));
                    }
                }
                continue;
            }
            if (type != "transform" && type != "property" && type != "activation" && type != "animation") continue;
            if (type == "activation" && text(item, "mode") != "enabled" && text(item, "mode") != "spawn") continue;
            WorldTrack row;
            auto& t = row.data;
            t.begin = begin;
            t.end = begin + length;
            t.offset = skip;
            t.id = id;
            t.target = find(bindings, text(item, "target"));
            if (!t.target.valid() || !bind(item, row, bindings)) {
                warning("cannot bind simulation track " + std::to_string(id));
                continue;
            }
            const auto* registered = track_types.find(type);
            if (!registered) return false;
            states.push_back({plan.tracks.size(), registered->name});
            plan.tracks.push_back(std::move(row));
        }
        ancestors.pop_back();
        return true;
    }

    void prepare(const SequenceDirector& director) {
        plan = {};
        plan.asset_id = director.sequence.id;
        plan.generation = src.generation;
        plan.bindings.assign(director.bindings.begin(), director.bindings.end());
        std::vector<Binding> supplied;
        for (const auto& entry : plan.bindings)
            supplied.push_back({std::string(schema::intern_text(entry.name)), Entity::from_id(entry.entity.id)});
        plan.valid = append(director.sequence, supplied, 0, INT64_MAX, 0) && plan.evaluator.prepare(states, actions);
        if (!plan.valid) {
            plan.tracks.clear();
            warning("cannot prepare simulation sequence " + assets::AssetId{director.sequence.id}.str());
        }
    }
};

void motion(World& world, WorldTrack& row, Interval interval) {
    using namespace animation;
    auto& t = row.data;
    auto* transform = world.get<scene::Transform>(t.target);
    if (!transform) return;
    for (std::size_t index = 0; index < t.clips.size(); ++index) {
        const auto i = interval.to_ns < interval.from_ns ? t.clips.size() - 1 - index : index;
        const auto& clip = t.clips[i];
        const auto a = std::clamp(interval.from_ns, clip.start, clip.end) - clip.start;
        const auto b = std::clamp(interval.to_ns, clip.start, clip.end) - clip.start;
        if (a == b) continue;
        const auto local = [&](Time x) { return x > INT64_MAX - clip.offset ? INT64_MAX : x + clip.offset; };
        auto delta = root_motion(row.motions[i], static_cast<float>(local(std::min(a, b))) * 1e-9f,
                                 static_cast<float>(local(std::max(a, b))) * 1e-9f);
        if (row.mirrored[i]) {
            delta.position.x = -delta.position.x;
            delta.rotation.y = -delta.rotation.y;
            delta.rotation.z = -delta.rotation.z;
        }
        if (a > b) {
            delta.rotation = qconj(delta.rotation);
            delta.position = qrotate(delta.rotation, mul(delta.position, -1.0f));
        }
        transform->position = add(transform->position, qrotate(transform->rotation, mul(transform->scale, delta.position)));
        transform->rotation = qnormalize(qmul(transform->rotation, delta.rotation));
    }
    (void)scene::follow_transform(world, t.target);
}

struct Step {
    World& world;
    Sources& src;
    Plan& plan;
    Entity entity;
    SequencePlayer& player;
    std::uint64_t tick;

    SequenceOriginal* original(const Track& t) {
        const auto field = t.field.type ^ (static_cast<std::uint64_t>(t.field.offset) << 48);
        for (auto& saved : player.originals)
            if (saved.track == t.id && saved.target.id == t.target.id() && saved.field == field) return &saved;
        return nullptr;
    }
    void restore(std::size_t i) {
        const auto& t = plan.tracks[i].data;
        auto* saved = original(t);
        if (!saved) return;
        if (saved->captured)
            if (auto* data = world.get(t.target, t.field.type))
                tween::write_field(data, t.field, tween::value(saved->x, saved->y, saved->z, saved->w));
        player.originals.erase(saved);
    }
    void evaluate(std::size_t i, Interval interval) {
        auto& row = plan.tracks[i];
        auto& t = row.data;
        const auto now = interval.to_ns;
        if (!world.alive(t.target)) return;
        if (t.mode == Mode::Motion) { motion(world, row, interval); return; }
        if (now < t.begin || now > t.end) { restore(i); return; }
        if (t.mode == Mode::Transform) {
            if (auto* transform = world.get<scene::Transform>(t.target)) {
                transform_at(t, world, *transform, now - t.begin + t.offset);
                *transform = t.transform;
                (void)scene::follow_transform(world, t.target);
            }
        } else if (t.mode == Mode::Property) {
            auto* data = world.get(t.target, t.field.type);
            if (!data) return;
            if (t.after == After::Restore && !original(t)) {
                const auto v = tween::read_field(data, t.field);
                const auto field = t.field.type ^ (static_cast<std::uint64_t>(t.field.offset) << 48);
                player.originals.push_back({t.id, {t.target.id()}, field, v.v[0], v.v[1], v.v[2], v.v[3], true});
            }
            tween::write_field(data, t.field, tween::sample(t.keys, now - t.begin + t.offset));
        } else if (t.mode == Mode::Enabled) {
            const bool enabled = std::any_of(t.clips.begin(), t.clips.end(), [&](const Window& clip) {
                return now >= clip.start && now < clip.end;
            });
            if (world.enabled(t.target) != enabled) world.commands().set_enabled(t.target, enabled);
        } else if (t.mode == Mode::Spawn) {
            for (const auto& clip : t.clips) {
                if (interval.from_ns >= clip.start || now < clip.start || now >= clip.end) continue;
                auto& commands = world.commands();
                const auto request = commands.create<SequenceSpawn>();
                commands.set(request, SequenceSpawn{{entity.id()}, {t.target.id()}, {clip.prefab.id()}, {}, player.cycle, clip.start, clip.end});
            }
        }
    }

    static void state(const TrackFrame& frame, tween::Value) {
        static_cast<Step*>(frame.context.user)->evaluate(static_cast<std::size_t>(frame.id), frame.move);
    }
    static void signal(void* user, std::string_view name, std::string_view payload) {
        auto& step = *static_cast<Step*>(user);
        step.src.signals.push_back({{step.entity.id()}, schema::intern(name), schema::intern(payload), step.tick});
    }
    static void event(const ActionCall& call) {
        auto& step = *static_cast<Step*>(call.context.user);
        step.src.actions.push_back({{step.entity.id()}, schema::intern(call.name), schema::intern(call.encoded),
                                    step.tick, call.local_ns, static_cast<std::uint8_t>(call.phase)});
    }
    static Entity resolve(void* user, std::uint32_t scope, std::string_view name) {
        const auto& step = *static_cast<const Step*>(user);
        if (scope >= step.plan.scopes.size()) return {};
        const auto entity = find(step.plan.scopes[scope], name);
        return step.world.alive(entity) ? entity : Entity{};
    }
    void move(Time to) {
        plan.evaluator.evaluate({player.time_ns, to}, Context{this, signal, state, Tier::Simulation, false, event, &world, {}, entity, resolve});
        player.time_ns = to;
    }
    void advance(const SequenceDirector& d, Time ns) {
        if (player.finished || player.paused) return;
        const auto exact = static_cast<double>(ns) * d.rate + player.remainder;
        if (!std::isfinite(exact) || std::abs(exact) >= static_cast<double>(INT64_MAX)) {
            player.finished = true;
            warning("simulation rate exceeds the time domain");
            return;
        }
        Time delta = static_cast<Time>(exact);
        player.remainder = exact - static_cast<double>(delta);
        const bool forward = d.rate >= 0;
        if (player.time_ns < 0 && !forward) player.time_ns = plan.duration;
        if (player.time_ns > plan.duration) player.time_ns = plan.duration;
        const auto start = std::max<Time>(0, player.time_ns);
        Time distance = forward ? plan.duration - start : -start;
        if (d.wrap == Wrap::Loop && plan.duration > 0 && std::abs(delta) / plan.duration > 65536) {
            player.finished = true;
            warning("too many sequence wraps in one step");
            return;
        }
        while (forward ? delta >= distance : delta <= distance) {
            move(forward ? plan.duration : 0);
            if (!plan.duration || d.wrap != Wrap::Loop) {
                if (d.wrap != Wrap::Hold)
                    for (std::size_t i = 0; i < plan.tracks.size(); ++i) restore(i);
                player.finished = true;
                return;
            }
            ++player.cycle;
            delta -= distance;
            player.time_ns = forward ? -1 : plan.duration;
            distance = forward ? plan.duration : -plan.duration;
        }
        move(std::max<Time>(0, player.time_ns) + delta);
    }
};

struct Driver {
    sim::Simulation& sim;
    Sources& src;
    ecs::Query directors, spawns;
    std::unordered_map<std::uint64_t, Plan> plans;
    std::vector<Entity> work;
    static ecs::QueryDesc with(ecs::TypeId type) {
        ecs::QueryDesc desc;
        desc.all.push_back(type);
        return desc;
    }
    explicit Driver(sim::Simulation& simulation)
        : sim(simulation), src(sources(simulation.world())), directors(simulation.world(), with(ecs::type_id<SequenceDirector>())),
          spawns(simulation.world(), with(ecs::type_id<SequenceSpawn>())) {}

    void step(World& world, const sim::Tick& tick) {
        JAGE_PROFILE_ZONE("sequencer.step", "sequencer");
        const auto frame = sim.stats().frames;
        if (frame == 0 || frame != src.frame) {
            src.signals.clear();
            src.actions.clear();
            src.frame = frame;
        }
        std::erase_if(plans, [&](const auto& pair) {
            if (world.has<SequenceDirector>(Entity::from_id(pair.first))) return false;
            src.scopes.erase(pair.first);
            return true;
        });
        work.clear();
        directors.each_chunk([&](ecs::ChunkView& chunk) {
            const auto data = chunk.get_read<SequenceDirector>();
            for (std::uint32_t i = 0; i < chunk.count; ++i)
                if (chunk.enabled(i) && data[i].clock == Clock::Simulation) work.push_back(chunk.entities()[i]);
        });
        std::sort(work.begin(), work.end(), [](Entity a, Entity b) { return a.id() < b.id(); });
        for (auto entity : work) {
            const auto* d = world.get_read<SequenceDirector>(entity);
            if (!d) continue;
            auto* stored = world.get<SequencePlayer>(entity);
            if (!stored && !d->play_on_start) continue;
            SequencePlayer initial;
            auto& player = stored ? *stored : initial;
            if (player.sequence.id != d->sequence.id) {
                player = {};
                player.sequence = d->sequence;
            }
            if (player.finished) continue;
            auto& plan = plans[entity.id()];
            if (!plan.matches(*d, src)) {
                Compile compiler{world, src, plan, {}, {}, {}, {}};
                compiler.prepare(*d);
                src.scopes[entity.id()] = plan.scopes;
            }
            if (!plan.valid) player.finished = true;
            else Step{world, src, plan, entity, player, tick.step}.advance(*d, tick.dt_ns);
            if (!stored) world.commands().set(entity, player);
        }
    }

    void spawn(World& world) {
        work.clear();
        spawns.each_chunk([&](ecs::ChunkView& chunk) {
            for (std::uint32_t i = 0; i < chunk.count; ++i) work.push_back(chunk.entities()[i]);
        });
        std::sort(work.begin(), work.end(), [](Entity a, Entity b) { return a.id() < b.id(); });
        for (auto entity : work) {
            const auto request = *world.get_read<SequenceSpawn>(entity);
            const auto director = Entity::from_id(request.director.id);
            const auto parent = Entity::from_id(request.parent.id);
            const auto instance = Entity::from_id(request.instance.id);
            const auto* p = world.get_read<SequencePlayer>(director);
            if (!p || !world.has<SequenceDirector>(director) || !world.alive(parent) ||
                p->cycle != request.cycle || p->time_ns < request.start_ns || p->time_ns >= request.end_ns) {
                if (world.alive(instance)) ecs::destroy_subtree(world, instance);
                world.commands().destroy(entity);
            } else if (!instance.valid()) {
                const auto made = ecs::instantiate_subtree(world, Entity::from_id(request.prefab.id));
                if (!made.valid() || !ecs::set_parent(world, made, parent)) {
                    if (made.valid()) ecs::destroy_subtree(world, made);
                    world.commands().destroy(entity);
                } else world.get<SequenceSpawn>(entity)->instance.id = made.id();
            }
        }
    }
};

std::shared_ptr<void> attach(sim::Simulation& sim) {
    auto owner = std::make_shared<Driver>(sim);
    auto step = sim::declared("sequencer.step");
    step.user = owner.get();
    step.main = [](World& world, const sim::Tick& tick, void* user) { static_cast<Driver*>(user)->step(world, tick); };
    auto spawn = sim::declared("sequencer.spawn");
    spawn.user = owner.get();
    spawn.main = [](World& world, const sim::Tick&, void* user) { static_cast<Driver*>(user)->spawn(world); };
    std::string error;
    const auto first = sim.add(std::move(step), &error);
    if (first == sim::kNoSystem || sim.add(std::move(spawn), &error) == sim::kNoSystem) {
        if (first != sim::kNoSystem) (void)sim.remove(first);
        core::emit(core::Severity::Error, "sequencer", error);
        return {};
    }
    return owner;
}
const bool attached = [] {
    ecs::on_world_destroy(release);
    sim::register_world_systems(attach);
    return true;
}();
}  // namespace

void detail::set_project_prefab(ProjectPrefab resolve) { registry().prefab = resolve; }

bool detail::simulation_document(const World& world, SequenceRef ref, Document& out, std::string& error) {
    const auto& src = sources(world);
    const auto it = src.documents.find(ref.id);
    if (it != src.documents.end()) { out = it->second; return true; }
    auto* database = src.database != nullptr ? src.database : scripting::project_assets();
    if (database) return load_asset(*database, ref, out, error);
    error = "no project for simulation sequence " + assets::AssetId{ref.id}.str();
    return false;
}
void register_sequence(ecs::World& world, SequenceRef ref, const Document& doc) {
    auto& src = sources(world);
    src.documents[ref.id] = doc;
    ++src.generation;
}
void register_prefab(ecs::World& world, std::uint64_t id, ecs::Entity root) {
    auto& src = sources(world);
    src.prefabs[id] = root;
    ++src.generation;
}
void bind_sequences(ecs::World& world, assets::Database* database) {
    auto& src = sources(world);
    src.database = database;
    ++src.generation;
}
std::span<const SequenceSignal> signals(const ecs::World& world) { return sources(world).signals; }
std::span<const SequenceAction> simulation_actions(const ecs::World& world) { return sources(world).actions; }
ecs::Entity simulation_binding(std::uint64_t world_id, ecs::Entity director, std::uint32_t scope, std::string_view name) {
    auto& r = registry();
    const std::lock_guard lock(r.mutex);
    const auto found = r.worlds.find(world_id);
    if (found == r.worlds.end()) return {};
    const auto& src = *found->second;
    const auto it = src.scopes.find(director.id());
    if (it == src.scopes.end() || scope >= it->second.size()) return {};
    const auto entity = find(it->second[scope], name);
    return src.world && src.world->alive(entity) ? entity : ecs::Entity{};
}
}  // namespace jage::sequencer
