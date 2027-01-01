// The world of a hosted server: streaming, the chunks' stored states, content patches and the release gate (manual 33).
#include "jage/persist/hosted_world.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/build/build.hpp"
#include "jage/build/player_key.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/cloud_ground.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/streaming/streamed_world.hpp"
#include "jage/persist/worker.hpp"

namespace jage::persist {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;
using replication::NetActor;
using replication::NetActorKind;
using replication::NetAdmission;
using replication::NetEventSource;

constexpr std::string_view kAppliedKey = "content/applied";  // the release the last patch applied

double seconds_now() { return static_cast<double>(platform::monotonic_ns()) / 1e9; }

std::string hex32(const std::uint8_t (&w)[32]) {
    core::Sha256 h;
    std::memcpy(h.bytes.data(), w, 32);
    return h.hex();
}
}  // namespace

void stop_motor(physics::CharacterMotor& motor) noexcept {
    motor.planar_velocity = {};
    motor.vertical_velocity = 0;
    motor.velocity = {};
    motor.ground = {};
    motor.ground_local = {};
    motor.carrier = {};
    motor.carried_velocity = {};
}

// a build may ship a loose project.json beside its signed manifest (build.loose)
static bool is_build(std::string_view content) {
    return !content.empty() && (platform::exists(platform::join(content, "manifest.sig")) || !platform::exists(platform::join(content, "project.json")));
}

bool open_hosted_project(scene::Project& project, std::string_view folder, std::string& error) {
    const std::string content = build::content_directory(folder);
    if (content.empty()) return project.open(folder, error);
    error = std::string(folder) + " is a build, not a project: a game hosted from its own server build names the build's content folder " + content +
            " as the project (Application.DataPath, mounted while the game runs) and the build's folder as content_base (Application.LooseDataPath)";
    return false;
}

// A server build's packages under an applied content patch: a chunk whose package the patch kept from the build, the rest from the hash cache.
struct PatchedPackages {
    streaming::PackageReader base;
    std::vector<core::Sha256> base_hash, hash;
    const HashCache* cache = nullptr;

    static bool read(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
        const PatchedPackages& p = *static_cast<const PatchedPackages*>(context);
        if (chunk >= p.hash.size()) { error = "no chunk " + std::to_string(chunk); return false; }
        if (p.hash[chunk] == p.base_hash[chunk]) return p.base.read(p.base.context, chunk, out, error);
        if (p.cache->get(p.hash[chunk], out)) return true;
        error = "the patched package " + p.hash[chunk].hex() + " of chunk " + std::to_string(chunk) + " is not in the hash cache";
        return false;
    }
};

static std::vector<core::Sha256> server_hashes(const streaming::WorldIndex& index) {
    std::vector<core::Sha256> out(index.unit_count());
    for (std::uint32_t c = 0; c < index.unit_count(); ++c)
        if (const streaming::PackageEntry* e = index.package(streaming::PackageTarget::Server, c); e != nullptr && e->present()) std::memcpy(out[c].bytes.data(), e->sha256, 32);
    return out;
}

// Where a streamed world's index and packages come from: a server build through the build library (with the updater's patch over it),
// or a project folder baked into memory (its reads go through the updater's mount).
struct WorldSource {
    streaming::OpenedBuild build;
    std::unique_ptr<streaming::MemoryWorld> memory;
    std::unique_ptr<streaming::WorldIndex> index;
    std::unique_ptr<PatchedPackages> patched;
    streaming::PackageReader reader;
    std::vector<std::uint8_t> far_terrain;  // empty without terrain

    bool open(const scene::Project& project, std::string_view world, std::string_view content, const Updater* updater, std::string& error) {
        if (is_build(content)) {
            const streaming::BuildOpener opener = streaming::build_opener();
            if (opener == nullptr) { error = "this binary cannot open the server build " + std::string(content) + " (no build library)"; return false; }
            if (!opener(content, world, build, error)) return false;
            index = std::make_unique<streaming::WorldIndex>();
            if (!streaming::WorldIndex::parse(build.index, *index, error)) return false;
            far_terrain = std::move(build.far_terrain);
            reader = build.reader;
            return updater == nullptr || patch(*updater, world, error);
        }
        memory = std::make_unique<streaming::MemoryWorld>();
        if (!streaming::bake_memory_world(project, world, *memory, error, &far_terrain)) {
            if (!platform::read_only_root(project.folder()).empty())
                error += "; " + std::string(project.folder()) + " is a build's content, whose chunks are packages: name the build's folder as content_base";
            return false;
        }
        index = std::make_unique<streaming::WorldIndex>(memory->parsed);
        reader = memory->reader();
        return true;
    }

    // The server index's path of `world` in a manifest, empty when it names none.
    static std::string index_path(const Value& manifest, std::string_view world) {
        const Value* worlds = manifest.find("worlds");
        std::string path;
        if (worlds != nullptr && worlds->type() == core::json::Type::Array)
            for (const Value& w : worlds->as_array()) {
                const Value* name = w.find("name");
                const Value* target = w.find("target");
                const Value* at = w.find("index");
                if (name != nullptr && target != nullptr && at != nullptr && name->as_string() == world && target->as_string() == "server") path = at->as_string();
            }
        return path;
    }

    // The applied patch's index of the world when it changed it; the build's packages a patched chunk no longer names are never read.
    bool patch(const Updater& updater, std::string_view world, std::string& error) {
        const std::string path = index_path(updater.manifest(), world);
        if (path.empty()) return true;
        std::vector<std::uint8_t> bytes;
        bool from_base = false;
        if (!updater.read(path, bytes, from_base, error)) return from_base;
        auto next = std::make_unique<streaming::WorldIndex>();
        if (!streaming::WorldIndex::parse(bytes, *next, error)) { error = "the patched index " + path + ": " + error; return false; }
        if (next->unit_count() != index->unit_count()) { error = "the patched index of world " + std::string(world) + " changes the chunk count: that is a build patch"; return false; }
        std::string none;
        if (std::vector<std::uint8_t> land; updater.read(streaming::far_terrain_path(path), land, from_base, none)) far_terrain = std::move(land);
        patched = std::make_unique<PatchedPackages>();
        patched->base = reader;
        patched->base_hash = server_hashes(*index);
        patched->hash = server_hashes(*next);
        patched->cache = &updater.cache();
        index = std::move(next);
        reader = streaming::PackageReader{&PatchedPackages::read, nullptr, patched.get()};
        return true;
    }
};

