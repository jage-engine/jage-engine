#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/sim/sim.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/stop.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/vfx.hpp"
#include "graph_system.hpp"

namespace jage::vfx {
namespace {

constexpr std::string_view kUnknownKeyHead = "vfx.", kUnknownKeyTail = ": unknown key";

// by World::id(); never destroyed: a World that outlives the statics of this file still reaches it from its destructor
struct Registry {
    std::mutex mutex;     // the two maps
    std::mutex creation;  // system_for and attach make or take a world's system one at a time; taken before mutex
    std::unordered_map<std::uint64_t, System*> systems;                // the newest system of a world, owned or a Simulation's
    std::unordered_map<std::uint64_t, std::unique_ptr<System>> owned;  // the ones system_for made and no Simulation took
};
Registry& registry() {
    static Registry* r = new Registry;
    return *r;
}

scene::Mat4 world_matrix(const ecs::World& w, ecs::Entity e) {
    if (const auto* l = w.get_read<scene::LocalToWorld>(e)) return l->value;
    if (const auto* t = w.get_read<scene::Transform>(e)) return scene::local_matrix(*t);
    return scene::Mat4{};
}

// sub-emitter counts: the sub's bursts at its time zero, else one particle
std::uint32_t burst_count(const ParticleEmitter& sub, std::uint32_t seed) {
    if (sub.bursts.empty()) return 1;
    std::uint32_t n = 0;
    for (std::size_t b = 0; b < sub.bursts.size(); ++b) {
        const ParticleBurst& burst = sub.bursts[b];
        if (random01(seed, channel::kSub + static_cast<std::uint32_t>(b)) >= burst.probability) continue;
        const std::uint32_t hi = std::max(burst.count_min, burst.count_max);
        n += burst.count_min + static_cast<std::uint32_t>(static_cast<float>(hi - burst.count_min + 1) * random01(seed, channel::kSub + 64 + static_cast<std::uint32_t>(b)));
    }
    return n;
}

struct Item {
    ecs::Entity entity;
    Modules m;
    Frame frame;
    ParticleState* st = nullptr;
    ParticleData* data = nullptr;
    ParticleTrailData* td = nullptr;
    float dt = 0;
    std::uint32_t steps = 1;
    float distance = 0;
    bool gpu = false, simulate = true, sub = false;
    std::vector<ParticleEvent> events;
    StepResult result;
};

struct GpuSpawn {
    double until, time;
    std::uint32_t first, count, seed;
    float low, high, dt;

    float remaining(std::uint32_t k, double now) const {
        const float r = random01(hash32(seed, first + k), channel::kLifetime);
        const float age = dt * (1 - (static_cast<float>(k) + 0.5f) / static_cast<float>(count));
        return std::max(0.0001f, low + (high - low) * r) - age - static_cast<float>(now - time);
    }
};

struct GpuRing {
    struct Slot { std::uint32_t index, id; float remaining; };
    std::vector<GpuSpawn> spawns;
    std::vector<Slot> slots;
    std::vector<std::uint32_t> free;
    std::uint32_t capacity = 0, next = 0;
    bool indexed = false;
    float reach = 0;
    GpuUpdate pending;
    std::shared_ptr<GpuReadback> transfer;
    std::vector<GpuStep> after_copy;

    // A script can leave a short life between two long ones. Recycle that slot independently.
    void index(double now) {
        if (indexed) return;
        indexed = true;
        if (spawns.empty()) return;
        std::vector<bool> used(capacity);
        for (const GpuSpawn& s : spawns) {
            for (std::uint32_t k = 0; k < s.count; ++k) {
                const float left = s.remaining(k, now);
                if (left <= 0) continue;
                const std::uint32_t i = (s.first + k) % capacity;
                slots.push_back({i, s.first + k + 1, left});
                used[i] = true;
                next = std::max(next, i + 1);
            }
        }
        for (std::uint32_t i = next; i > 0; --i) if (!used[i - 1]) free.push_back(i - 1);
        spawns.clear();
    }

    std::uint32_t place(std::uint32_t id, float remaining) {
        const std::uint32_t i = free.empty() ? next++ : free.back();
        if (!free.empty()) free.pop_back();
        slots.push_back({i, id, remaining});
        return i;
    }

    void age(float dt) {
        std::size_t kept = 0;
        for (auto& s : slots) {
            s.remaining -= dt;
            if (s.remaining > 0) slots[kept++] = s;
            else free.push_back(s.index);
        }
        slots.resize(kept);
    }
};

void shift_particles(ParticleData& data, const scene::Mat4& shift) {
    for (auto& p : data.particles) {
        p.position = shift.transform_point(p.position);
        p.velocity = transform_vector(shift, p.velocity);
        p.animated_velocity = transform_vector(shift, p.animated_velocity);
    }
}

// Replay only motion and the starts already admitted. The real clock and serial have advanced.
void catch_up(const Modules& m, const ParticleState& st, ParticleData& data, const GpuStep& tick) {
    if (tick.shifted) shift_particles(data, tick.shift);
    ParticleState clock;
    clock.seed = st.seed;
    clock.serial = tick.first_serial;
    clock.elapsed = tick.elapsed - static_cast<double>(tick.dt);
    Frame f = tick.frame;
    f.self_emission = false;
    f.world = nullptr;
    f.dt = tick.dt;
    const auto& births = tick.births;
    if (births) for (std::size_t i = 0; i < births->integrate; ++i) data.particles.push_back(births->particles[i]);
    (void)step(m, clock, data, f, nullptr);
    if (births && births->particles.size() > births->integrate) {
        for (std::size_t i = births->integrate; i < births->particles.size(); ++i) data.particles.push_back(births->particles[i]);
    } else if (tick.spawn) {
        // A path changed before the first view consumed even one tick.
        clock.time = tick.system_t * m.main->duration;
        (void)vfx::emit(m, clock, data, f, tick.spawn);
    }
}

// Two pending ticks with explicit starts cannot spread their births over the combined duration.
void combine_starts(const Modules& m, const ParticleState& st, const GpuRing& ring, GpuStep& a, const GpuStep& b) {
    ParticleData starts;
    catch_up(m, st, starts, a);
    catch_up(m, st, starts, b);
    a.births.reset();
    a.spawn = 0;
    std::size_t next = 0;
    for (const Particle& p : starts.particles) {
        while (next < ring.slots.size() && ring.slots[next].id < p.id) ++next;
        if (next == ring.slots.size() || ring.slots[next].id != p.id) continue;
        if (!a.births) a.births = std::make_shared<GpuBirths>();
        a.births->slots.push_back(ring.slots[next].index);
        a.births->particles.push_back(p);
    }
    a.expire = std::max(a.expire, b.expire);
    a.dt += b.dt;
    a.system_t = b.system_t;
    a.elapsed = b.elapsed;
    a.frame = b.frame;
    a.capacity = b.capacity;
}

}  // namespace

struct System::Impl {
    explicit Impl(ecs::World& w) : origin(w) {}
    scene::OriginWatch origin;
    std::unordered_map<std::uint64_t, scene::Mat4> gpu_shift;  // a GPU emitter's moves since its last update
    std::unique_ptr<ecs::Query> emitters, trails;
    std::unordered_map<std::uint64_t, scene::Mat4> previous;
    std::unordered_map<std::uint64_t, float> owed;  // PauseAndCatchup: seconds to catch up when back in view
    std::unordered_map<std::uint64_t, GpuRing> rings;
    std::uint64_t gpu_update = 0;
    std::vector<Item> items;
    std::size_t item_count = 0;
    // scratch kept between frames: no allocation in a steady state
    std::vector<ecs::Entity> entities;
    std::unordered_set<std::uint64_t> subs, seen;
    std::vector<std::vector<CollisionPlane>> planes;
    std::vector<std::size_t> cpu;
    std::vector<std::uint64_t> stale;
    GraphRuntime graphs;
};

std::string_view budget_row(std::string_view tier, std::string_view family) noexcept {
    if (family == "mobile") return family;
    return tier == "low" || tier == "deck" ? "low" : "desktop";
}

Budget budget_for_tier(std::string_view tier, std::string_view family) { return budget_for(budget_row(tier, family)); }

Budget budget_for(std::string_view profile) {
    Budget b;
    if (budget_row(profile, {}) == "low") { b.row = "low"; b.max_particles = 40000; b.max_gpu_particles = 200000; b.max_emitters = 512; b.max_trail_points = 16; b.gpu_threshold = 8192; b.lod_bias = 0.6f; b.cpu_ms = 3; b.gpu_ms = 3; b.max_decals = 128; }
    else if (profile == "mobile" || profile == "ios" || profile == "android") { b.row = "mobile"; b.max_particles = 20000; b.max_gpu_particles = 0; b.max_emitters = 256; b.max_trail_points = 12; b.gpu_path = false; b.lod_bias = 0.5f; b.cpu_ms = 2.5f; b.gpu_ms = 2.5f; b.max_decals = 64; }
    else if (profile == "web") { b.row = "web"; b.max_particles = 30000; b.max_gpu_particles = 0; b.max_emitters = 512; b.max_trail_points = 16; b.gpu_path = false; b.lod_bias = 0.6f; b.max_decals = 256; }
    else if (profile == "server") { b.row = "server"; b.max_particles = 0; b.max_gpu_particles = 0; b.max_emitters = 0; b.gpu_path = false; b.max_decals = 0; b.decals = false; }
    return b;
}

Budget budget_from_json(const core::json::Value& vfx, Budget b, std::vector<std::string>& issues) {
    if (vfx.type() != core::json::Type::Object) return b;
    for (const auto& [k, v] : vfx.as_object()) {
        auto u32 = [&](std::uint32_t& out) { if (v.is_number() && v.as_double() >= 0) out = static_cast<std::uint32_t>(v.as_int()); else issues.push_back("vfx." + k + ": a count"); };
        auto f32 = [&](float& out) { if (v.is_number()) out = static_cast<float>(v.as_double()); else issues.push_back("vfx." + k + ": a number"); };
        if (k == "max_particles") u32(b.max_particles);
        else if (k == "max_gpu_particles") u32(b.max_gpu_particles);
        else if (k == "max_emitters") u32(b.max_emitters);
        else if (k == "max_trail_points") u32(b.max_trail_points);
        else if (k == "gpu_threshold") u32(b.gpu_threshold);
        else if (k == "gpu_path") { if (v.type() == core::json::Type::Bool) b.gpu_path = v.as_bool(); else issues.push_back("vfx.gpu_path: true or false"); }
        else if (k == "lod_bias") f32(b.lod_bias);
        else if (k == "max_step") f32(b.max_step);
        else if (k == "cpu_ms") f32(b.cpu_ms);
        else if (k == "gpu_ms") f32(b.gpu_ms);
        else if (k == "max_decals") u32(b.max_decals);
        else if (k == "decals") { if (v.type() == core::json::Type::Bool) b.decals = v.as_bool(); else issues.push_back("vfx.decals: true or false"); }
        else issues.push_back(std::string(kUnknownKeyHead) + k + std::string(kUnknownKeyTail));
    }
    return b;
}

core::json::Value budget_to_json(const Budget& b) {
    core::json::Object o;
    o.emplace_back("max_particles", core::json::Value(static_cast<std::int64_t>(b.max_particles)));
    o.emplace_back("max_gpu_particles", core::json::Value(static_cast<std::int64_t>(b.max_gpu_particles)));
    o.emplace_back("max_emitters", core::json::Value(static_cast<std::int64_t>(b.max_emitters)));
    o.emplace_back("max_trail_points", core::json::Value(static_cast<std::int64_t>(b.max_trail_points)));
    o.emplace_back("gpu_path", core::json::Value(b.gpu_path));
    o.emplace_back("gpu_threshold", core::json::Value(static_cast<std::int64_t>(b.gpu_threshold)));
    o.emplace_back("lod_bias", core::json::Value(static_cast<double>(b.lod_bias)));
    o.emplace_back("max_step", core::json::Value(static_cast<double>(b.max_step)));
    o.emplace_back("cpu_ms", core::json::Value(static_cast<double>(b.cpu_ms)));
    o.emplace_back("gpu_ms", core::json::Value(static_cast<double>(b.gpu_ms)));
    o.emplace_back("max_decals", core::json::Value(static_cast<std::int64_t>(b.max_decals)));
    o.emplace_back("decals", core::json::Value(b.decals));
    return core::json::Value(std::move(o));
}

namespace {
void unknown_budget_members(const core::json::Value& section, bool, std::vector<core::UnknownMember>& out) {
    std::vector<std::string> issues;
    (void)budget_from_json(section, Budget{}, issues);
    const core::json::Value known = budget_to_json(Budget{});
    std::vector<std::string_view> names;
    for (const auto& [name, value] : known.as_object()) names.push_back(name);
    for (const std::string& i : issues) {
        if (!i.starts_with(kUnknownKeyHead) || !i.ends_with(kUnknownKeyTail)) continue;
        const std::string key = i.substr(kUnknownKeyHead.size(), i.size() - kUnknownKeyHead.size() - kUnknownKeyTail.size());
        out.push_back({key, core::nearest_name(key, names)});
    }
}
JAGE_SETTINGS_SECTION_OF_READER("vfx", &unknown_budget_members);
}  // namespace

bool gpu_supported(const Modules& m, std::string* reason) noexcept {
    auto no = [&](const char* why) { if (reason != nullptr) *reason = why; return false; };
    if (m.main == nullptr) return no("no ParticleEmitter");
    if (m.main->start_size_3d || m.main->start_rotation_3d) return no("3D start size or rotation");
    if (m.main->simulation_space == ParticleSpace::Custom) return no("custom simulation space");
    if (Modules::on(m.trails)) return no("trails");
    if (Modules::on(m.shape) && m.shape->kind == ParticleShapeKind::Mesh) return no("mesh shape");
    if (m.subs != nullptr && !m.subs->emitters.empty()) return no("sub-emitters");
    if (Modules::on(m.decals)) return no("collision decals");
    if (Modules::on(m.inherit)) return no("inherit velocity");
    if (Modules::on(m.velocity)) {
        if (!curve_zero(m.velocity->orbital_x) || !curve_zero(m.velocity->orbital_y) || !curve_zero(m.velocity->orbital_z) || !curve_zero(m.velocity->radial)) return no("orbital or radial velocity");
    }
    if (Modules::on(m.size) && m.size->separate_axes) return no("size per axis");
    if (Modules::on(m.size_speed) && m.size_speed->separate_axes) return no("size by speed per axis");
    if (Modules::on(m.rotation) && m.rotation->separate_axes) return no("3D rotation over lifetime");
    if (Modules::on(m.rotation_speed) && m.rotation_speed->separate_axes) return no("3D rotation by speed");
    if (Modules::on(m.limit) && m.limit->separate_axes) return no("velocity limit per axis");
    if (Modules::on(m.collision) && m.collision->kind == ParticleCollisionKind::Planes && m.collision->planes.size() > 4) return no("more than four collision planes");
    if (m.renderer != nullptr && m.renderer->render_mode == ParticleRenderMode::Mesh) return no("mesh particles");
    if (m.renderer != nullptr && (m.renderer->sort_mode == ParticleSort::ByDistance || m.renderer->sort_mode == ParticleSort::ByDepth)) return no("sorting by distance");
    return true;
}

System::System(ecs::World& world) : impl_(std::make_unique<Impl>(world)), world_(world), world_id_(world.id()) {
    link_vfx_components();
    impl_->emitters = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<ParticleEmitter>()}, {}, {}, {}, false});
    impl_->trails = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<TrailRenderer>()}, {}, {}, {}, false});
    budget_ = budget_for(shaders::default_profile());
    read_gravity();
    Registry& all = registry();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.systems[world_id_] = this;
}

System::~System() {
    Registry& all = registry();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.systems.find(world_id_);
    if (it != all.systems.end() && it->second == this) all.systems.erase(it);
}

void System::read_gravity() {
    const physics::Vec3 g = physics::gravity(world_);
    gravity_ = {g.x, g.y, g.z};
}

ecs::Query& System::emitter_query() noexcept JAGE_LIFETIMEBOUND { return *impl_->emitters; }
GraphRuntime& System::graph_runtime() noexcept JAGE_LIFETIMEBOUND { return impl_->graphs; }
const GraphRuntime& System::graph_runtime() const noexcept JAGE_LIFETIMEBOUND { return impl_->graphs; }
const scene::OriginWatch& System::origin() const noexcept JAGE_LIFETIMEBOUND { return impl_->origin; }