// What a patch carries between the fetcher and the tick.
struct HostedWorld::PatchRun {
    UpdatePlan plan;
    std::unique_ptr<streaming::WorldIndex> next;
    StagedRelease staged;
    bool activated = false;
    std::unique_ptr<WorldSource> source;
    Value result;
    std::string error;
};

HostedWorld::HostedWorld(Owner& owner, HostedWorldCounters& counters, std::string label) : owner_(owner), counters_(counters), label_(std::move(label)), kind_(label_.substr(0, label_.find(' '))) {}
HostedWorld::~HostedWorld() = default;

void HostedWorld::stop() {
    fetcher_.reset();
    if (told_world_ != 0) streaming::forget_streamed_world(std::exchange(told_world_, 0));
}

const streaming::WorldIndex* HostedWorld::index() const noexcept JAGE_LIFETIMEBOUND { return source_ ? source_->index.get() : nullptr; }

void HostedWorld::begin_step(std::uint64_t step) noexcept {
    step_ = step;
    content_lost_.store(content_missing_);
}

bool HostedWorld::open(replication::Session& session, HostedWorldConfig config, const scene::Project& project, KvStore* store, std::string& error) {
    session_ = &session;
    world_ = &session.world();
    store_ = store;
    config_ = std::move(config);
    live_ = std::make_unique<LiveWorld>(*world_, project, store);
    live_->post = [this](std::function<void(LiveWorld&)> fn) { owner_.post([this, fn = std::move(fn)] { if (live_) fn(*live_); }); };
    live_->on_edit = [this](const Edit& e) {
        LiveEdit le;
        const std::vector<std::uint8_t> b = live_edit_bytes(e);
        set_payload(le.bytes, b);
        if (!session_->server()->send(le, ecs::Entity{}, true)) core::emit(core::Severity::Error, "persist", "the live edit was not sent to the clients");
    };
    // a world's always-loaded set (or a scene, a world of one chunk) at attach; a world's chunks stream around the sources
    const scene::DocumentEntry* doc = project.document(config_.world);
    if (!config_.world.empty()) {
        if (doc == nullptr) { error = "the " + kind_ + "'s project has no document " + config_.world; return false; }
        if (!live_->load(config_.world, error)) return false;
    }
    UpdaterOptions uo;
    uo.base = config_.content_base.empty() ? std::string(project.folder()) : config_.content_base;
    uo.content_root = std::string(project.folder());
    // a server build's patch is read through the updater; a mount over the project folder would hide its documents
    uo.mount = !is_build(config_.content_base);
    if (!config_.trusted_key.empty()) uo.trusted_key = config_.trusted_key;
    else uo.trusted_key = is_build(config_.content_base) ? build::trusted_manifest_key(config_.content_base) : build::trusted_manifest_key();
    uo.cache = config_.cache;
    uo.platform = build::host_platform();
    updater_ = std::make_unique<Updater>(uo);
    resume_release();
    if (doc != nullptr && doc->kind == "world" && !attach_world(project, error)) {
        error = label_ + ", world " + config_.world + ": " + error;
        return false;
    }
    announces_ = residency_ && is_build(config_.content_base);
    release_gate_ = announces_ && config_.release_gate;
    refresh_release();
    using Q = ecs::QueryDesc;
    chunk_objects_q_ = std::make_unique<ecs::Query>(*world_, Q{{ecs::type_id<ZoneChunkObject>()}, {ecs::type_id<replication::NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
    stable_q_ = std::make_unique<ecs::Query>(*world_, Q{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, true});
    return true;
}

// The release applied last time, its cached packages verified; a store that knows a later one than the cache keeps lacks its content.
void HostedWorld::resume_release() {
    std::string resume_error;
    if (updater_->resume(config_.origin, resumed_, resume_error)) {
        std::vector<std::string> swapped;
        if (!live_->swap_changed(swapped, resume_error)) core::emit(core::Severity::Warning, "persist", resume_error);
        core::emit(resumed_.refetched != 0 ? core::Severity::Warning : core::Severity::Info, "persist",
                   label_ + " resumed release " + std::to_string(resumed_.sequence) + " (build " + updater_->build().substr(0, 12) + "): " + std::to_string(resumed_.verified) +
                       " cached packages verified" + (resumed_.refetched != 0 ? ", " + std::to_string(resumed_.refetched) + " damaged or missing fetched again from " + config_.origin : std::string()));
    } else if (resumed_.applied) {
        lose_content(resume_error);
    } else if (!resume_error.empty()) {
        core::emit(core::Severity::Warning, "persist", label_ + " did not resume its content patch: " + resume_error);
    }
    std::string kept;
    Value applied;
    core::json::ParseError pe;
    if (!content_missing_ && store_ != nullptr && store_->get(std::string(kAppliedKey), kept) && core::json::parse(kept, applied, pe) && applied.find("sequence") != nullptr &&
        static_cast<std::uint64_t>(applied.find("sequence")->as_int()) > updater_->sequence()) {
        resumed_.applied = true;
        resumed_.sequence = static_cast<std::uint64_t>(applied.find("sequence")->as_int());
        lose_content("the store records release " + std::to_string(resumed_.sequence) + " and the content cache keeps no patch of it");
    }
}

void HostedWorld::write_states(KvBatch& batch) {
    states_.write(config_.world, batch);
    states_.snapshot(*world_, config_.world, batch);
}

std::uint64_t HostedWorld::capture_states(KvBatch& batch, std::uint64_t stored) {
    states_.stored(stored);
    adopt_marked();
    return states_.capture(*world_, config_.world, batch);
}

bool HostedWorld::spawn_waits() const { return residency_ && spawn_chunk_ != streaming::kNoChunk && !residency_->activated(spawn_chunk_); }
bool HostedWorld::spawn_failed() const { return !residency_->enterable(spawn_chunk_); }

// Ready at once outside the grid or in an activated chunk.
HostedWorld::Pose HostedWorld::hold_pose(ecs::Entity connection, const schema::Vec3d& pose, std::string& why) {
    drop_pose(connection);
    const std::uint32_t c = residency_ ? chunk_at(pose) : streaming::kNoChunk;
    if (c == streaming::kNoChunk || residency_->activated(c)) return Pose::Ready;
    if (!residency_->can_activate(c)) {
        why = "the chunk " + chunk_name(c) + " of its pose cannot activate in this " + kind_;
        return Pose::Refused;
    }
    poses_.push_back(PoseWait{connection, fixed_source(pose, 0, 1), c, seconds_now()});
    ++counters_.held_admissions;
    return Pose::Waiting;
}

HostedWorld::Pose HostedWorld::pose_state(ecs::Entity connection, double now, std::string& why) const {
    const auto x = std::find_if(poses_.begin(), poses_.end(), [&](const PoseWait& p) { return p.connection == connection; });
    if (x == poses_.end() || residency_->activated(x->chunk)) return Pose::Ready;
    if (!residency_->can_activate(x->chunk)) {
        why = "the chunk " + chunk_name(x->chunk) + " of its pose failed to load or its layer was set off";
        return Pose::Refused;
    }
    if (now - x->since > config_.arrival_wait_seconds) {
        char wait[32];
        std::snprintf(wait, sizeof wait, "%g", config_.arrival_wait_seconds);
        why = "the chunk " + chunk_name(x->chunk) + " of its pose did not activate within " + wait + " s";
        return Pose::Refused;
    }
    return Pose::Waiting;
}

void HostedWorld::drop_pose(ecs::Entity connection) {
    std::erase_if(poses_, [&](const PoseWait& p) {
        if (p.connection != connection) return false;
        if (world_->alive(p.source)) world_->destroy(p.source);
        return true;
    });
}

// A source like the body's own, where it stands; a second try of a body takes the place of its first.
void HostedWorld::hold_ground(ecs::Entity body) {
    schema::Vec3d at;
    if (!residency_ || !scene::place_of(*world_, body, at)) return;
    std::erase_if(grounds_, [&](const HeldGround& g) {
        if (g.body != body) return false;
        if (world_->alive(g.source)) world_->destroy(g.source);
        return true;
    });
    const ecs::Entity e = placed_at(at);
    add_source(e);
    if (const streaming::StreamingSource* own = world_->get_read<streaming::StreamingSource>(body)) *world_->get<streaming::StreamingSource>(e) = *own;
    grounds_.push_back(HeldGround{body, e});
}

// Ground let go lingers from the step its body left play: a body that does not come back holds it no longer than one that just left.
void HostedWorld::step_grounds(std::uint64_t step) {
    std::erase_if(grounds_, [&](const HeldGround& g) {
        if (!g.ending) return false;
        if (world_->alive(g.source)) world_->destroy(g.source);
        return true;
    });
    for (HeldGround& g : grounds_) {
        if (g.since == 0) g.since = step;
        if (world_->alive(g.body) && owner_.out_of_play(g.body)) continue;
        g.ending = true;
        const double gone = static_cast<double>(step + 1 - g.since) + 0.5;  // the residency rounds a linger up to whole ticks
        if (streaming::StreamingSource* so = world_->get<streaming::StreamingSource>(g.source)) so->linger_s = std::max(0.0f, so->linger_s - static_cast<float>(gone / config_.streaming.tick_hz));
    }
}

std::string HostedWorld::release_world() const { return hex32(release_.world); }

void HostedWorld::hold_release(ecs::Entity connection, const NetAdmission& admission, double now) {
    announce(connection);
    release_wait_.push_back(ReleaseWait{connection, admission, now, now + 2.0});
    ++counters_.release_held;
}

void HostedWorld::drop_release_waits(const std::function<bool(ecs::Entity, const NetAdmission&)>& drop) {
    std::erase_if(release_wait_, [&](const ReleaseWait& w) { return drop(w.connection, w.admission); });
}

std::uint32_t HostedWorld::chunk_of(std::string_view name) const {
    if (!residency_ || name.size() <= config_.world.size() + 1 || !name.starts_with(config_.world) || name[config_.world.size()] != '/') return streaming::kNoChunk;
    return residency_->index()->find_unit(name.substr(config_.world.size() + 1));
}

std::string HostedWorld::chunk_name(std::uint32_t c) const { return config_.world + "/" + residency_->index()->unit_name(c); }

const scene::GridFrame& HostedWorld::grid_frame() const JAGE_LIFETIMEBOUND {
    grid_frame_.update(*world_);
    return grid_frame_;
}

std::uint32_t HostedWorld::chunk_at(const schema::Vec3d& p) const {
    const schema::Vec3d at = grid_frame().from_world(p);
    return residency_->index()->locate(at.x, at.y, at.z);
}

void HostedWorld::hook_activated(void* context, ecs::World& w, std::uint32_t chunk, std::uint64_t) {
    HostedWorld& z = *static_cast<HostedWorld*>(context);
    if (!z.owner_.mine(chunk)) return;
    z.states_.activated(w, chunk);
    std::string issues;
    (void)z.live_->activated(z.chunk_name(chunk), chunk < z.captured_sequence_.size() ? z.captured_sequence_[chunk] : 0, issues);
    if (!issues.empty()) core::emit(core::Severity::Warning, "persist", "chunk " + z.chunk_name(chunk) + ": " + issues);
}

void HostedWorld::hook_deactivating(void* context, ecs::World& w, std::uint32_t chunk, std::uint64_t) {
    HostedWorld& z = *static_cast<HostedWorld*>(context);
    if (!z.owner_.mine(chunk)) return;
    z.adopt_marked(chunk, true);
    z.states_.deactivating(w, chunk);
    const std::string name = z.chunk_name(chunk);
    if (const ChunkState* c = z.live_->chunk(name)) z.captured_sequence_[chunk] = c->sequence;
    std::string error;
    (void)z.live_->unload(name, error);
}

// A source on a body or a fixed point: the server's source settings, its LocalToWorld from its Transform.
void HostedWorld::add_source(ecs::Entity e) {
    if (!world_->has<streaming::StreamingSource>(e)) world_->add(e, ecs::type_id<streaming::StreamingSource>());
    *world_->get<streaming::StreamingSource>(e) = config_.source;
    if (!world_->has<scene::LocalToWorld>(e)) world_->add(e, ecs::type_id<scene::LocalToWorld>());
    if (const scene::Transform* t = world_->get_read<scene::Transform>(e)) world_->get<scene::LocalToWorld>(e)->value = scene::local_matrix(*t);
}

ecs::Entity HostedWorld::placed_at(const schema::Vec3d& at) {
    const ecs::Entity e = world_->create<scene::Transform>();
    if (scene::world_space(*world_) == scene::WorldSpace::Flat) world_->add(e, ecs::type_id<scene::WorldPosition>());
    (void)scene::move_to(*world_, e, at);
    return e;
}

ecs::Entity HostedWorld::fixed_source(const schema::Vec3d& at, std::int32_t activate, std::int32_t load) {
    const ecs::Entity e = placed_at(at);
    add_source(e);
    streaming::StreamingSource* so = world_->get<streaming::StreamingSource>(e);
    so->activate_radius = activate;
    so->load_radius = load;
    so->priority = 1;
    return e;
}

// The world's index and packages, the residency on the server's world, sources at the guest spawn and the warm chunks.
bool HostedWorld::attach_world(const scene::Project& project, std::string& error) {
    std::string folder;
    if (!project.scene_relative(config_.world, folder, error)) return false;
    streaming::tell_streamed_world(told_world_ = world_->id(), config_.world, folder);
    source_ = std::make_unique<WorldSource>();
    if (!source_->open(project, config_.world, config_.content_base, updater_.get(), error)) return false;
    // the clouds' land is the one the world opened with, as a client's far terrain is
    if (const std::vector<std::uint8_t> far = std::exchange(source_->far_terrain, {}); !far.empty()) {
        std::shared_ptr<const weather::CloudGround> land = streaming::read_cloud_ground(far, streaming::index_grid(*source_->index), error);
        if (!land) { error = "world " + config_.world + ": terrain.jagefar: " + error; return false; }
        weather::set_cloud_ground(*world_, std::move(land));
    }
    residency_ = std::make_unique<streaming::Residency>();
    if (!residency_->attach(*world_, *source_->index, source_->reader, config_.streaming, error)) return false;
    residency_->set_hooks(streaming::ChunkHooks{&hook_activated, &hook_deactivating, this});
    states_.bind(*residency_);
    captured_sequence_.assign(source_->index->unit_count(), 0);
    if (store_ != nullptr && !states_.read(config_.world, *store_, error)) return false;
    session_->server()->stream_interest(source_->index.get());
    live_->streamed = [this](std::string_view chunk) { return chunk_of(chunk) != streaming::kNoChunk; };
    live_->promote = [this](const Edit& e, std::string& why) {
        const std::uint32_t c = chunk_of(e.chunk);
        const ecs::Entity made = c == streaming::kNoChunk ? ecs::Entity{} : residency_->promote(*world_, c, e.stable, why);
        if (world_->alive(made)) states_.adopted(c, made, e.stable);
        return made;
    };
    live_->spawned = [this](const Edit& e, ecs::Entity made) {
        const std::uint32_t c = chunk_of(e.chunk);
        if (c != streaming::kNoChunk && world_->alive(made) && residency_->adopt(*world_, c, made)) states_.adopted(c, made, e.stable);
    };
    if (!owner_.world_opened(project, config_, error)) return false;
    if (config_.no_spawn.empty()) {
        const schema::Vec3d spawn{static_cast<double>(config_.spawn.x), static_cast<double>(config_.spawn.y), static_cast<double>(config_.spawn.z)};
        spawn_chunk_ = source_->index->locate(spawn.x, spawn.y, spawn.z);
        (void)fixed_source(grid_frame().to_world(spawn), 0, 1);
        if (spawn_chunk_ != streaming::kNoChunk) kept_chunks_.push_back(spawn_chunk_);
    }
    const streaming::GridLookup& g = source_->index->grid();
    for (const std::string& key : config_.warm) {
        const std::uint32_t c = source_->index->find(key);
        if (c == streaming::kNoChunk) { error = "the warm chunk " + key + " is not a chunk of world " + config_.world; return false; }
        const streaming::ChunkRecord& r = source_->index->record(c);
        const auto middle = [&r](std::size_t axis) { return 0.5 * (static_cast<double>(r.min[axis]) + static_cast<double>(r.max[axis])); };
        const schema::Vec3d at = source_->index->is_graph(c) ? schema::Vec3d{middle(0), middle(1), middle(2)}
                                                             : schema::Vec3d{g.origin_x + (r.x + 0.5) * g.cell, 0, g.origin_z + (r.z + 0.5) * g.cell};
        (void)fixed_source(grid_frame().to_world(at), 0, 0);
        kept_chunks_.push_back(c);
    }
    using Q = ecs::QueryDesc;
    new_bodies_q_ = std::make_unique<ecs::Query>(*world_, Q{{ecs::type_id<scene::Transform>()}, {ecs::type_id<streaming::StreamingSource>(), ecs::type_id<replication::NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()},
                                                           {ecs::type_id<NetActor>(), ecs::type_id<PersistentActor>()}, {}, true});
    sources_q_ = std::make_unique<ecs::Query>(*world_, Q{{ecs::type_id<streaming::StreamingSource>(), ecs::type_id<scene::Transform>(), ecs::type_id<scene::LocalToWorld>()}, {ecs::type_id<ecs::Parent>()}, {}, {}, false});
    border_q_ = std::make_unique<ecs::Query>(*world_, Q{{ecs::type_id<streaming::StreamingSource>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetActor>()}, {}, {}, {}, false});
    core::emit(core::Severity::Info, "persist", label_ + " streams world " + config_.world + ": " + std::to_string(source_->index->chunk_count()) + " chunks, " +
                                               std::to_string(config_.warm.size()) + " warm, spawn chunk " + (spawn_chunk_ != streaming::kNoChunk ? chunk_name(spawn_chunk_) : !config_.no_spawn.empty() ? config_.no_spawn : std::string("outside the grid")));
    return true;
}

// Input, at the tick's start: sources onto the player and character bodies that have none, their positions, the residency's update.
void HostedWorld::stream(const sim::Tick& tick) {
    if (!residency_) return;
    JAGE_PROFILE_ZONE("persist.zone.stream", "persist");
    std::vector<ecs::Entity> fresh;
    new_bodies_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const bool characters = v.column_read(ecs::type_id<PersistentActor>()) != nullptr;
        const auto* actor = static_cast<const NetActor*>(v.column_read(ecs::type_id<NetActor>()));
        for (std::uint32_t i = 0; i < v.count; ++i) if (characters || actor[i].kind == NetActorKind::Player) fresh.push_back(ids[i]);
    });
    for (const ecs::Entity e : fresh) add_source(e);
    step_grounds(tick.step);
    const std::uint32_t since = source_tick_;
    sources_q_->each_chunk([&](ecs::ChunkView& v) {
        if (v.change_version(ecs::type_id<scene::Transform>()) < since) return;
        const auto t = v.get_read<scene::Transform>();
        auto l = v.get<scene::LocalToWorld>();
        for (std::uint32_t i = 0; i < v.count; ++i) l[i].value = scene::local_matrix(t[i]);
    });
    source_tick_ = world_->tick();
    residency_->update(*world_, tick.step);
}

// LateSimulation, before physics.step: the activation due this tick.
void HostedWorld::commit_stream(const sim::Tick& tick) {
    if (!residency_) return;
    residency_->commit(*world_, tick.step);
    tell_ground();
}

// The chunks that stay for the whole run are in; a server that keeps none has ground as soon as a body brought some.
void HostedWorld::tell_ground() {
    const bool in = residency_->counters().activated != 0 && std::all_of(kept_chunks_.begin(), kept_chunks_.end(), [&](std::uint32_t c) { return residency_->activated(c); });
    if (in != std::exchange(told_ground_, in)) streaming::tell_streamed_ground(told_world_, in);
}

// Simulation, late: a player body stays in activated chunks; one that stepped into another stands at its last position there.
void HostedWorld::border() {
    if (!residency_) return;
    std::vector<std::pair<ecs::Entity, schema::Vec3d>> back;
    std::unordered_map<std::uint64_t, schema::Vec3d> next;
    border_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            schema::Vec3d at;
            if (!scene::place_of(*world_, ids[i], at)) continue;
            const std::uint32_t c = chunk_at(at);
            const auto it = good_.find(ids[i].id());
            if (c != streaming::kNoChunk && residency_->activated(c)) { next[ids[i].id()] = at; continue; }
            if (it == good_.end()) continue;
            next[ids[i].id()] = it->second;
            if (c != streaming::kNoChunk) back.emplace_back(ids[i], it->second);
        }
    });
    // only the bodies that still exist keep a last position
    good_.swap(next);
    for (const auto& [e, p] : back) {
        (void)scene::move_to(*world_, e, p);
        // a character motor stopped at the border keeps no velocity or ground carrier past it
        if (physics::CharacterMotor* m = world_->get<physics::CharacterMotor>(e)) stop_motor(*m);
    }
    counters_.stopped += back.size();
}

bool HostedWorld::set_layer(std::string_view layer, std::string_view state, std::string& error) {
    if (residency_ == nullptr) { error = label_ + " streams no world"; return false; }
    const std::vector<std::string>& names = residency_->index()->layer_names();
    const auto it = std::find(names.begin(), names.end(), layer);
    if (it == names.end()) { error = "world " + config_.world + " has no layer " + std::string(layer); return false; }
    streaming::LayerState to = streaming::LayerState::Activated;
    if (state == "unloaded") to = streaming::LayerState::Unloaded;
    else if (state == "loaded") to = streaming::LayerState::Loaded;
    else if (state != "activated") { error = "a layer state is unloaded, loaded or activated, not " + std::string(state); return false; }
    (void)residency_->set_layer_state(static_cast<std::uint32_t>(it - names.begin()), to);
    std::vector<std::uint8_t> layer_states(residency_->layer_count());
    for (std::uint32_t l = 0; l < layer_states.size(); ++l) layer_states[l] = static_cast<std::uint8_t>(residency_->layer_effective(l));
    session_->server()->set_layer_states(layer_states);
    return true;
}

// Adopts every ZoneChunkObject not yet tracked by ChunkStates in one pass (per-step calls skip already-reported failures).
void HostedWorld::adopt_marked(std::uint32_t only_chunk, bool retry_failed) {
    if (!residency_ || !chunk_objects_q_) return;
    if (!chunk_objects_q_->any()) {
        adopt_failed_reported_.clear();
        return;
    }
    if (!adopt_failed_reported_.empty())
        std::erase_if(adopt_failed_reported_, [&](const auto& kv) { return !world_->alive(ecs::Entity::from_id(kv.first)); });
    schema::Vec3d at;
    std::vector<ecs::Entity> pending;
    chunk_objects_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const ecs::Entity e = ids[i];
            if (states_.tracks_entity(e)) continue;
            if (!retry_failed && adopt_failed_reported_.contains(e.id())) continue;
            if (only_chunk != streaming::kNoChunk) {
                if (const scene::SceneOwner* o = world_->get_read<scene::SceneOwner>(e); o != nullptr && (o->scene & scene::kChunkOwnerBase) != 0) {
                    if ((o->scene & ~scene::kChunkOwnerBase) != only_chunk) continue;
                } else if (!scene::place_of(*world_, e, at) || chunk_at(at) != only_chunk) {
                    continue;
                }
            }
            pending.push_back(e);
        }
    });
    if (pending.empty()) return;
    std::sort(pending.begin(), pending.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    // one StableId scan across the world for the whole non-empty batch
    ++counters_.adopt_scans;
    std::unordered_map<std::uint64_t, std::uint32_t> stable_counts;
    stable_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto s = v.get_read<ecs::StableId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (s[i].value != 0) ++stable_counts[s[i].value];
    });
    const auto fail = [&](ecs::Entity e, const std::string& why) {
        if (only_chunk != streaming::kNoChunk) return;
        if (const auto it = adopt_failed_reported_.find(e.id()); it != adopt_failed_reported_.end() && it->second == why) return;
        adopt_failed_reported_[e.id()] = why;
        ++counters_.adopt_failed;
        std::string where = " (no Transform)";
        if (schema::Vec3d stands; scene::place_of(*world_, e, stands)) {
            char buf[96];
            std::snprintf(buf, sizeof buf, " at (%.2f, %.2f, %.2f)", stands.x, stands.y, stands.z);
            where = buf;
        }
        core::emit(core::Severity::Error, "persist", label_ + ": chunk object entity " + std::to_string(e.id()) + where + " was not adopted: " + why);
    };
    for (const ecs::Entity entity : pending) {
        if (!world_->alive(entity) || states_.tracks_entity(entity)) continue;
        if (world_->has<PersistentActor>(entity)) { fail(entity, "a player body is kept by its character record, not a chunk"); continue; }
        if (world_->has<ZoneRecord>(entity)) { fail(entity, "a world record entity is kept under world/, not a chunk"); continue; }
        if (world_->has<ecs::Parent>(entity)) { fail(entity, "a child entity cannot be adopted alone"); continue; }
        std::uint32_t c = streaming::kNoChunk;
        bool chunk_owned = false;
        if (const scene::SceneOwner* o = world_->get_read<scene::SceneOwner>(entity); o != nullptr && (o->scene & scene::kChunkOwnerBase) != 0) {
            c = o->scene & ~scene::kChunkOwnerBase;
            chunk_owned = true;
        } else {
            if (!scene::place_of(*world_, entity, at)) { fail(entity, "an entity adopted by a chunk needs a Transform"); continue; }
            c = chunk_at(at);
        }
        if (only_chunk != streaming::kNoChunk && c != only_chunk) continue;
        if (c == streaming::kNoChunk || !residency_->activated(c)) { fail(entity, "the chunk at the entity's position is not activated"); continue; }
        const streaming::ServerPackage* pkg = residency_->package(c);
        std::uint64_t stable = 0;
        if (const ecs::StableId* id = world_->get_read<ecs::StableId>(entity); id != nullptr && id->value != 0) {
            stable = id->value;
            if (stable_counts[stable] > 1) { fail(entity, "stable id " + std::to_string(stable) + " is already held by another entity"); continue; }
            const streaming::StableEntry* se = pkg != nullptr ? pkg->find(stable) : nullptr;
            if (chunk_owned && se != nullptr && se->kind == static_cast<std::uint32_t>(streaming::StableKind::Row)) {
                adopt_failed_reported_.erase(entity.id());
                continue;
            }
            if (chunk_owned && se != nullptr && se->kind == static_cast<std::uint32_t>(streaming::StableKind::Static) && residency_->promoted(c, stable)) {
                adopt_failed_reported_.erase(entity.id());
                states_.adopted(c, entity, stable, false);
                continue;
            }
            if (chunk_owned) { fail(entity, "the entity is already owned by a chunk under another state"); continue; }
            if (se != nullptr || states_.find(stable) != nullptr) { fail(entity, "stable id " + std::to_string(stable) + " is already in use by chunk state"); continue; }
        } else {
            if (chunk_owned) { fail(entity, "a chunk-owned entity without a stable id cannot be adopted"); continue; }
            core::Rng rng = core::Rng::stream(0x57AB1E, "persist.zone.adopt", entity.id(), (static_cast<std::uint64_t>(world_->tick()) << 32) | c);
            do stable = rng.next_u64();
            while (stable == 0 || stable_counts.contains(stable) || states_.find(stable) != nullptr || (pkg != nullptr && pkg->find(stable) != nullptr));
            stable_counts[stable] = 1;
            if (!world_->has<ecs::StableId>(entity)) world_->add(entity, ecs::type_id<ecs::StableId>());
            world_->get<ecs::StableId>(entity)->value = stable;
        }
        if (!owner_.mine(c)) { fail(entity, "chunk " + chunk_name(c) + " belongs to another server, so the entity is in no store here"); continue; }
        if (!residency_->adopt(*world_, c, entity)) { fail(entity, "chunk " + chunk_name(c) + " could not adopt the entity"); continue; }
        adopt_failed_reported_.erase(entity.id());
        states_.adopted(c, entity, stable, true);
    }
}