// What the systems keep in world space follows a floating origin's move, so it reads as no motion and no distance travelled.
void System::follow_origin() {
    if (!impl_->origin.moved()) return;
    ++origin_moves_;
    const scene::OriginWatch& o = impl_->origin;
    for (auto& [id, m] : impl_->previous) o.map_matrix(m.m);
    impl_->graphs.follow_origin(world_, o);
    for (std::uint32_t i = 0; i < decal_count_; ++i) {  // presentation: outside a snapshot, so they map on a restore as well
        PooledDecal& d = decals_[(decal_head_ + i) % decals_.size()];
        d.position = o.map(d.position);
        d.normal = o.map_direction(d.normal);
        d.tangent = o.map_direction(d.tangent);
    }
    const bool restored = o.restored();  // a snapshot restore brought the particles and trails back in their frame
    for (ecs::ChunkView& v : impl_->emitters->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const ecs::Entity e = v.entities()[r];
            const ParticleEmitter& main = *world_.get_read<ParticleEmitter>(e);
            const bool world_space = main.simulation_space == ParticleSpace::World;
            if (ParticleState* st = world_.get<ParticleState>(e)) {
                if (world_space && st->on_gpu) {  // the GPU's particles are the system's own: they map on a restore as well
                    const auto [it, fresh] = impl_->gpu_shift.try_emplace(e.id());
                    if (fresh) it->second = scene::Mat4::identity();
                    o.map_matrix(it->second.m);
                }
                if (restored) continue;
                st->last_position = o.map(st->last_position);
                const schema::Vec3 a = o.map(st->bounds_min), b = o.map(st->bounds_max);
                st->bounds_min = {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
                st->bounds_max = {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
            }
            if (restored) continue;
            if (ParticleData* d = world_space ? world_.get<ParticleData>(e) : nullptr)
                for (Particle& p : d->particles) {
                    p.position = o.map(p.position);
                    p.velocity = o.map_direction(p.velocity);
                    p.animated_velocity = o.map_direction(p.animated_velocity);
                }
            const ParticleTrails* trails = world_.get_read<ParticleTrails>(e);
            if (ParticleTrailData* td = trails != nullptr && trails->world_space ? world_.get<ParticleTrailData>(e) : nullptr)
                for (TrailPoint& p : td->points) p.position = o.map(p.position);
        }
    if (restored) return;
    for (ecs::ChunkView& v : impl_->trails->chunks())
        for (TrailRenderer& t : v.get<TrailRenderer>())
            for (TrailPoint& p : t.points) p.position = o.map(p.position);
}
ecs::Query& System::trail_query() noexcept JAGE_LIFETIMEBOUND { return *impl_->trails; }

Frame System::frame_of(ecs::Entity e, float dt) {
    Frame f;
    f.emitter = world_matrix(world_, e);
    const auto prev = impl_->previous.find(e.id());
    f.previous = prev != impl_->previous.end() ? prev->second : f.emitter;
    if (const auto* t = world_.get_read<scene::Transform>(e)) f.local_scale = t->scale;
    f.dt = dt;
    f.gravity = gravity_;
    f.world = collider_.get();
    if (const auto* main = world_.get_read<ParticleEmitter>(e); main != nullptr && main->simulation_space == ParticleSpace::Custom) {
        const ecs::Entity c = ecs::Entity::from_id(main->custom_space.id);
        f.custom = world_.alive(c) ? world_matrix(world_, c) : f.emitter;
    }
    return f;
}

bool System::gpu_path(ecs::Entity e) const {
    const auto* st = world_.get_read<ParticleState>(e);
    return st != nullptr && st->on_gpu;
}

std::uint32_t System::room() const noexcept { return budget_.max_particles > alive_ ? budget_.max_particles - alive_ : 0; }

bool System::may_add() const noexcept { return !deferred_ || core::thread_step_depth() > 0; }

bool System::has_presentation(ecs::Entity e) const noexcept {
    return world_.has<ParticleState>(e) && world_.has<ParticleData>(e) && world_.has<ParticleTrailData>(e);
}

namespace {
// the presentation components of an emitter, added where a structural change may happen (inside a step, or un-attached)
bool ensure_presentation(ecs::World& w, ecs::Entity e, bool may_add) {
    const bool has = w.has<ParticleState>(e) && w.has<ParticleData>(e) && w.has<ParticleTrailData>(e);
    if (has || !may_add) return has;
    for (const ecs::TypeId t : {ecs::type_id<ParticleState>(), ecs::type_id<ParticleData>(), ecs::type_id<ParticleTrailData>()}) (void)w.add(e, t);
    return w.has<ParticleState>(e) && w.has<ParticleData>(e) && w.has<ParticleTrailData>(e);
}
}  // namespace
void System::set_budget(const Budget& b) {
    budget_ = b;
    if (decals_.empty() || decals_.size() == b.max_decals) return;
    // a new pool size keeps the newest decals, oldest first
    std::vector<PooledDecal> kept;
    const std::uint32_t keep = std::min(decal_count_, b.max_decals);
    kept.reserve(b.max_decals);
    for (std::uint32_t i = decal_count_ - keep; i < decal_count_; ++i) kept.push_back(decal(i));
    kept.resize(b.max_decals);
    decals_ = std::move(kept);
    decal_head_ = 0;
    decal_count_ = keep;
}

void System::set_decals(bool on) noexcept {
    decals_on_ = on;
    if (!on) clear_decals();
}

bool System::place_decal(const PooledDecal& d) {
    if (!decals_enabled()) return false;
    if (decals_this_frame_ >= budget_.max_decals) { ++stats_.decals_capped; return false; }
    if (decals_.size() != budget_.max_decals) { decals_.assign(budget_.max_decals, PooledDecal{}); decal_head_ = decal_count_ = 0; }
    const auto cap = static_cast<std::uint32_t>(decals_.size());
    PooledDecal& slot = decals_[(decal_head_ + decal_count_) % cap];
    if (decal_count_ == cap) { decal_head_ = (decal_head_ + 1) % cap; ++stats_.decals_recycled; }
    else ++decal_count_;
    slot = d;
    slot.serial = decal_serial_++;
    ++decals_this_frame_;
    ++stats_.decals_placed;
    return true;
}

void System::age_decals(float dt) noexcept {
    decals_this_frame_ = 0;
    if (decal_count_ == 0) return;
    // ages every decal and drops the expired ones, keeping the ring oldest first
    const auto cap = static_cast<std::uint32_t>(decals_.size());
    std::uint32_t out = 0;
    for (std::uint32_t k = 0; k < decal_count_; ++k) {
        PooledDecal& d = decals_[(decal_head_ + k) % cap];
        d.age += dt;
        if (d.age >= d.lifetime) { ++stats_.decals_expired; continue; }
        if (out != k) decals_[(decal_head_ + out) % cap] = d;
        ++out;
    }
    decal_count_ = out;
}

void System::place_hits(std::span<const ParticleEvent> events, const ParticleCollisionDecal& m, std::uint32_t seed) {
    constexpr float kTurn = 6.2831853f;
    std::uint32_t k = 0;
    for (const ParticleEvent& ev : events) {
        if (ev.type != ParticleSubEmitterType::Collision) continue;
        const std::uint32_t h = hash32(hash32(seed, ev.id), (static_cast<std::uint32_t>(updates_) << 10) ^ k++);
        if (ev.speed < m.min_speed || random01(h, channel::kDecal) >= m.probability) continue;
        PooledDecal d;
        d.position = ev.surface;
        d.normal = normalize(ev.normal);
        // the tangent frame of the normal, turned by the hash's roll (deterministic sine and cosine)
        const schema::Vec3 up = std::fabs(d.normal.y) < 0.99f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0};
        const schema::Vec3 t0 = normalize(cross(up, d.normal)), b0 = cross(d.normal, t0);
        const float roll = random01(h, channel::kDecalRoll) * kTurn;
        d.tangent = t0 * dcos(roll) + b0 * dsin(roll);
        d.size = std::max(0.0f, evaluate(m.size, ev.age, random01(h, channel::kDecalSize)));
        d.depth = m.depth;
        d.lifetime = m.lifetime;
        d.fade = m.fade;
        d.opacity = std::clamp(m.opacity, 0.0f, 1.0f);
        d.draw_distance = m.draw_distance;
        d.material = m.material.id;
        d.look = m.look;
        if (d.size > 0) (void)place_decal(d);
    }
}

std::uint32_t System::emit_into(ecs::Entity e, Frame frame, std::uint32_t count, const EmitValues* values) {
    if (!count) return 0;
    const Modules m = Modules::of(world_, e);
    auto& st = *world_.get<ParticleState>(e);
    const auto& main = *m.main;
    auto& data = *world_.get<ParticleData>(e);
    const bool gpu = st.on_gpu || (gpu_available_ && budget_.gpu_path && main.max_particles <= budget_.max_gpu_particles &&
        (main.path == ParticlePath::Gpu || (main.path == ParticlePath::Auto && main.max_particles >= budget_.gpu_threshold)) && gpu_supported(m));
    if (st.on_gpu) {
        GpuRing& ring = impl_->rings[e.id()];
        ring.index(st.elapsed);
        const std::size_t held = data.particles.size() + ring.slots.size();
        frame.budget = held < main.max_particles ? main.max_particles - static_cast<std::uint32_t>(held) : 0;
    } else if (!gpu) frame.budget = room();
    const auto n = vfx::emit(m, st, data, frame, count, values);
    if (!gpu) alive_ += n;
    return n;
}

std::uint32_t System::emit(ecs::Entity e, std::uint32_t count, const EmitValues* values) {
    if (!world_.has<ParticleEmitter>(e) || !ensure_presentation(world_, e, may_add())) return 0;
    return emit_into(e, frame_of(e, 0), count, values);
}

std::uint64_t System::seed_id(ecs::Entity e) const noexcept {
    if (!edit_view_) return e.id();
    std::uint64_t place = 0;
    for (ecs::Entity at = e; at.valid();) {
        if (const auto* stable = world_.get_read<ecs::StableId>(at)) return core::hash_combine(stable->value, place);
        const ecs::Entity up = ecs::parent_of(world_, at);
        if (!up.valid()) break;
        std::uint64_t index = 0;
        for (const schema::EntityRef c : ecs::children_of(world_, up)) { if (c.id == at.id()) break; ++index; }
        place = core::hash_combine(place, index + 1);
        at = up;
    }
    return e.id();
}

std::uint32_t System::burst(ecs::Entity e, float speed, float size, bool with_children) { return burst_moved(e, speed, size, with_children, nullptr); }

std::uint32_t System::burst_at(ecs::Entity e, const schema::Vec3& at, const schema::Vec3& normal, float speed, float size) {
    const scene::Mat4 placed = world_matrix(world_, e);
    // the shortest turn from +y onto the normal; straight down turns half round x
    const schema::Vec3 n = normalize(normal);
    const float s = std::sqrt(std::max(0.0f, 2 * (1 + n.y)));
    const schema::Quat turn = s > 1e-3f ? schema::Quat{n.z / s, 0, -n.x / s, s / 2} : schema::Quat{1, 0, 0, 0};
    const scene::Mat4 move = scene::Mat4::trs(at, turn, {1, 1, 1}) * scene::Mat4::translation(-placed.m[12], -placed.m[13], -placed.m[14]);
    return burst_moved(e, speed, size, true, &move);
}

std::uint32_t System::burst_moved(ecs::Entity e, float speed, float size, bool with_children, const scene::Mat4* move) {
    std::uint32_t made = 0;
    const auto bursts = [&] { const auto* main = world_.get_read<ParticleEmitter>(e); return main != nullptr && !main->bursts.empty() ? main : nullptr; };
    if (bursts() != nullptr && ensure_presentation(world_, e, may_add())) {
        const ParticleEmitter* main = bursts();
        ParticleState& st = *world_.get<ParticleState>(e);
        if (st.seed == 0 && st.serial == 0) st.seed = main->auto_random_seed ? hash32(static_cast<std::uint32_t>(seed_id(e)) ^ hash32(static_cast<std::uint32_t>(seed_id(e) >> 32)), 1) : main->seed;
        EmitValues values;
        values.speed_scale = std::max(speed, 0.0f);
        values.lifetime_scale = std::clamp(speed, 0.5f, 3.0f);  // a faster throw flies longer
        values.size_scale = values.shape_scale = std::max(size, 0.0f);
        Frame f = frame_of(e, 0);
        ParticleData& data = *world_.get<ParticleData>(e);
        const std::size_t first = data.particles.size();
        const scene::Mat4 to_world = simulation_to_world(*main, f);
        if (move != nullptr) f.previous = f.emitter = *move * f.emitter;
        made = emit_into(e, f, burst_count(*main, hash32(st.seed, st.serial + 1)), &values);
        // particles kept in the emitter's or a custom space: the same place in the world, seen from that space
        if (move != nullptr && main->simulation_space != ParticleSpace::World) {
            const scene::Mat4 there = to_world.inverse() * *move * to_world;
            for (std::size_t i = first; i < data.particles.size(); ++i) {
                Particle& p = data.particles[i];
                p.position = there.transform_point(p.position);
                p.velocity = transform_vector(there, p.velocity);
            }
        }
    }
    if (with_children) for (const schema::EntityRef c : std::vector<schema::EntityRef>(ecs::children_of(world_, e).begin(), ecs::children_of(world_, e).end())) made += burst_moved(ecs::Entity::from_id(c.id), speed, size, true, move);
    return made;
}

void System::play(ecs::Entity e, bool with_children) { request_play(*this, e, with_children); }
void System::stop(ecs::Entity e, bool with_children, bool clear_particles) { request_stop(*this, e, with_children, clear_particles); }
void System::pause(ecs::Entity e, bool with_children) { request_pause(*this, e, with_children); }
void System::simulate(ecs::Entity e, float seconds, bool with_children, bool restart) { request_simulate(*this, e, seconds, with_children, restart); }

void System::present_play(ecs::Entity e, Start how) {
    impl_->graphs.present_play(*this, e, how);
    const auto* main = world_.get_read<ParticleEmitter>(e);
    if (main == nullptr || how == Start::Keep || !ensure_presentation(world_, e, may_add())) return;
    ParticleState& st = *world_.get<ParticleState>(e);
    if (how == Start::IfIdle) { if (!st.playing) vfx::play(*main, st, seed_id(e)); return; }
    if (how == Start::Resume || (how == Start::Unchanged && st.paused)) { st.paused = false; return; }  // Play after Pause resumes
    if (how == Start::Restart || !st.playing || !st.emitting) { st.paused = false; vfx::play(*main, st, seed_id(e)); }
}

void System::present_stop(ecs::Entity e, bool clear_particles) {
    impl_->graphs.present_stop(*this, e, clear_particles);
    if (auto* st = world_.get<ParticleState>(e)) { st->emitting = false; st->playing = false; st->delay = -1; }
    if (clear_particles) {
        forget_gpu(e);
        if (auto* d = world_.get<ParticleData>(e)) d->particles.clear();
    }
}

void System::present_pause(ecs::Entity e) {
    impl_->graphs.present_pause(*this, e);
    if (world_.has<ParticleEmitter>(e) && ensure_presentation(world_, e, may_add())) world_.get<ParticleState>(e)->paused = true;
}

void System::clear(ecs::Entity e, bool with_children) {
    impl_->graphs.clear(e);
    forget_gpu(e);
    if (auto* d = world_.get<ParticleData>(e)) d->particles.clear();
    if (auto* t = world_.get<ParticleTrailData>(e)) t->points.clear();
    if (with_children) for (const schema::EntityRef c : std::vector<schema::EntityRef>(ecs::children_of(world_, e).begin(), ecs::children_of(world_, e).end())) clear(ecs::Entity::from_id(c.id), true);
}

void System::present_simulate(ecs::Entity x, float seconds, bool restart) {
    impl_->graphs.present_simulate(*this, x, seconds, restart);
    if (!world_.has<ParticleEmitter>(x)) return;
    if (restart) { present_stop(x, true); present_play(x, Start::Restart); }
    if (!ensure_presentation(world_, x, may_add())) return;
    const float step_s = std::max(0.001f, budget_.max_step);
    const Modules m = Modules::of(world_, x);
    ParticleData& data = *world_.get<ParticleData>(x);
    for (float done = 0; done < seconds; done += step_s) {
        Frame f = frame_of(x, std::min(step_s, seconds - done));
        const std::size_t before = data.particles.size();
        f.budget = room();
        (void)step(m, *world_.get<ParticleState>(x), data, f, nullptr);
        alive_ = alive_ - std::min(alive_, static_cast<std::uint32_t>(before)) + static_cast<std::uint32_t>(data.particles.size());
        if (const auto* tr = m.trails; tr != nullptr && tr->enabled) update_trails(m, *world_.get<ParticleState>(x), data, *world_.get<ParticleTrailData>(x), budget_.max_trail_points);
    }
}

void System::submit_graph_update(GraphGpuUpdate u) {
    for (GraphGpuUpdate& older : graph_updates_) {
        if (!(older.entity == u.entity) || older.system != u.system) continue;
        // an update of an older ring never merges into a new one
        if (!older.consumed && older.generation == u.generation) {
            u.dt += older.dt;
            for (std::size_t i = 0; i < u.outputs.size() && i < older.outputs.size(); ++i) {
                auto& look = u.outputs[i];
                if (!look.motion_vectors || look.motion_seconds <= 0) continue;
                look.motion_seconds = u.dt;
                look.motion_previous = older.outputs[i].motion_previous;
            }
            if (older.spawn > 0) {
                u.sources = graph::merge_gpu_sources(older.sources, older.spawn, u.sources);
                u.first_serial = older.first_serial;
                u.spawn += older.spawn;
            }
            if (older.shifted) {
                u.shift = u.shifted ? u.shift * older.shift : older.shift;
                u.shifted = true;
            }
        }
        older = std::move(u);
        return;
    }
    graph_updates_.push_back(std::move(u));
}

void System::consume_graph_update(ecs::Entity e, std::uint32_t system, std::uint64_t update) noexcept {
    for (GraphGpuUpdate& u : graph_updates_)
        if (u.entity == e && u.system == system && u.update == update) u.consumed = true;
}

void System::forget_gpu(ecs::Entity e) {
    impl_->rings.erase(e.id());
    impl_->gpu_shift.erase(e.id());
    std::erase_if(gpu_updates_, [&](const GpuUpdate& u) { return u.entity == e; });
    if (auto* st = world_.get<ParticleState>(e)) {
        st->on_gpu = false;
        st->gpu_issued = st->gpu_consumed = 0;
    }
}

void System::flush_gpu_births(ecs::Entity e) {
    ParticleState& st = *world_.get<ParticleState>(e);
    ParticleData& data = *world_.get<ParticleData>(e);
    if (!st.on_gpu || data.particles.empty()) return;
    std::erase_if(gpu_updates_, [&](const GpuUpdate& u) { return u.entity == e; });
    update_gpu(e, Modules::of(world_, e), st, data, frame_of(e, 0), 0);
}

void System::update_gpu(ecs::Entity e, const Modules& m, ParticleState& st, ParticleData& data, const Frame& frame, std::uint32_t want) {
    const ParticleEmitter& main = *m.main;
    GpuRing& ring = impl_->rings[e.id()];
    const double before = st.elapsed - static_cast<double>(frame.dt);
    if (!data.particles.empty() || (ring.capacity && ring.capacity != main.max_particles && !ring.spawns.empty())) ring.index(before);
    auto& spawns = ring.spawns;
    const std::uint32_t oldest = spawns.empty() ? st.serial : spawns.front().first;
    std::size_t gone = 0;
    while (gone < spawns.size() && st.elapsed >= spawns[gone].until) ++gone;
    spawns.erase(spawns.begin(), spawns.begin() + static_cast<std::ptrdiff_t>(gone));
    const float sys_t = st.time / std::max(0.05f, main.duration);
    const float low = evaluate(main.start_lifetime, sys_t, 0), high = evaluate(main.start_lifetime, sys_t, 1);
    double step_expire = st.elapsed + static_cast<double>(std::max(0.0001f, std::max(low, high)));
    std::shared_ptr<GpuBirths> births;
    if (!data.particles.empty()) {
        births = std::make_shared<GpuBirths>();
        births->integrate = static_cast<std::uint32_t>(data.particles.size());
        births->slots.reserve(births->integrate);
        births->particles.reserve(births->integrate);
        const scene::Mat4 to_world = simulation_to_world(main, frame);
        const schema::Vec3 centre{frame.emitter.m[12], frame.emitter.m[13], frame.emitter.m[14]};
        const float scale = size_scale(main, frame);
        for (const Particle& p : data.particles) {
            births->slots.push_back(ring.place(p.id, p.remaining));
            births->particles.push_back(p);
            step_expire = std::max(step_expire, before + static_cast<double>(p.remaining));
            const float distance = length(to_world.transform_point(p.position) - centre);
            ring.reach = std::max(ring.reach, distance + std::abs(p.size * scale) + length(transform_vector(to_world, p.velocity)) * p.remaining);
        }
        data.particles.clear();
    }
    ring.age(frame.dt);
    if (ring.slots.empty() && !births && !ring.transfer) {
        ring.indexed = false;
        ring.next = 0;
        ring.free.clear();
        ring.reach = 0;
    }
    std::uint32_t held = static_cast<std::uint32_t>(ring.slots.size());
    for (const GpuSpawn& s : spawns) held += s.count;
    const std::uint32_t spawn = std::min(want, main.max_particles > held ? main.max_particles - held : 0u);
    if (spawn) {
        const GpuSpawn batch{st.elapsed + static_cast<double>(curve_max(main.start_lifetime)), st.elapsed, st.serial, spawn, st.seed, low, high, frame.dt};
        if (!ring.indexed) spawns.push_back(batch);
        else {
            if (!births) births = std::make_shared<GpuBirths>();
            // While the copy travels, resolve both paths' automatic starts once.
            if (ring.transfer && ring.transfer->issued) {
                ParticleState state = st;
                ParticleData starts;
                (void)vfx::emit(m, state, starts, frame, spawn);
                for (const Particle& p : starts.particles) births->particles.push_back(p);
            }
            for (std::uint32_t k = 0; k < spawn; ++k) {
                const auto j = births->integrate + k;
                const float left = j < births->particles.size() ? births->particles[j].remaining : batch.remaining(k, st.elapsed);
                births->slots.push_back(ring.place(st.serial + k + 1, left));
            }
        }
    }
    const std::uint32_t capacity = std::max({1u, ring.capacity, main.max_particles, ring.next});
    ring.capacity = capacity;
    bool step_shifted = false;
    scene::Mat4 step_shift{};
    if (const auto sh = impl_->gpu_shift.find(e.id()); sh != impl_->gpu_shift.end()) {
        step_shift = sh->second;
        step_shifted = true;
        impl_->gpu_shift.erase(sh);
    }
    GpuStep tick{st.serial, spawn, frame.dt, sys_t, st.elapsed, step_expire, frame, step_shifted, step_shift, births, capacity};
    tick.frame.planes = {};
    if (ring.transfer && ring.transfer->issued) ring.after_copy.push_back(tick);
    // an unconsumed update keeps per-tick steps (shared_ptr for O(1) copy into gpu_updates_, capped at 64)
    GpuUpdate& g = ring.pending;
    if (st.gpu_issued != 0 && st.gpu_consumed != st.gpu_issued) {
        if (!g.steps) {
            g.steps = std::make_shared<std::vector<GpuStep>>();
            g.steps->push_back(g.first_step());
        } else if (g.steps.use_count() > 1) {
            g.steps = std::make_shared<std::vector<GpuStep>>(*g.steps);
        }
        std::vector<GpuStep>& steps = *g.steps;
        steps.push_back(tick);
        for (GpuStep& step : steps) {
            if (st.elapsed >= step.expire) { step.spawn = 0; step.births.reset(); }
        }
        std::size_t out_n = 0;
        for (std::size_t si = 0; si < steps.size(); ++si) {
            GpuStep& step = steps[si];
            if (out_n > 0 && !steps[out_n - 1].births && !step.births && steps[out_n - 1].spawn == 0 && step.spawn == 0 && !step.shifted) {
                GpuStep& prev = steps[out_n - 1];
                prev.dt += step.dt;
                prev.system_t = step.system_t;
                prev.elapsed = step.elapsed;
                prev.frame = step.frame;
                continue;
            }
            if (out_n != si) steps[out_n] = std::move(step);
            ++out_n;
        }
        steps.resize(out_n);
        constexpr std::size_t kMaxGpuSteps = 64;
        while (steps.size() > kMaxGpuSteps) {
            std::size_t merge_at = 0;
            while (merge_at + 1 < steps.size()) {
                const GpuStep& a = steps[merge_at];
                const GpuStep& b = steps[merge_at + 1];
                const bool automatic = (!a.births && !b.births) ||
                    (a.births && b.births && a.births->particles.empty() && b.births->particles.empty());
                if (automatic && !b.shifted && a.capacity == b.capacity && (a.spawn == 0 || b.spawn == 0 || a.first_serial + a.spawn == b.first_serial)) break;
                ++merge_at;
            }
            if (merge_at + 1 >= steps.size()) {
                merge_at = 0;
                while (merge_at + 1 < steps.size() && (steps[merge_at + 1].shifted ||
                    (!steps[merge_at].births && !steps[merge_at + 1].births))) ++merge_at;
                if (merge_at + 1 >= steps.size()) break;
                combine_starts(m, st, ring, steps[merge_at], steps[merge_at + 1]);
                steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(merge_at + 1));
                continue;
            }
            GpuStep& a = steps[merge_at];
            const GpuStep& b = steps[merge_at + 1];
            if (a.births) {
                if (a.births.use_count() > 1) a.births = std::make_shared<GpuBirths>(*a.births);
                auto& slots = a.births->slots;
                slots.insert(slots.end(), b.births->slots.begin(), b.births->slots.end());
            }
            if (a.spawn == 0 && b.spawn > 0) {
                a.first_serial = b.first_serial;
                a.expire = b.expire;
            } else if (a.spawn > 0 && b.spawn > 0) {
                a.expire = std::max(a.expire, b.expire);
            }
            a.dt += b.dt;
            a.spawn += b.spawn;
            a.system_t = b.system_t;
            a.elapsed = b.elapsed;
            a.frame = b.frame;
            steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(merge_at + 1));
        }
        g.dt += frame.dt;
        g.spawn += spawn;
        if (step_shifted) {
            g.shift = g.shifted ? step_shift * g.shift : step_shift;
            g.shifted = true;
        }
    } else {
        g = GpuUpdate{};
        g.births = births;
        g.reset = st.gpu_issued == 0;
        g.entity = e;
        g.dt = frame.dt;
        g.first_serial = st.serial;
        g.spawn = spawn;
        g.step_expire = step_expire;
        g.shifted = step_shifted;
        g.shift = step_shift;
    }
    st.serial += spawn;
    g.capacity = capacity;
    g.live = ring.indexed ? ring.next : std::min({capacity, st.serial - oldest, st.serial});
    g.live_first = ring.indexed ? 0u : st.serial - g.live;
    g.system_t = sys_t;
    g.elapsed = st.elapsed;
    g.seed = st.seed;
    g.frame = frame;
    g.frame.planes = {};
    g.update = ++impl_->gpu_update;
    g.readback = ring.transfer;
    if (g.readback && !g.readback->issued) {
        ring.after_copy.clear();
        g.readback->order.clear();
        for (const auto& slot : ring.slots) g.readback->order.push_back({slot.index, slot.id});
    }
    st.gpu_issued = static_cast<std::uint32_t>(g.update);
    procedural_bounds(m, frame, st.bounds_min, st.bounds_max);
    const schema::Vec3 extra{ring.reach, ring.reach, ring.reach};
    st.bounds_min = st.bounds_min - extra;
    st.bounds_max = st.bounds_max + extra;
    gpu_updates_.push_back(g);
    stats_.emitted += spawn;
}