bool HostedWorld::patch_origin(std::string_view origin, std::string& from, std::string& error) const {
    if (!updater_) { error = label_ + " runs no updater: it names no content (--project)"; return false; }
    from = origin.empty() ? config_.origin : std::string(origin);
    if (from.empty()) { error = "no origin to patch from"; return false; }
    if (patch_in_flight_) { error = "a content patch is in flight"; return false; }
    return true;
}

// Any thread: the release's world index read and parsed, for the tick's check before anything is installed.
bool HostedWorld::read_next_index(PatchRun& run) {
    if (!residency_ || !is_build(config_.content_base) || run.plan.up_to_date) return true;
    const std::string path = WorldSource::index_path(run.plan.manifest, config_.world);
    if (path.empty()) return true;
    std::vector<std::uint8_t> bytes;
    bool from_base = false;
    if (!updater_->read_planned(run.plan, path, bytes, from_base, run.error)) return from_base;
    run.next = std::make_unique<streaming::WorldIndex>();
    if (!streaming::WorldIndex::parse(bytes, *run.next, run.error)) { run.error = "the release's index " + path + ": " + run.error; return false; }
    return true;
}

// The tick: a refused release is never staged, so it never becomes the kept one.
bool HostedWorld::admit_patch(PatchRun& run) {
    if (content_missing_ && (run.plan.up_to_date || run.plan.sequence < resumed_.sequence)) {
        run.error = "the " + kind_ + " lacks release " + std::to_string(resumed_.sequence) + ": it takes that release or a later one, not release " + std::to_string(run.plan.sequence);
        return false;
    }
    if (run.next && !owner_.accepts(*run.next, run.error)) return false;
    return !run.next || residency_->check_swap(*run.next, run.error);
}

// Any thread after the activate: the world source of the release now running.
bool HostedWorld::open_next_source(PatchRun& run) {
    if (!residency_) return true;
    run.source = std::make_unique<WorldSource>();
    return run.source->open(live_->project(), config_.world, config_.content_base, updater_.get(), run.error);
}

bool HostedWorld::runs_release(ecs::Entity connection) const {
    const auto it = client_release_.find(connection.id());
    // a project run's client has no release sequence: its world version decides alone
    return it != client_release_.end() && (it->second.sequence == 0 || it->second.sequence == release_.sequence) && std::memcmp(it->second.world, release_.world, 32) == 0;
}

void HostedWorld::announce(ecs::Entity connection) {
    ZoneRelease z;
    z.sequence = release_.sequence;
    std::memcpy(z.world, release_.world, 32);
    (void)session_->server()->send(z, connection, true);
}

// The release the server runs: its sequence and the world version of its streamed world's index.
void HostedWorld::refresh_release() {
    if (!residency_ || !updater_) return;
    release_.sequence = updater_->sequence();
    const core::Sha256 v = world_version(*source_->index);
    std::memcpy(release_.world, v.bytes.data(), 32);
}

// The last word of each connection this receive, read as bytes; a login it lets through asks again before the step reads its logins.
void HostedWorld::take_client_releases() {
    for (const replication::ReceivedEvent& e : session_->server()->received()) {
        if (e.type != schema::type_hash_of<ClientRelease>() || e.value.size() < sizeof(ClientRelease) || !world_->alive(e.connection)) continue;
        ClientRelease c;
        std::memcpy(&c, e.value.data(), sizeof c);
        ContentRelease& r = client_release_[e.connection.id()];
        r.sequence = c.sequence;
        std::memcpy(r.world, c.world, 32);
        const auto w = std::find_if(release_wait_.begin(), release_wait_.end(), [&](const ReleaseWait& x) { return x.connection == e.connection; });
        if (w == release_wait_.end()) continue;
        const std::uint64_t character = w->admission.ticket.character;
        // a newer client waits: the server may take that release within release_wait_seconds
        if ((r.sequence == 0 || r.sequence == release_.sequence) && std::memcmp(r.world, release_.world, 32) != 0) {
            owner_.refuse_login(e.connection, character, ZoneRefusalCode::WorldMismatch, "the client's world of release " + std::to_string(r.sequence) + " is not the " + kind_ + "'s (world version " + hex32(release_.world).substr(0, 12) + ")");
            release_wait_.erase(w);
        }
    }
    if (release_gate_) step_release_wait();
}