void System::update(float dt_real, float time_scale) {
    JAGE_PROFILE_ZONE("vfx.update", "vfx");
    const std::int64_t start = platform::monotonic_ns(), cpu_start = platform::thread_cpu_ns();
    ++updates_;
    stats_ = Stats{};
    gpu_updates_.clear();
    std::erase_if(graph_updates_, [](const GraphGpuUpdate& u) { return u.consumed; });
    follow_origin();
    read_gravity();
    std::int64_t decal_cpu = platform::thread_cpu_ns();
    age_decals(dt_real * time_scale);
    decal_cpu = platform::thread_cpu_ns() - decal_cpu;
    const bool decals_live = decals_enabled();
    ecs::World& w = world_;
    if (!deferred_) stop_before_frame(*this);
    // the emitters, sorted by entity for a deterministic order; one without its presentation components draws from the next step
    std::vector<ecs::Entity>& entities = impl_->entities;
    entities.clear();
    for (ecs::ChunkView& v : impl_->emitters->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && has_presentation(v.entities()[r])) entities.push_back(v.entities()[r]);
    std::sort(entities.begin(), entities.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    std::vector<Item>& items_all = impl_->items;
    if (items_all.size() < entities.size()) items_all.resize(entities.size());
    const std::span<Item> items(items_all.data(), entities.size());
    std::unordered_set<std::uint64_t>& subs = impl_->subs;
    subs.clear();
    // components resolved here, on the driving thread: the jobs below write through these pointers alone
    for (std::size_t i = 0; i < items.size(); ++i) {
        Item& it = items[i];
        it.entity = entities[i];
        it.gpu = false; it.simulate = true; it.sub = false; it.steps = 1; it.distance = 0; it.dt = 0;
        it.events.clear();
        it.result = StepResult{};
        if (const auto* s = w.get_read<ParticleSubEmitters>(it.entity)) for (const ParticleSubEmitter& sub : s->emitters) subs.insert(sub.emitter.id);
    }
    for (Item& it : items) {
        it.st = w.get<ParticleState>(it.entity);
        it.data = w.get<ParticleData>(it.entity);
        it.td = w.get<ParticleTrailData>(it.entity);
    }
    stats_.emitters = static_cast<std::uint32_t>(items.size());
    // play state, frames, LOD, culling and the path of each emitter
    std::uint32_t alive = 0, gpu_slots = 0;
    for (Item& it : items) {
        const ParticleEmitter& main = *w.get_read<ParticleEmitter>(it.entity);
        ParticleState& st = *it.st;
        ParticleData& data = *it.data;
        it.sub = subs.contains(it.entity.id());
        it.m = Modules::of(w, it.entity);
        const float scaled = main.use_unscaled_time ? dt_real : dt_real * time_scale;
        it.dt = scaled * main.simulation_speed;
        it.frame = frame_of(it.entity, it.dt);
        it.frame.self_emission = !it.sub;
        // a system with a stop count starts in strict code (stop.cpp), the others here
        if (!it.sub && !stop_counted(main, false) && !st.playing && !st.finished && st.delay < 0 && (main.playing || (main.play_on_awake && st.elapsed == 0 && st.serial == 0))) {
            vfx::play(main, st, seed_id(it.entity));
            if (main.prewarm && main.loop) {
                // prewarm: one duration in the profile's steps, within the particle budget
                Frame f = frame_of(it.entity, std::max(0.001f, budget_.max_step));
                for (float t = 0; t < main.duration; t += f.dt) {
                    f.budget = budget_.max_particles > alive + data.particles.size() ? budget_.max_particles - alive - static_cast<std::uint32_t>(data.particles.size()) : 0;
                    (void)step(it.m, st, data, f, nullptr);
                }
            }
            // an emitter's start is its children's (Unity's Play with children): those that do not start by themselves
            std::vector<ecs::Entity> below{it.entity};
            for (std::size_t k = 0; k < below.size(); ++k)
                for (const schema::EntityRef c : ecs::children_of(w, below[k])) below.push_back(ecs::Entity::from_id(c.id));
            for (std::size_t k = 1; k < below.size(); ++k) {
                const auto* child = w.get_read<ParticleEmitter>(below[k]);
                auto* child_state = w.get<ParticleState>(below[k]);
                if (child != nullptr && child_state != nullptr && !child_state->playing && !child->play_on_awake && !subs.contains(below[k].id()) && !stop_counted(*child, false)) vfx::play(*child, *child_state, below[k].id());
            }
        }
        if (it.sub && !st.playing) { st.playing = true; st.emitting = true; st.delay = 0; }
        const schema::Vec3 at{it.frame.emitter.m[12], it.frame.emitter.m[13], it.frame.emitter.m[14]};
        // out of view with particles (emitted or set by a script): their bounds decide the next culling, not the emitter's point
        if (!st.visible && !data.particles.empty() && !st.on_gpu)
            (void)particle_bounds(it.m, st, data, simulation_to_world(main, it.frame), size_scale(main, it.frame), st.bounds_min, st.bounds_max);
        it.distance = has_camera_ ? length(at - camera_) : 0.0f;
        // LOD by distance
        float rate = 1;
        if (it.m.lod != nullptr && has_camera_) {
            const float d = it.distance / std::max(0.0001f, budget_.lod_bias);
            if (it.m.lod->cull_distance > 0 && d > it.m.lod->cull_distance) { it.simulate = false; ++stats_.culled; }
            rate = d > it.m.lod->distance_2 ? it.m.lod->rate_2 : d > it.m.lod->distance_1 ? it.m.lod->rate_1 : 1.0f;
        }
        st.lod_rate = rate;
        it.frame.rate_scale = rate;
        if (st.paused) { it.simulate = false; ++stats_.paused; }
        // out of view: Automatic pauses a looping system, PauseAndCatchup owes the time
        else if (!st.visible && main.culling != ParticleCulling::AlwaysSimulate && (main.culling != ParticleCulling::Automatic || main.loop)) {
            if (main.culling == ParticleCulling::PauseAndCatchup) impl_->owed[it.entity.id()] += it.dt;
            it.simulate = false;
            ++stats_.paused;
        } else if (const auto owe = impl_->owed.find(it.entity.id()); owe != impl_->owed.end()) {
            it.dt += std::min(owe->second, 5.0f * std::max(0.05f, main.duration));
            it.frame.dt = it.dt;
            impl_->owed.erase(owe);
        }
        // the GPU path while its slots fit the profile's GPU budget, nearest entity id first
        const bool want_gpu = main.path == ParticlePath::Gpu || (main.path == ParticlePath::Auto && main.max_particles >= budget_.gpu_threshold);
        it.gpu = gpu_available_ && budget_.gpu_path && want_gpu && !it.sub && gpu_supported(it.m) && gpu_slots + main.max_particles <= budget_.max_gpu_particles;
        if (st.on_gpu) {
            GpuRing& ring = impl_->rings[it.entity.id()];
            if (it.gpu) {
                ring.transfer.reset();
                ring.after_copy.clear();
            } else {
                ring.index(st.elapsed);
                if (!ring.slots.empty() && st.gpu_consumed && (!ring.transfer || !ring.transfer->ready)) {
                    if (!ring.transfer) ring.transfer = std::make_shared<GpuReadback>();
                    it.gpu = true;
                } else {
                    ParticleData back;
                    if (ring.transfer && ring.transfer->ready) {
                        back = std::move(ring.transfer->data);
                        for (const GpuStep& tick : ring.after_copy) catch_up(it.m, st, back, tick);
                    } else if (!st.gpu_consumed && st.gpu_issued) {
                        if (ring.pending.steps) for (const auto& tick : *ring.pending.steps) catch_up(it.m, st, back, tick);
                        else catch_up(it.m, st, back, ring.pending.first_step());
                    }
                    if (const auto sh = impl_->gpu_shift.find(it.entity.id()); sh != impl_->gpu_shift.end()) shift_particles(back, sh->second);
                    for (const Particle& p : data.particles) back.particles.push_back(p);
                    data = std::move(back);
                    forget_gpu(it.entity);
                }
            }
        }
        if (it.gpu) gpu_slots += main.max_particles;
        st.on_gpu = it.gpu;
        if (!it.gpu) alive += static_cast<std::uint32_t>(data.particles.size());
        it.steps = std::max(1u, jage::core::saturate_cast<std::uint32_t>(std::ceil(it.dt / std::max(0.001f, budget_.max_step))));
    }
    // the graph effects: play state, distance, LOD; each system counts as an emitter
    GraphFrameInput gin;
    gin.dt_real = dt_real;
    gin.time_scale = time_scale;
    gin.camera = camera_;
    gin.has_camera = has_camera_;
    gin.wind = &wind_;
    gin.wind_ground = &wind_ground_;
    gin.gpu_available = gpu_available_;
    gin.collider = collider_.get();
    gin.update = updates_;
    gin.may_add = may_add();
    GraphRuntime& graphs = impl_->graphs;
    graphs.prepare(*this, gin, stats_);
    // the nearest max_emitters simulate; the particle budget is shared fairly among those that emit
    std::uint64_t weight = items.size();
    for (const GraphCandidate& c : graphs.candidates) weight += c.systems;
    if (weight > budget_.max_emitters) {
        struct Near { float distance; std::uint32_t weight; std::size_t index; bool graph; };
        std::vector<Near> order;
        for (std::size_t i = 0; i < items.size(); ++i) order.push_back(Near{items[i].distance, 1u, i, false});
        for (std::size_t i = 0; i < graphs.candidates.size(); ++i) order.push_back(Near{graphs.candidates[i].distance, graphs.candidates[i].systems, i, true});
        std::stable_sort(order.begin(), order.end(), [](const Near& a, const Near& b) { return a.distance < b.distance; });
        std::uint64_t used = 0;
        for (const Near& n : order) {
            used += n.weight;
            if (used <= budget_.max_emitters) continue;
            bool& sim = n.graph ? graphs.candidates[n.index].simulate : items[n.index].simulate;
            if (sim) { sim = false; ++stats_.culled; }
        }
    }
    std::uint32_t emitting = 0;
    for (const Item& it : items) if (it.simulate && !it.gpu) ++emitting;
    for (const GraphCandidate& c : graphs.candidates) if (c.simulate) emitting += c.cpu_systems;
    alive += graphs.cpu_alive;
    const std::uint32_t room_now = budget_.max_particles > alive ? budget_.max_particles - alive : 0;
    for (Item& it : items) {
        if (it.gpu) continue;
        it.frame.budget = emitting > 0 ? room_now / emitting + (room_now % emitting != 0 ? 1u : 0u) : room_now;
        if (room_now < budget_.max_particles / 8 && it.simulate) ++stats_.budget_limited;
    }
    // collision planes per emitter
    std::vector<std::vector<CollisionPlane>>& planes = impl_->planes;
    if (planes.size() < items.size()) planes.resize(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        planes[i].clear();
        const ParticleCollision* c = items[i].m.collision;
        if (c == nullptr || !c->enabled) continue;
        for (const schema::EntityRef ref : c->planes) {
            const ecs::Entity pe = ecs::Entity::from_id(ref.id);
            if (!w.alive(pe)) continue;
            const scene::Mat4 pm = world_matrix(w, pe);
            planes[i].push_back(CollisionPlane{{pm.m[12], pm.m[13], pm.m[14]}, normalize(schema::Vec3{pm.m[4], pm.m[5], pm.m[6]})});
        }
        items[i].frame.planes = planes[i];
    }
    // the CPU path on the job system: each job writes its emitter's state, particles and trail points through the resolved pointers
    std::vector<std::size_t>& cpu = impl_->cpu;
    cpu.clear();
    for (std::size_t i = 0; i < items.size(); ++i) if (items[i].simulate && !items[i].gpu) cpu.push_back(i);
    const std::uint32_t trail_cap = budget_.max_trail_points;
    auto run = [&items, &cpu, trail_cap, decals_live](std::size_t begin, std::size_t end) {
        for (std::size_t k = begin; k < end; ++k) {
            Item& it = items[cpu[k]];
            JAGE_PROFILE_ZONE("vfx.simulate", "vfx");
            ParticleState& st = *it.st;
            ParticleData& data = *it.data;
            Frame f = it.frame;
            f.dt = it.dt / static_cast<float>(it.steps);
            const bool events = (it.m.subs != nullptr && !it.m.subs->emitters.empty()) || (decals_live && Modules::on(it.m.decals));
            for (std::uint32_t s = 0; s < it.steps; ++s) {
                if (it.steps > 1) {
                    // sub-steps walk the emitter from its last pose to this one
                    const float a = static_cast<float>(s) / static_cast<float>(it.steps), b = static_cast<float>(s + 1) / static_cast<float>(it.steps);
                    for (int c = 12; c < 15; ++c) { f.previous.m[c] = it.frame.previous.m[c] + (it.frame.emitter.m[c] - it.frame.previous.m[c]) * a; f.emitter.m[c] = it.frame.previous.m[c] + (it.frame.emitter.m[c] - it.frame.previous.m[c]) * b; }
                }
                const StepResult r = step(it.m, st, data, f, events ? &it.events : nullptr);
                it.result.emitted += r.emitted; it.result.died += r.died; it.result.collided += r.collided; it.result.finished = r.finished;
                it.result.noise_points += r.noise_points;
                it.result.noise_scrolls += r.noise_scrolls;
                f.budget = f.budget > r.emitted ? f.budget - r.emitted : 0;
            }
            if (Modules::on(it.m.trails) && it.td != nullptr) update_trails(it.m, st, data, *it.td, trail_cap);
            const scene::Mat4 to_world = simulation_to_world(*it.m.main, it.frame);
            if (!particle_bounds(it.m, st, data, to_world, size_scale(*it.m.main, it.frame), st.bounds_min, st.bounds_max)) {
                const schema::Vec3 at{it.frame.emitter.m[12], it.frame.emitter.m[13], it.frame.emitter.m[14]};
                st.bounds_min = st.bounds_max = at;
            }
        }
    };
    // the CPU time of the steps, on every thread that ran one; the caller's wait for them (it yields in a loop) is not the engine's cost
    std::atomic<std::int64_t> step_cpu_ns{0};
    std::int64_t waited_cpu_ns = 0;
    if (cpu.size() > 1 && jobs::started()) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "vfx-simulate";
        d.subsystem = "vfx";
        d.count = cpu.size();
        d.batch = 1;
        d.fn = [&run, &step_cpu_ns](std::size_t begin, std::size_t end) {
            const std::int64_t t = platform::thread_cpu_ns();
            run(begin, end);
            step_cpu_ns.fetch_add(platform::thread_cpu_ns() - t, std::memory_order_relaxed);
        };
        d.signal = &done;
        const std::int64_t before = platform::thread_cpu_ns();
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
        waited_cpu_ns = platform::thread_cpu_ns() - before;
    } else {
        run(0, cpu.size());
    }
    // the GPU path: the clock and the emission here, the particles in vfx_particles.slang
    for (Item& it : items) {
        if (!it.gpu) continue;
        ParticleState& st = *it.st;
        const ParticleEmitter& main = *it.m.main;
        Frame f = it.frame;
        if (!it.simulate) {
            if (it.data->particles.empty() && !impl_->rings[it.entity.id()].transfer) continue;
            f.dt = 0;
        }
        const std::uint32_t want = it.simulate ? advance(it.m, st, f) : 0;
        st.last_position = {f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]};
        update_gpu(it.entity, it.m, st, *it.data, f, want);
        ++stats_.gpu_emitters;
        stats_.gpu_particles += main.max_particles;
        if (!st.emitting && !main.loop && want == 0) it.result.finished = st.elapsed > static_cast<double>(curve_max(main.start_lifetime) + main.duration);
    }
    // the graph effects the cut kept: their spawners, the CPU form and the GPU form's updates
    graphs.simulate(*this, gin, emitting > 0 ? room_now / emitting + (room_now % emitting != 0 ? 1u : 0u) : room_now, room_now, gpu_slots, stats_);
    // collision decals in emitter order, then event order: the same hits place the same decals
    if (decals_live) {
        const std::int64_t t = platform::thread_cpu_ns();
        for (const Item& it : items)
            if (it.simulate && !it.gpu && Modules::on(it.m.decals) && !it.events.empty()) place_hits(it.events, *it.m.decals, it.st->seed ^ static_cast<std::uint32_t>(it.entity.index));
        decal_cpu += platform::thread_cpu_ns() - t;
    }
    stats_.decals = decal_count_;
    stats_.decal_cpu_ns = decal_cpu;
    // the CPU particles alive now: what the sub-emitters and scripts may still add this frame
    alive = graphs.cpu_alive;
    for (const Item& it : items) if (!it.gpu) alive += static_cast<std::uint32_t>(it.data->particles.size());
    // sub-emitters fire in emitter order, then event order
    for (Item& it : items) {
        if (it.events.empty() || it.m.subs == nullptr) continue;
        const auto& list = it.m.subs->emitters;
        for (const ParticleEvent& ev : it.events) {
            for (std::size_t k = 0; k < list.size(); ++k) {
                const ParticleSubEmitter& sub = list[k];
                if (sub.type != ev.type) continue;
                const ecs::Entity se = ecs::Entity::from_id(sub.emitter.id);
                if (!w.alive(se)) continue;
                const auto* smain = w.get_read<ParticleEmitter>(se);
                if (smain == nullptr) continue;
                const std::uint32_t seed = hash32(hash32(it.entity.index, ev.id), static_cast<std::uint32_t>(k) ^ (static_cast<std::uint32_t>(updates_) << 8));
                if (random01(seed, channel::kSub) >= sub.probability) continue;
                std::uint32_t count = 0;
                if (ev.type == ParticleSubEmitterType::Birth && ev.dt > 0) {
                    const float rate = evaluate(smain->emission_rate, 0, 0.5f) * ev.dt;
                    count = static_cast<std::uint32_t>(rate + random01(seed, channel::kSub + 1));
                } else {
                    count = burst_count(*smain, seed);
                }
                if (count == 0) continue;
                EmitValues values;
                values.has_origin = true;
                values.origin = ev.position;
                if ((sub.inherit & inherit::kColor) != 0) values.tint = ev.color;
                if ((sub.inherit & inherit::kSize) != 0) values.size_scale = ev.size;
                if ((sub.inherit & inherit::kRotation) != 0) values.rotation_add = ev.rotation;
                if ((sub.inherit & inherit::kLifetime) != 0) values.lifetime_scale = ev.lifetime;
                auto* sst = w.get<ParticleState>(se);
                auto* sdata = w.get<ParticleData>(se);
                if (sst == nullptr || sdata == nullptr) continue;
                const Modules sm = Modules::of(w, se);
                Frame f = frame_of(se, 0);
                f.budget = budget_.max_particles > alive ? budget_.max_particles - alive : 0;
                const std::uint32_t n = vfx::emit(sm, *sst, *sdata, f, count, &values);
                alive += n;
                stats_.emitted += n;
            }
        }
        it.events.clear();
    }
    alive_ = alive;
    // finished systems stop drawing (their stop action is the count's, stop.cpp); the poses for the next frame
    std::unordered_set<std::uint64_t>& seen = impl_->seen;
    seen.clear();
    for (Item& it : items) {
        seen.insert(it.entity.id());
        impl_->previous[it.entity.id()] = it.frame.emitter;
        if (!it.simulate || !w.alive(it.entity)) continue;
        stats_.simulated += 1;
        stats_.emitted += it.result.emitted;
        stats_.died += it.result.died;
        stats_.collided += it.result.collided;
        stats_.noise_points += it.result.noise_points;
        stats_.noise_scrolls += it.result.noise_scrolls;
        ParticleState& st = *it.st;
        const ParticleEmitter& main = *it.m.main;
        if (it.result.finished && st.playing && !main.loop && !it.sub) {
            st.playing = false;
            st.finished = true;
            st.delay = -1;
        }
        stats_.particles += static_cast<std::uint32_t>(it.data->particles.size());
        if (it.td != nullptr) stats_.trail_points += static_cast<std::uint32_t>(it.td->points.size());
    }
    // the per-emitter maps forget emitters that are gone
    std::vector<std::uint64_t>& stale = impl_->stale;
    auto sweep = [&](auto& map) {
        stale.clear();
        for (const auto& [id, value] : map) if (!seen.contains(id)) stale.push_back(id);
        for (const std::uint64_t id : stale) map.erase(id);
    };
    sweep(impl_->previous);
    sweep(impl_->owed);
    sweep(impl_->rings);
    sweep(impl_->gpu_shift);
    // trail renderers
    for (ecs::ChunkView& v : impl_->trails->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            TrailRenderer& tr = v.get<TrailRenderer>()[r];
            const scene::Mat4 m = world_matrix(w, e);
            update_trail_renderer(tr, {m.m[12], m.m[13], m.m[14]}, dt_real * time_scale);
            ++stats_.trails;
            stats_.trail_points += static_cast<std::uint32_t>(tr.points.size());
        }
    if (!deferred_) stop_after_frame(*this, dt_real * time_scale);
    stats_.simulate_ns = platform::monotonic_ns() - start;
    stats_.simulate_cpu_ns = platform::thread_cpu_ns() - cpu_start - waited_cpu_ns + step_cpu_ns.load(std::memory_order_relaxed);
    core::counter("particles", "vfx", stats_.particles);
    core::counter("gpu-particles", "vfx", stats_.gpu_particles);
    core::counter("emitters", "vfx", stats_.emitters);
    core::counter("emitters-simulated", "vfx", stats_.simulated);
    core::counter("trail-points", "vfx", stats_.trail_points);
    core::counter("simulate-ns", "vfx", stats_.simulate_ns);
    core::counter("noise-points", "vfx", static_cast<std::int64_t>(stats_.noise_points));
    core::counter("noise-scrolls", "vfx", static_cast<std::int64_t>(stats_.noise_scrolls));
}