// Admissions waiting for their client's release: on with it, announced again every 2 s, refused after release_wait_seconds.
void HostedWorld::step_release_wait() {
    const double now = seconds_now();
    std::vector<ReleaseWait> still;
    for (ReleaseWait& w : release_wait_) {
        if (!world_->alive(w.connection)) continue;
        if (runs_release(w.connection)) {
            const ecs::Entity r = world_->create<NetAdmission, NetEventSource>();
            *world_->get<NetAdmission>(r) = w.admission;
            world_->get<NetEventSource>(r)->connection = schema::EntityRef{w.connection.id()};
            continue;
        }
        if (now - w.since > config_.release_wait_seconds) {
            const auto it = client_release_.find(w.connection.id());
            if (it == client_release_.end()) owner_.refuse_login(w.connection, w.admission.ticket.character, ZoneRefusalCode::NoRelease, "the client named no content release in " + std::to_string(static_cast<int>(config_.release_wait_seconds)) + " s");
            else if (it->second.sequence > release_.sequence)
                owner_.refuse_login(w.connection, w.admission.ticket.character, ZoneRefusalCode::ContentAhead, "the client runs content release " + std::to_string(it->second.sequence) + ", newer than the " + kind_ + "'s " + std::to_string(release_.sequence));
            else owner_.refuse_login(w.connection, w.admission.ticket.character, ZoneRefusalCode::ContentBehind, "the client runs content release " + std::to_string(it->second.sequence) + " and did not take the " + kind_ + "'s release " + std::to_string(release_.sequence));
            continue;
        }
        if (now >= w.next_announce) {
            announce(w.connection);
            w.next_announce = now + 2.0;
        }
        still.push_back(w);
    }
    release_wait_ = std::move(still);
    std::erase_if(client_release_, [&](const auto& kv) { return !world_->alive(ecs::Entity::from_id(kv.first)); });
}