System* system_of(const ecs::World& world) noexcept {
    Registry& all = registry();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.systems.find(world.id());
    return it == all.systems.end() ? nullptr : it->second;
}

System& system_for(ecs::World& world) {
    Registry& all = registry();
    const std::lock_guard<std::mutex> making(all.creation);
    if (System* s = system_of(world)) return *s;
    auto made = std::make_unique<System>(world);
    System& ref = *made;
    std::unique_ptr<System> displaced;  // destroyed after the lock: ~System takes it
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        displaced = std::exchange(all.owned[world.id()], std::move(made));
    }
    return ref;
}

void release_system(const ecs::World& world) {
    std::unique_ptr<System> gone;
    {
        Registry& all = registry();
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.owned.find(world.id());
        if (it == all.owned.end()) return;
        gone = std::move(it->second);
        all.owned.erase(it);
    }
}

void release_presentation(ecs::World& world) {
    if (System* s = system_of(world)) despawn_effects(*s);
    release_system(world);
    for (const ecs::TypeId t : {ecs::type_id<ParticleState>(), ecs::type_id<ParticleData>(), ecs::type_id<ParticleTrailData>(), ecs::type_id<ParticleStop>(),
                                ecs::type_id<ParticleGraphState>(), ecs::type_id<TrailStop>()}) {
        std::vector<ecs::Entity> with;
        ecs::Query q(world, ecs::QueryDesc{{t}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const ecs::Entity> here = v.entities().first(v.count);
            with.insert(with.end(), here.begin(), here.end());
        }
        for (const ecs::Entity e : with) (void)world.remove(e, t);
    }
}

std::size_t system_count() noexcept {
    Registry& all = registry();
    const std::lock_guard<std::mutex> lock(all.mutex);
    return all.systems.size();
}

JAGE_SYSTEM("vfx-simulate", "vfx") {
    s.group(schema::SystemGroup::Presentation).order(std::numeric_limits<std::int32_t>::max() - 16);
    s.reads<ParticleEmitter>().reads<scene::LocalToWorld>().writes<ParticleState>().writes<ParticleData>().writes<ParticleTrailData>().writes<TrailRenderer>();
    s.doc("plays the systems without a stop count, simulates, budgets and culls particle systems and trails once per frame, after the game's presentation systems; writes presentation state alone and changes no structure (the CPU path on the job system, the GPU path's emission)");
}

namespace {
struct Attached {
    sim::Simulation* sim = nullptr;
    std::unique_ptr<System> system;
};

// the world's system_for system when it has one (its references stay valid), else a new one
std::unique_ptr<System> take_or_make(ecs::World& world) {
    Registry& all = registry();
    const std::lock_guard<std::mutex> making(all.creation);
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.owned.find(world.id());
        if (it != all.owned.end()) {
            std::unique_ptr<System> taken = std::move(it->second);
            all.owned.erase(it);
            return taken;
        }
    }
    return std::make_unique<System>(world);
}
}  // namespace