void HostedWorld::lose_content(const std::string& why) {
    content_missing_ = true;
    content_lost_.store(true);
    content_error_ = why;
    next_content_retry_ = seconds_now() + config_.content_retry_seconds;
    char every[32];
    std::snprintf(every, sizeof every, "%.1f", config_.content_retry_seconds);
    const std::string release = resumed_.sequence != 0 ? "release " + std::to_string(resumed_.sequence) : std::string("its patched release");
    core::emit(core::Severity::Error, "persist", label_ + " does not serve " + release + ": " + why + "; it admits nobody and " +
                                                (config_.origin.empty() ? std::string("waits for a patch (it names no origin)") : "fetches it again every " + std::string(every) + " s from " + config_.origin));
}

// The kept release's packages again, else the origin's release when it is that one or later (the origin moved on, the kept pair broke).
bool HostedWorld::fetch_missing(Updater& u, const std::string& from, std::uint64_t at_least, UpdatePlan& plan, ResumeReport& report, std::string& why) {
    if (u.recover(from, plan, report, why) && u.download(plan, why)) return true;
    std::string again;
    UpdatePlan newest;
    if (!u.check(from, newest, again) || newest.up_to_date || newest.sequence < at_least || !u.download(newest, again)) {
        if (!again.empty()) why += "; the origin's release: " + again;
        return false;
    }
    plan = std::move(newest);
    why.clear();
    return true;
}