std::shared_ptr<void> attach(sim::Simulation& sim) {
    auto state = std::make_shared<Attached>();
    state->sim = &sim;
    sim::System s = sim::declared("vfx-simulate");
    s.main = [](ecs::World&, const sim::Tick& tick, void* user) {
        auto* a = static_cast<Attached*>(user);
        a->system->update(static_cast<float>(tick.dt), static_cast<float>(a->sim->time_scale()));
    };
    s.user = state.get();
    std::string error;
    if (sim.add(std::move(s), &error) == sim::kNoSystem) return nullptr;
    state->system = take_or_make(sim.world());
    if (!attach_stop(sim, *state->system, &error)) return nullptr;
    return state;
}

namespace {
void budget_state(const renderer::QualityRequest& q, const renderer::QualityResolution& r, renderer::QualityState& s) {
    s.state = std::string(budget_row(r.tier, q.family));
    s.source = renderer::QualitySource::Subsystem;
    s.reason = "the budget row of the family (mobile, web, server) or else of tier " + r.tier;
    const auto has_vfx = [](const core::json::Value* v) { return v != nullptr && v->type() == core::json::Type::Object && v->find("vfx") != nullptr; };
    if (has_vfx(q.project_settings)) { s.source = renderer::QualitySource::Project; s.reason += "; project.json vfx keys over it"; }
    if (has_vfx(q.profile_settings)) { s.source = renderer::QualitySource::Profile; s.reason += "; the profile's vfx keys over it"; }
}
}  // namespace

JAGE_RENDER_FEATURE_KEY(.key = "vfx.budget", .subsystem = "vfx", .binding = "vfx::budget_for_tier(quality tier, family), then the project's and the profile's vfx keys",
                        .states = "server|mobile|web|low|desktop", .off = "mobile", .sw = renderer::SwitchKind::Budget, .apply = renderer::ApplyClass::Frame,
                        .cost = renderer::CostClass::PerInstance, .status = renderer::OffStatus::Coherent, .off_image = "over the budget fewer particles spawn",
                        .evidence = "vfx.budget the_profile_budget_and_the_lod_scale_the_emission", .cost_note = "manual 31 \"Measured cost\"", .state = &budget_state);

}  // namespace jage::vfx

// a destroyed world takes the system system_for made for it: the registry never holds a system whose world is gone
static const jage::schema::Registration jage_vfx_world_hook{[] { jage::ecs::on_world_destroy([](jage::ecs::World& w) { jage::vfx::release_system(w); }); }};