// fetcher: fetch and the release's index; tick: the checks; fetcher: stage; tick: activate; fetcher: sweep and the next world source;
// tick: the swap. With a store the end runs when the patch key synced.
void HostedWorld::run_patch(std::function<bool(UpdatePlan&, std::string&)> fetch, RunEnd end) {
    if (!fetcher_) fetcher_ = std::make_unique<Worker>();
    patch_in_flight_ = true;
    auto run = std::make_shared<PatchRun>();
    const auto fail = [this, run](const RunEnd& e) {
        patch_in_flight_ = false;
        e(false, *run);
    };
    fetcher_->post([this, run, fetch = std::move(fetch), end = std::move(end), fail] {
        const bool fetched = fetch(run->plan, run->error) && read_next_index(*run);
        owner_.post([this, run, fetched, end, fail] {
            if (!fetched || !admit_patch(*run)) { fail(end); return; }
            fetcher_->post([this, run, end, fail] {
                const bool staged = updater_->stage(run->plan, run->staged, run->error);
                owner_.post([this, run, staged, end, fail] {
                    if (!staged) { fail(end); return; }
                    if (run->staged.valid()) {
                        updater_->activate(std::move(run->staged));
                        run->activated = true;
                    }
                    fetcher_->post([this, run, end, fail] {
                        if (run->activated) updater_->sweep();
                        const bool opened = open_next_source(*run);
                        owner_.post([this, run, opened, end, fail] {
                            if (!opened) { fail(end); return; }
                            const bool ok = finish_patch(*run, store_ != nullptr ? std::function<void(bool, const std::string&)>([this, run, end](bool synced, const std::string& why) {
                                patch_in_flight_ = false;
                                if (!synced) run->error = "the store closed before the patch key was written: " + why;
                                end(synced, *run);
                            }) : std::function<void(bool, const std::string&)>());
                            if (!ok) { fail(end); return; }
                            if (store_ == nullptr) {
                                patch_in_flight_ = false;
                                end(true, *run);
                            }
                        });
                    });
                });
            });
        });
    });
}

void HostedWorld::start_patch(const std::string& from, PatchEnd end) {
    run_patch([this, from](UpdatePlan& plan, std::string& why) { return updater_->check(from, plan, why) && updater_->download(plan, why); },
              [end = std::move(end)](bool ok, PatchRun& run) { end(ok, run.result, run.error); });
}

// The tool call: every step on its caller, which it blocks.
bool HostedWorld::patch(std::string_view origin, Value& result, std::string& error) {
    std::string from;
    if (!patch_origin(origin, from, error)) return false;
    PatchRun run;
    const bool ok = updater_->check(from, run.plan, run.error) && updater_->download(run.plan, run.error) && read_next_index(run) && admit_patch(run) &&
                    updater_->stage(run.plan, run.staged, run.error);
    if (ok && run.staged.valid()) {
        updater_->activate(std::move(run.staged));
        updater_->sweep();
    }
    if (!ok || !open_next_source(run) || !finish_patch(run, {})) { error = run.error; return false; }
    result = run.result;
    return true;
}

// The applied release's damaged or missing packages fetched again on the fetcher, then mounted and swapped in like a patch.
void HostedWorld::retry_content() {
    if (patch_in_flight_ || config_.origin.empty() || seconds_now() < next_content_retry_) return;
    ++content_retries_;
    const std::string from = config_.origin;
    auto report = std::make_shared<ResumeReport>();
    const std::uint64_t sequence = resumed_.sequence;
    run_patch([this, from, report, sequence](UpdatePlan& plan, std::string& why) { return fetch_missing(*updater_, from, sequence, plan, *report, why); },
              [this, report](bool ok, PatchRun& run) {
                  if (ok) {
                      resumed_.damaged = report->damaged;
                      resumed_.missing = report->missing;
                      resumed_.refetched = report->damaged + report->missing;
                      core::emit(core::Severity::Info, "persist", label_ + " fetched release " + std::to_string(run.plan.sequence) + " (" + std::to_string(report->damaged + report->missing) + " packages) and admits players");
                      return;
                  }
                  content_error_ = run.error;
                  next_content_retry_ = seconds_now() + config_.content_retry_seconds;
                  core::emit(core::Severity::Warning, "persist", label_ + " still lacks release " + std::to_string(resumed_.sequence) + ": " + run.error);
              });
}

// A streamed world's patch: the source opened again, every chunk whose server package changed swapped at the package level.
// The tick, after the activate: the scene chunks and the streamed world swapped to the running release, the patch key submitted.
bool HostedWorld::finish_patch(PatchRun& run, std::function<void(bool ok, const std::string& error)> durable) {
    if (residency_ && !owner_.accepts(*run.source->index, run.error)) return false;
    owner_.before_swap();
    std::vector<std::string> swapped;
    if (live_ && !live_->swap_changed(swapped, run.error)) return false;
    owner_.documents_swapped(swapped);
    if (residency_) {
        std::vector<std::uint32_t> changed;
        if (!residency_->swap_packages(*world_, *run.source->index, run.source->reader, step_, changed, run.error)) return false;
        source_ = std::move(run.source);
        owner_.index_changed();
        session_->server()->stream_interest(source_->index.get());
        for (const std::uint32_t c : changed) swapped.push_back(chunk_name(c));
    }
    Array s, changed;
    for (const std::string& c : swapped) s.emplace_back(c);
    for (const std::string& c : run.plan.changed) changed.emplace_back(c);
    run.result = Value(Object{{"build", Value(updater_->build())}, {"world", Value(updater_->world_version())}, {"changed", Value(std::move(changed))}, {"swapped", Value(std::move(s))}, {"up_to_date", Value(run.plan.up_to_date)}});
    ++counters_.patches;
    content_missing_ = false;
    content_error_.clear();
    refresh_release();
    if (announces_) announce(ecs::Entity{});
    if (store_ != nullptr) {
        KvBatch batch;
        batch.put(kAppliedKey, core::json::write(Value(Object{{"sequence", Value(updater_->sequence())}, {"build", Value(updater_->build())}})));
        owner_.commit_patch(batch, std::move(durable));
    }
    core::emit(core::Severity::Info, "persist", label_ + " patched to build " + updater_->build().substr(0, 12) + ", " + std::to_string(swapped.size()) + " chunks swapped");
    return true;
}

}  // namespace jage::persist
