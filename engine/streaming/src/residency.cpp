#include "jage/streaming/residency.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/baked_image.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/proxy_package.hpp"

using StreamingSource = jage::streaming::StreamingSource;
using SourceTarget = jage::streaming::SourceTarget;
JAGE_ENUM(SourceTarget, {"Loaded", 0}, {"Activated", 1});
using SourceGround = jage::streaming::SourceGround;
JAGE_ENUM(SourceGround, {"Body", 0}, {"Always", 1}, {"Never", 2});
JAGE_COMPONENT_IMPL(StreamingSource, 1) {
    b.engine_owned();
    b.doc("a position the streamed world is resident around: a player body, the guest spawn, a warm border entity, a camera (manual 41)");
    JAGE_FIELD(activate_radius).min(0).doc("cells (Chebyshev) around the source's cell whose chunks are activated; a chunk goes beyond this plus the profile's margin and its linger");
    JAGE_FIELD(load_radius).min(0).doc("cells whose chunks are loaded and kept ready; unloaded beyond this plus the margin");
    JAGE_FIELD(priority).doc("higher first in the queue, then the nearer chunk, then the lower chunk index");
    JAGE_FIELD(target).doc("Activated streams the chunks into the world, Loaded only keeps them ready");
    JAGE_FIELD(linger_s).min(0).doc("s an activated chunk stays after it left the activate ring and its margin");
    JAGE_FIELD(ground).doc("when a client holds its simulation because the chunk under the source is late: Body with a character or a dynamic rigid body on the entity or a parent, Always, Never");
}

using ChunkStandIn = jage::streaming::ChunkStandIn;
JAGE_COMPONENT_IMPL(ChunkStandIn, 1) {
    b.doc("a far object that stands in for a chunk of the streamed world: it and its children draw only while the chunk's objects do not (manual 41, Stand-ins)");
    JAGE_FIELD(chunk).doc("the chunk's name, as its folder: the grid key (004_007) or a graph chunk's name");
}

namespace jage::streaming {

void link_streaming_components() noexcept {}

namespace {

std::atomic<BuildOpener> g_opener{nullptr};
std::atomic<Residency::ReadFault> g_read_fault{Residency::ReadFault::None};
std::atomic<bool (*)(std::uint32_t)> g_read_spared{nullptr};
bool read_faulted(Residency::ReadFault fault, std::uint32_t unit) {
    if (g_read_fault.load(std::memory_order_acquire) != fault) return false;
    const auto spared = g_read_spared.load(std::memory_order_relaxed);
    return spared == nullptr || !spared(unit);
}

constexpr std::uint8_t kWantNone = 0, kWantHeldLoad = 1, kWantLoad = 2, kWantHeldActive = 3, kWantActive = 4;

enum class Io : std::uint8_t { None, Issued, Decoding, Ready, Bad };
// a far-ring proxy package: not read, read in flight, its container checked on a job, handed to the asset side, unreadable
enum class ProxyIo : std::uint8_t { None, Issued, Decoding, Handed, Bad };

// A chunk's data off the frame thread: the read bytes, then what its decode job made of them.
struct Decoded {
    std::vector<std::uint8_t> bytes;
    std::shared_ptr<const void> kept;  // the bytes, moved here, once the world's rows outlive this
    ServerPackage view;
    ClientPackage client;
    std::vector<std::uint64_t> excluded;  // the promotion set when the client block was prepared
    std::vector<std::uint8_t> statics;  // a client package's static colliders, `view` over them
    [[nodiscard]] bool client_block() const noexcept { return !statics.empty() || client.terrain.head != nullptr; }
    physics::PreparedBlock block;
    std::string error;
    bool ok = false;
    jobs::Counter done;
};

struct ProxyData {
    std::vector<std::uint8_t> bytes;
    ProxyPackage view;
    std::string error;
    bool ok = false;
    jobs::Counter done;
};

struct Slot {
    ChunkState state = ChunkState::Unloaded;
    Io io = Io::None;
    std::uint8_t want = kWantNone;
    bool present = false, scheduled = false, lingering = false, deactivate_due = false, listed = false, failed_data = false, asked = false;
    std::int32_t priority = INT32_MIN, distance = INT32_MAX;
    std::int32_t queue_priority = 0, queue_distance = 0;  // the key at the request, kept until the activation or a cancel
    std::uint32_t linger_ticks = 0, generation = 0;
    std::uint64_t activate_at = 0, linger_until = 0, charge = 0, accounted = 0, stored = 0;
    std::unique_ptr<Decoded> data;
    std::vector<ecs::Entity> rows;
    std::vector<ecs::Entity> old_rows;    // a client chunk swapped while activated: its last package's rows, drawn until the new one activates
    bool swapped = false;
    bool again = false;                   // refreshed while its swap loads: it swaps once more after it
    bool late = false, plate = false;     // counted late since its request; its proxy since its deactivation was due
    LateStage late_stage = LateStage::Unread;
    std::int64_t due_ns = 0;              // when it was first due and not ready
    bool left = false;                    // with `swapped`: rows and block are of another stream of this world, which ended
    bool ground = false;                  // its static block is in the world ahead of its rows; only while `scheduled` and not `swapped`
    std::vector<std::uint64_t> promoted;  // static records that became entities, ascending
    // the far ring: the proxy level the sources give it (0 none, 1 held, 2 wanted), its package's state and data
    std::uint8_t pwant = 0;
    bool ppresent = false, ploaded = false, plisted = false;
    ProxyIo pio = ProxyIo::None;
    std::uint32_t pgeneration = 0;
    std::int32_t pdistance = INT32_MAX;
    std::uint64_t pstored = 0, pheld = 0;
    std::unique_ptr<ProxyData> proxy;
};

struct Seen {
    std::uint32_t entity = 0;
    Place place;
    StreamingSource source;
    double x0 = 0, x1 = 0, z0 = 0, z1 = 0;  // the cell's bounds: a position inside them needs no floor
    bool open = false;                      // a grid cell no graph chunk lies over: the bounds alone decide
};

// One chunk a source wants: kept per source and rebuilt only when that source changed.
struct Want {
    std::uint32_t chunk = 0;
    std::int32_t own = 0;  // the distance from the source's cell to the chunk's own cell
    std::uint8_t level = 0;
    std::uint8_t proxy = 0;  // the far ring's level: 2 within the proxy radius, 1 within its margin
};

struct Request {
    std::uint32_t chunk = 0, generation = 0;
    bool proxy = false;
    std::uint64_t charge = 0;
    std::uint64_t stored = 0;  // the package's length the index names
};

// The decode of a read package: checked, its block restored (built again without the promoted records), its saved shapes dropped.
bool decode_chunk(Decoded& d, std::uint32_t c, const std::vector<std::uint64_t>& promoted, const schema::Vec3d* frame_ecef);
bool decode_client_chunk(Decoded& d, std::uint32_t c, const schema::Vec3d* frame_ecef);

struct ReadDone {
    std::uint32_t chunk = 0, generation = 0;
    bool proxy = false;
    std::uint64_t charge = 0;
    bool ok = false;
    std::vector<std::uint8_t> bytes;
    std::string error;
};


// The block without the promoted records, its terrain shared with `terrain` when the package carries it only as saved shapes.
bool block_without(const ServerPackage& v, std::uint32_t chunk, std::span<const std::uint64_t> promoted, const physics::PreparedBlock& terrain, physics::PreparedBlock& out, std::string& error,
                   const schema::Vec3d* frame_ecef) {
    std::vector<physics::StaticRecord> records;
    physics::StaticBlockDesc desc;
    static_block_desc(v, chunk, records, desc);
    if (frame_ecef != nullptr) {
        desc.frame_ecef = *frame_ecef;
        desc.has_frame = true;
    }
    std::erase_if(records, [&](const physics::StaticRecord& r) { return std::binary_search(promoted.begin(), promoted.end(), r.stable_id); });
    desc.records = records;
    if (desc.terrain.samples != 0 && desc.terrain.heights.empty()) return physics::prepare_static_block_keeping_terrain(desc, terrain, out, error);
    return physics::prepare_static_block(desc, out, error);
}

// A rotation matrix's quaternion (Shepperd): r[col][row] are the unit axes.
schema::Quat axes_quat(const double r[3][3]) {
    const double m00 = r[0][0], m11 = r[1][1], m22 = r[2][2];
    const double trace = m00 + m11 + m22;
    double x = 0, y = 0, z = 0, w = 1;
    if (trace > 0) {
        const double k = std::sqrt(trace + 1) * 2;
        w = 0.25 * k; x = (r[1][2] - r[2][1]) / k; y = (r[2][0] - r[0][2]) / k; z = (r[0][1] - r[1][0]) / k;
    } else if (m00 > m11 && m00 > m22) {
        const double k = std::sqrt(1 + m00 - m11 - m22) * 2;
        w = (r[1][2] - r[2][1]) / k; x = 0.25 * k; y = (r[1][0] + r[0][1]) / k; z = (r[2][0] + r[0][2]) / k;
    } else if (m11 > m22) {
        const double k = std::sqrt(1 + m11 - m00 - m22) * 2;
        w = (r[2][0] - r[0][2]) / k; x = (r[1][0] + r[0][1]) / k; y = 0.25 * k; z = (r[2][1] + r[1][2]) / k;
    } else {
        const double k = std::sqrt(1 + m22 - m00 - m11) * 2;
        w = (r[0][1] - r[1][0]) / k; x = (r[2][0] + r[0][2]) / k; y = (r[2][1] + r[1][2]) / k; z = 0.25 * k;
    }
    return schema::Quat{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z), static_cast<float>(w)};
}

// A static record as an entity: its world matrix as Transform (and AffineTransform when mirrored or sheared), collider, stable id, owned by the chunk.
ecs::Entity promoted_entity(ecs::World& w, const ServerPackage& package, const StaticRecord& r, std::uint32_t chunk) {
    const core::Vec3d at = record_world_position(package, r);
    double m[12] = {};
    for (int i = 0; i < 9; ++i) m[i] = static_cast<double>(r.matrix[i]);
    m[9] = at.x; m[10] = at.y; m[11] = at.z;
    const bool needs_affine = scene::affine_linear_det(m) < 0.0 || scene::affine_linear_shear(m) > 1e-5;
    const ecs::Entity e = needs_affine ? w.create<ecs::StableId, scene::Transform, scene::AffineTransform, physics::Collider, scene::SceneOwner>()
                                       : w.create<ecs::StableId, scene::Transform, physics::Collider, scene::SceneOwner>();
    w.get<ecs::StableId>(e)->value = r.stable;
    w.get<scene::SceneOwner>(e)->scene = scene::chunk_owner(chunk);
    if (needs_affine) {
        scene::AffineTransform& a = *w.get<scene::AffineTransform>(e);
        std::memcpy(a.matrix, m, sizeof a.matrix);
        *w.get<scene::Transform>(e) = scene::nearest_trs(m);
    } else {
        double axes[3][3];
        double scale[3];
        for (int c = 0; c < 3; ++c) {
            const double ax = m[c * 3], ay = m[c * 3 + 1], az = m[c * 3 + 2];
            scale[c] = std::sqrt(ax * ax + ay * ay + az * az);
            const double inv = scale[c] > 0 ? 1 / scale[c] : 0;
            axes[c][0] = ax * inv;
            axes[c][1] = ay * inv;
            axes[c][2] = az * inv;
        }
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = schema::Vec3{static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(at.z)};
        t.rotation = axes_quat(axes);
        t.scale = schema::Vec3{static_cast<float>(scale[0]), static_cast<float>(scale[1]), static_cast<float>(scale[2])};
    }
    physics::Collider& c = *w.get<physics::Collider>(e);
    c.shape = static_cast<physics::ShapeKind>(r.shape);
    c.size = schema::Vec3{r.size[0], r.size[1], r.size[2]};
    c.center = schema::Vec3{r.center[0], r.center[1], r.center[2]};
    c.rotation = schema::Quat{r.rotation[0], r.rotation[1], r.rotation[2], r.rotation[3]};
    c.mesh.id = r.mesh;
    c.material.id = r.material_id();
    // a host without the material's document steps the values the bake wrote
    if (c.material.id != 0 && !physics::material_bound(c.material.id)) {
        physics::MaterialValues v;
        v.friction = r.friction;
        v.restitution = r.restitution;
        physics::bind_material(c.material.id, v);
    }
    c.layer = r.layer;
    c.collides_with = r.collides_with;
    scene::place_authored(w, e, &at);
    return e;
}

// every library's listener, filled at static initialisation and read on frame threads afterwards
struct Listeners {
    std::mutex mutex;
    std::vector<ChunkListener> list;
    std::unordered_map<std::uint64_t, Residency*> worlds;
    std::atomic<std::uint64_t> generation{1};  // bumped under the mutex whenever `worlds` changes
};
Listeners& listeners() {
    static Listeners* l = new Listeners;
    return *l;
}
std::vector<ChunkListener> listener_list() {
    Listeners& l = listeners();
    const std::lock_guard<std::mutex> lock(l.mutex);
    return l.list;
}

}  // namespace

void add_chunk_listener(ChunkListener listener) noexcept {
    Listeners& l = listeners();
    const std::lock_guard<std::mutex> lock(l.mutex);
    l.list.push_back(listener);
}

struct Residency::Impl {
    Residency* self = nullptr;
    void notify_activated(std::uint32_t c, std::uint64_t tick) {
        for (const ChunkListener& l : listener_list()) if (l.activated != nullptr) l.activated(*self, *world, c, tick);
    }
    void notify_deactivating(std::uint32_t c, std::uint64_t tick) {
        for (const ChunkListener& l : listener_list()) if (l.deactivating != nullptr) l.deactivating(*self, *world, c, tick);
    }
    ecs::World* world = nullptr;
    const WorldIndex* index = nullptr;
    PackageReader reader;
    ResidencyProfile profile;
    std::vector<Slot> slots;
    std::uint64_t world_id = 0;
    scene::GridFrame grid_frame;
    schema::Vec3d block_frame{};
    bool block_frame_set = false;
    std::vector<StaticPromotion> promotions;
    std::vector<Seen> seen;
    std::vector<std::vector<Want>> wants;  // by source, as in seen
    std::vector<std::uint8_t> stale;       // by source: its wants to rebuild
    std::vector<std::uint32_t> busy, picks, linger;
    std::vector<std::uint32_t> kept;       // keep_units, ascending
    std::vector<Reach> reached;
    WalkScratch walk_scratch;
    std::vector<std::uint8_t> want, pwant;
    std::vector<std::int32_t> priority, distance, pdistance;
    std::vector<LayerState> layer_own, layer_effective;  // per world layer: as set, and capped by its parents
    std::vector<std::uint8_t> layer_cap;                 // per world layer: the highest wanted level its state lets a unit hold
    std::vector<std::uint8_t> unit_layer;                // per unit: its world layer
    std::vector<std::uint32_t> always;                   // the units of always-loaded chunks
    bool keep_sources = false;                           // the sources stay as last seen
    bool leaving = false;                                // between leave's first and last slice
    std::vector<std::uint32_t> leave_list;               // activated chunks still in the world being left
    bool capped = false;                                 // a layer is below Activated
    std::vector<std::uint32_t> proxy_busy;  // units whose proxy package is wanted and not handed over yet
    std::vector<std::uint8_t> proxy_chunk;  // per chunk: a unit of it has a proxy package
    std::vector<std::unique_ptr<ProxyData>> retired_proxies;
    bool proxies_on = false;
    bool computed = false;
    std::unique_ptr<ecs::Query> sources;
    std::vector<std::unique_ptr<Decoded>> retired;
    std::uint32_t pending_activations = 0, in_flight = 0, deactivating = kNoChunk;
    std::uint64_t in_flight_bytes = 0;
    ResidencyCounters counters;
    core::Sha256Stream hash;
    bool keep_log = false;
    std::vector<TransitionRecord> log;
    std::vector<LateRecord> late_log;
    Health health = Health::Ok;
    ChunkHooks hooks;
    ChunkAssets assets;
    std::uint32_t assets_pending = 0;
    bool reads_paused = false;
    std::atomic<bool> io_ended{false};

    [[nodiscard]] bool pends() const noexcept { return profile.late == LatePolicy::Pend; }

    [[nodiscard]] const schema::Vec3d* block_frame_ptr() const noexcept { return block_frame_set ? &block_frame : nullptr; }

    // the I/O thread and its mailboxes
    platform::ThreadHandle thread;
    std::mutex mutex;
    std::condition_variable wake_io, wake_done;
    std::deque<Request> requests;
    std::vector<ReadDone> done;
    std::atomic<std::uint32_t> done_count{0};
    std::atomic<std::int64_t> read_delay_ns{0};
    [[nodiscard]] bool stopping() { const std::lock_guard lock(mutex); return stop; }
    bool stop = false;

    ~Impl() {
        if (thread.joinable) {
            { const std::lock_guard lock(mutex); stop = true; }
            wake_io.notify_all();
            platform::join_thread(thread);
        }
        for (Slot& s : slots) {
            if (s.data && s.io == Io::Decoding) jobs::wait(s.data->done);
            if (s.proxy && s.pio == ProxyIo::Decoding) jobs::wait(s.proxy->done);
        }
        for (auto& d : retired) jobs::wait(d->done);
        for (auto& d : retired_proxies) jobs::wait(d->done);
    }

    static void io_main(void* arg) {
        Impl& self = *static_cast<Impl*>(arg);
        platform::set_current_thread_name("jage-stream-io");
        struct Ended {
            std::atomic<bool>& flag;
            ~Ended() { flag.store(true, std::memory_order_release); }
        } const ended{self.io_ended};
        for (;;) {
            Request r;
            {
                std::unique_lock lock(self.mutex);
                self.wake_io.wait(lock, [&] { return self.stop || !self.requests.empty(); });
                if (self.stop) return;
                r = self.requests.front();
                self.requests.pop_front();
            }
            ReadDone d;
            d.chunk = r.chunk;
            d.generation = r.generation;
            d.proxy = r.proxy;
            d.charge = r.charge;
            {
                JAGE_PROFILE_ZONE("stream.io", "streaming");
                if (const std::int64_t delay = self.read_delay_ns.load(std::memory_order_relaxed); delay > 0) platform::sleep_ns(delay);
                while (read_faulted(Residency::ReadFault::Held, d.chunk) && !self.stopping()) platform::sleep_ns(1'000'000);
                if (read_faulted(Residency::ReadFault::Failed, d.chunk)) d.error = "a test refuses the read";
                else d.ok = (r.proxy ? self.reader.read_proxy : self.reader.read)(self.reader.context, d.chunk, d.bytes, d.error);
            }
            // the budget counts the index's lengths: where they are the read's, bytes of another length are refused
            if (d.ok && self.reader.exact_lengths && d.bytes.size() != r.stored) {
                d.ok = false;
                d.error = "the package holds " + std::to_string(d.bytes.size()) + " bytes, the index names " + std::to_string(r.stored);
                d.bytes = {};
            }
            {
                const std::lock_guard lock(self.mutex);
                self.done.push_back(std::move(d));
                self.done_count.fetch_add(1, std::memory_order_release);
            }
            self.wake_done.notify_all();
        }
    }

    void record(std::uint64_t tick, std::uint32_t chunk, Transition t) {
        std::uint8_t rec[13];
        std::memcpy(rec, &tick, 8);
        std::memcpy(rec + 8, &chunk, 4);
        rec[12] = static_cast<std::uint8_t>(t);
        hash.update(std::span<const std::uint8_t>(rec, sizeof rec));
        ++counters.transitions;
        if (keep_log) log.push_back(TransitionRecord{tick, chunk, t});
    }

    void list(std::uint32_t c) {
        if (slots[c].listed) return;
        slots[c].listed = true;
        busy.push_back(c);
    }

    [[nodiscard]] bool key_less(std::uint32_t a, std::uint32_t b) const {
        const Slot& x = slots[a];
        const Slot& y = slots[b];
        const std::int32_t xp = x.scheduled ? x.queue_priority : x.priority, yp = y.scheduled ? y.queue_priority : y.priority;
        const std::int32_t xd = x.scheduled ? x.queue_distance : x.distance, yd = y.scheduled ? y.queue_distance : y.distance;
        if (xp != yp) return xp > yp;
        if (xd != yd) return xd < yd;
        return a < b;
    }

    void account(Slot& s, std::uint64_t bytes) {
        counters.resident_bytes = counters.resident_bytes - s.accounted + bytes;
        s.accounted = bytes;
        counters.resident_peak = std::max(counters.resident_peak, counters.resident_bytes);
    }

    void charge(Slot& s, bool on) {
        if (on) counters.charged += s.charge; else counters.charged -= s.charge;
        counters.charged_peak = std::max(counters.charged_peak, counters.charged);
    }

    void schedule(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        s.scheduled = true;
        s.late = false;
        s.queue_priority = s.priority;
        s.queue_distance = s.distance;
        s.activate_at = tick + profile.lead_ticks;
        ++pending_activations;
        list(c);
        ++counters.requests;
        record(tick, c, Transition::Request);
    }

    // The block that went in ahead of the rows goes back into the chunk's data.
    void take_ground(std::uint32_t c) {
        Slot& s = slots[c];
        if (std::exchange(s.ground, false) && !physics::take_static_block(*world, c, s.data->block)) s.data->block = physics::PreparedBlock{};
    }

    void unschedule(std::uint32_t c, std::uint64_t tick, bool cancelled) {
        Slot& s = slots[c];
        if (!s.scheduled) return;
        take_ground(c);
        s.scheduled = false;
        --pending_activations;
        if (cancelled) record(tick, c, Transition::Cancel);
    }

    // The state's answer to the chunk's wanted level: the only place a level turns into a transition.
    void apply(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        switch (s.state) {
        case ChunkState::Unloaded:
            if (s.want < kWantLoad) return;
            s.state = ChunkState::Loading;
            s.io = Io::None;
            charge(s, true);
            ++counters.loading;
            ++counters.loads;
            record(tick, c, Transition::Load);
            list(c);
            if (s.want == kWantActive) schedule(c, tick);
            return;
        case ChunkState::Loading:
        case ChunkState::Loaded:
            // rows that stand already stay in the margin, as an activated chunk's do: this stream's replace them there too
            if ((s.want == kWantActive || (s.swapped && s.want == kWantHeldActive)) && !s.scheduled) schedule(c, tick);
            if (s.want < kWantHeldActive) {
                unschedule(c, tick, true);
                if (!pends()) drop_old(c, true);
                else if (s.swapped) list(c);  // the walk drops them once the proxy can draw
            }
            if (s.want == kWantNone) list(c);
            return;
        case ChunkState::Activated:
            if (s.want >= kWantHeldActive) {
                if (s.lingering || s.deactivate_due) record(tick, c, Transition::Hold);
                s.lingering = s.deactivate_due = false;
            } else if (!s.lingering && !s.deactivate_due) {
                s.lingering = true;
                s.linger_until = tick + s.linger_ticks;
                record(tick, c, Transition::Linger);
                list(c);
            }
            return;
        case ChunkState::Deactivating:
            if (s.want == kWantActive && !s.scheduled) schedule(c, tick);
            if (s.want < kWantHeldActive) unschedule(c, tick, true);
            return;
        case ChunkState::Failed:
            if (s.want == kWantNone) list(c);
            return;
        }
    }

    // Every chunk's wanted level from the sources' cells, the budget applied, then each changed level answered.
    void recompute(std::uint64_t tick) {
        JAGE_PROFILE_ZONE("stream.wanted", "streaming");
        ++counters.recomputes;
        computed = true;
        const std::uint32_t n = static_cast<std::uint32_t>(slots.size());
        want.assign(n, kWantNone);
        priority.assign(n, INT32_MIN);
        distance.assign(n, INT32_MAX);
        linger.assign(n, 0);
        const std::uint32_t unit_layers = index->unit_layers(), chunks = index->chunk_count();
        const std::int32_t far = proxies_on ? std::max(0, profile.proxy_radius) : 0;
        if (proxies_on) {
            pwant.assign(n, 0);
            pdistance.assign(n, INT32_MAX);
        }
        for (const std::uint32_t c : always) { want[c] = std::min(kWantActive, layer_cap[unit_layer[c]]); priority[c] = INT32_MAX; distance[c] = 0; }
        wants.resize(seen.size());
        stale.resize(seen.size(), 1);
        for (std::size_t i = 0; i < seen.size(); ++i) {
            const Seen& src = seen[i];
            const StreamingSource& so = src.source;
            const bool activates = so.target == SourceTarget::Activated;
            const std::int32_t a = std::max(0, so.activate_radius), l = std::max(0, so.load_radius);
            if (stale[i] != 0) {
                stale[i] = 0;
                wants[i].clear();
                const std::int32_t reach = std::max({activates ? a + profile.margin : 0, l + profile.margin, far > 0 ? far + profile.margin : 0});
                index->walk(src.place, reach, walk_scratch, reached);
                for (const Reach& r : reached) {
                    const bool present = unit_layers != 1 || slots[r.chunk].present;
                    if (!present && proxy_chunk[r.chunk] == 0) continue;
                    const std::int32_t d = r.hops;
                    const std::uint8_t level = !present ? kWantNone
                                             : activates && d <= a ? kWantActive
                                             : activates && d <= a + profile.margin ? kWantHeldActive
                                             : d <= l ? kWantLoad
                                             : d <= l + profile.margin ? kWantHeldLoad : kWantNone;
                    // the far ring counts the hops to the chunk's own place: its proxies lie in its own four 256 m cells
                    const std::uint8_t proxy = proxy_chunk[r.chunk] == 0 || far == 0 ? 0 : r.own <= far ? 2 : r.own <= far + profile.margin ? 1 : 0;
                    if (level == kWantNone && proxy == 0) continue;
                    // the queue orders by the hops to the chunk's own place, so the chunk under a source comes first
                    wants[i].push_back(Want{r.chunk, r.own, level, proxy});
                }
            }
            const auto ticks = core::saturate_cast<std::uint32_t>(std::ceil(static_cast<double>(std::max(0.0f, so.linger_s)) * profile.tick_hz));
            if (unit_layers == 1 && !capped) {
                for (const Want& w : wants[i]) {
                    if (w.proxy != 0) {
                        pwant[w.chunk] = std::max(pwant[w.chunk], w.proxy);
                        pdistance[w.chunk] = std::min(pdistance[w.chunk], w.own);
                    }
                    if (w.level == kWantNone) continue;
                    want[w.chunk] = std::max(want[w.chunk], w.level);
                    priority[w.chunk] = std::max(priority[w.chunk], so.priority);
                    distance[w.chunk] = std::min(distance[w.chunk], w.own);
                    if (w.level >= kWantHeldActive) linger[w.chunk] = std::max(linger[w.chunk], ticks);
                }
                continue;
            }
            for (const Want& w : wants[i]) {
                // each layer of the chunk, its level capped by its layer's state; an Unloaded layer draws no proxies either
                for (std::uint32_t ul = 0, u = w.chunk; ul < unit_layers; ++ul, u += chunks) {
                    if (w.proxy != 0 && slots[u].ppresent && layer_cap[unit_layer[u]] != kWantNone) {
                        pwant[u] = std::max(pwant[u], w.proxy);
                        pdistance[u] = std::min(pdistance[u], w.own);
                    }
                    if (w.level == kWantNone || !slots[u].present) continue;
                    const std::uint8_t level = std::min(w.level, layer_cap[unit_layer[u]]);
                    want[u] = std::max(want[u], level);
                    priority[u] = std::max(priority[u], so.priority);
                    distance[u] = std::min(distance[u], w.own);
                    if (level >= kWantHeldActive) linger[u] = std::max(linger[u], ticks);
                }
            }
        }
        for (const std::uint32_t c : kept) {
            if (c >= n || !slots[c].present) continue;
            want[c] = std::max(want[c], std::min(kWantActive, layer_cap[unit_layer[c]]));
            priority[c] = std::max(priority[c], 0);
        }
        // over the budget the loaded ring shrinks, farthest first; a chunk an activating source holds is never refused
        std::uint64_t total = 0;
        picks.clear();
        for (std::uint32_t c = 0; c < n; ++c) {
            const Slot& s = slots[c];
            const bool fixed = want[c] >= kWantHeldActive || s.state == ChunkState::Activated || s.state == ChunkState::Deactivating;
            if (fixed) total += s.charge;
            else if (want[c] != kWantNone) { total += s.charge; picks.push_back(c); }
        }
        if (total > profile.memory_budget) {
            std::sort(picks.begin(), picks.end(), [&](std::uint32_t x, std::uint32_t y) {
                if (priority[x] != priority[y]) return priority[x] < priority[y];
                if (distance[x] != distance[y]) return distance[x] > distance[y];
                return x > y;
            });
            for (const std::uint32_t c : picks) {
                if (total <= profile.memory_budget) break;
                total -= slots[c].charge;
                want[c] = kWantNone;
            }
        }
        for (std::uint32_t c = 0; c < n; ++c) {
            Slot& s = slots[c];
            s.priority = priority[c];
            s.distance = distance[c];
            if (s.scheduled && want[c] == kWantActive && (s.priority > s.queue_priority || (s.priority == s.queue_priority && s.distance < s.queue_distance))) {
                // a better key is a new request: its read moves up now, its activation no earlier than the lead from here
                s.queue_priority = s.priority;
                s.queue_distance = s.distance;
                s.activate_at = std::max(s.activate_at, tick + profile.lead_ticks);
                ++counters.requests;
                record(tick, c, Transition::Request);
            }
            if (want[c] >= kWantHeldActive) s.linger_ticks = linger[c];
            // a layer turned below Activated takes its units down without linger
            if (capped && layer_cap[unit_layer[c]] < kWantHeldActive) {
                s.linger_ticks = 0;
                if (s.lingering) s.linger_until = std::min(s.linger_until, tick);
            }
            if (s.want == want[c]) continue;
            s.want = want[c];
            apply(c, tick);
        }
        if (!proxies_on) return;
        for (std::uint32_t c = 0; c < n; ++c) {
            Slot& s = slots[c];
            s.pdistance = pdistance[c];
            if (s.pwant == pwant[c]) continue;
            s.pwant = pwant[c];
            apply_proxy(c, tick);
        }
    }

    // The far ring's answer to a chunk's proxy level: load within the radius, unload beyond it and its margin.
    void apply_proxy(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        if (!s.ploaded && s.pwant == 2) {
            s.ploaded = true;
            s.pio = ProxyIo::None;
            ++counters.proxy_loads;
            ++counters.proxies_wanted;
            record(tick, c, Transition::ProxyLoad);
            if (!s.plisted) { s.plisted = true; proxy_busy.push_back(c); }
        } else if (s.ploaded && s.pwant == 0) {
            unload_proxy(c, tick);
        }
    }

    void hold_proxy_bytes(Slot& s, std::uint64_t bytes) {
        counters.proxy_held_bytes = counters.proxy_held_bytes - s.pheld + bytes;
        s.pheld = bytes;
        counters.proxy_held_peak = std::max(counters.proxy_held_peak, counters.proxy_held_bytes);
    }

    void free_proxy(Slot& s) {
        if (s.proxy && s.pio == ProxyIo::Decoding && !s.proxy->done.done()) retired_proxies.push_back(std::move(s.proxy));
        s.proxy.reset();
        hold_proxy_bytes(s, 0);
    }

    void unload_proxy(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        if (s.pio == ProxyIo::Handed) {
            --counters.proxies_handed;
            if (assets.drop_proxies != nullptr) assets.drop_proxies(assets.context, c);
        }
        free_proxy(s);
        ++s.pgeneration;
        s.pio = ProxyIo::None;
        s.ploaded = false;
        --counters.proxies_wanted;
        ++counters.proxy_unloads;
        record(tick, c, Transition::ProxyUnload);
    }

    void issue_proxy(std::uint32_t c, bool urgent) {
        Slot& s = slots[c];
        s.pio = ProxyIo::Issued;
        ++in_flight;
        in_flight_bytes += s.pstored;
        {
            const std::lock_guard lock(mutex);
            const Request r{c, s.pgeneration, true, s.pstored, s.pstored};
            if (urgent) requests.push_front(r); else requests.push_back(r);
        }
        wake_io.notify_one();
    }

    void finish_proxy(std::uint32_t c) {
        Slot& s = slots[c];
        if (s.pio != ProxyIo::Decoding || !s.proxy->done.done()) return;
        if (!s.proxy->ok) {
            s.pio = ProxyIo::Bad;
            ++counters.proxy_failures;
            hold_proxy_bytes(s, 0);
            return;
        }
        s.pio = ProxyIo::Handed;
        ++counters.proxies_handed;
        if (assets.proxies != nullptr) assets.proxies(assets.context, c, s.proxy->bytes, s.proxy->view);
        s.proxy.reset();
        hold_proxy_bytes(s, 0);
    }

    // The proxy of a chunk about to leave the picture, bound now when it is late: block-if-late, so no frame shows neither.
    void ensure_proxy(std::uint32_t c) {
        Slot& s = slots[c];
        if (!s.ploaded || s.pio == ProxyIo::Bad || pends()) return;
        const core::LoadWait held("a streamed chunk's proxy");
        bool late = false;
        if (s.pio != ProxyIo::Handed) {
            late = true;
            if (s.pio == ProxyIo::None) issue_proxy(c, true);
            else if (s.pio == ProxyIo::Issued) hurry(c, true);
            while (s.pio == ProxyIo::Issued) {
                {
                    std::unique_lock lock(mutex);
                    wake_done.wait(lock, [&] { return !done.empty(); });
                }
                drain_done();
            }
            if (s.pio == ProxyIo::Decoding) {
                jobs::wait(s.proxy->done);
                finish_proxy(c);
            }
        }
        if (s.pio == ProxyIo::Handed && assets.proxies_ready != nullptr && !assets.proxies_ready(assets.context, c)) {
            late = true;
            if (assets.hurry_proxies != nullptr) assets.hurry_proxies(assets.context, c);
        }
        if (late) ++counters.proxy_late;
    }

    // Whether the proxy of a chunk about to leave the picture can draw; one that cannot is asked for first and nothing waits.
    bool proxy_can_draw(std::uint32_t c) {
        Slot& s = slots[c];
        if (!s.ploaded || s.pio == ProxyIo::Bad) return true;
        finish_proxy(c);
        if (s.pio == ProxyIo::Bad) return true;
        const bool ready = s.pio == ProxyIo::Handed && (assets.proxies_ready == nullptr || assets.proxies_ready(assets.context, c));
        if (!ready && !s.plate) {
            s.plate = true;
            ++counters.proxy_late;
            if (s.pio == ProxyIo::None && !reads_paused) issue_proxy(c, true);
            else if (s.pio == ProxyIo::Issued) hurry(c, true);
        }
        if (ready) s.plate = false;
        return ready;
    }

    // Proxy decodes handed over, then proxy reads with the room the chunk reads left, nearest first.
    void proxy_step() {
        for (const std::uint32_t c : proxy_busy) finish_proxy(c);
        picks.clear();
        const std::size_t room = !reads_paused && in_flight < profile.reads_in_flight ? profile.reads_in_flight - in_flight : 0;
        if (room != 0)
            for (const std::uint32_t c : proxy_busy) if (slots[c].ploaded && slots[c].pio == ProxyIo::None) picks.push_back(c);
        const std::size_t first = std::min(room, picks.size());
        std::partial_sort(picks.begin(), picks.begin() + static_cast<std::ptrdiff_t>(first), picks.end(), [&](std::uint32_t a, std::uint32_t b) {
            return slots[a].pdistance != slots[b].pdistance ? slots[a].pdistance < slots[b].pdistance : a < b;
        });
        picks.resize(first);
        for (const std::uint32_t c : picks) {
            if (in_flight != 0 && in_flight_bytes + slots[c].pstored > profile.read_bytes_in_flight) break;
            issue_proxy(c, false);
        }
        std::erase_if(proxy_busy, [&](std::uint32_t c) {
            Slot& s = slots[c];
            const bool steady = !s.ploaded || s.pio == ProxyIo::Handed || s.pio == ProxyIo::Bad;
            if (steady) s.plisted = false;
            return steady;
        });
    }

    // Whether a WorldPosition names a place of the world's: not in a Local one, nor in a Geodetic one without an origin.
    [[nodiscard]] bool stands_by_doubles() const { return scene::find_scene_origin(*world) != nullptr || scene::world_space(*world) == scene::WorldSpace::Flat; }

    // The sources' cells against the last update's: the whole idle cost.
    bool sources_changed() {
        JAGE_PROFILE_ZONE("stream.sources", "streaming");
        const GridLookup& g = index->grid();
        grid_frame.update(*world);
        const bool by_doubles = stands_by_doubles();
        std::size_t i = 0;
        bool changed = false;
        for (ecs::ChunkView& v : sources->chunks()) {
            const auto src = v.get_read<StreamingSource>();
            const auto ltw = v.get_read<scene::LocalToWorld>();
            const auto wp = v.get_read<scene::WorldPosition>();
            const bool has_wp = by_doubles && wp.data() != nullptr && v.get_read<ecs::Parent>().data() == nullptr;  // a WorldPosition places a root alone
            const auto ents = v.entities();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r)) continue;
                const auto [px, py, pz] = has_wp ? grid_frame.from_world(wp[r].ecef) : grid_frame.from_local(ltw[r].position());
                const StreamingSource& o = src[r];
                const bool same_source = i < seen.size() && seen[i].entity == ents[r].index && seen[i].source.activate_radius == o.activate_radius &&
                                         seen[i].source.load_radius == o.load_radius && seen[i].source.priority == o.priority && seen[i].source.target == o.target &&
                                         seen[i].source.linger_s == o.linger_s;
                if (same_source && seen[i].open && px >= seen[i].x0 && px < seen[i].x1 && pz >= seen[i].z0 && pz < seen[i].z1) { ++i; continue; }
                Seen n{ents[r].index, index->place_of(px, py, pz), o};
                n.x0 = g.origin_x + static_cast<double>(n.place.x) * g.cell;
                n.x1 = g.origin_x + static_cast<double>(n.place.x + 1) * g.cell;
                n.z0 = g.origin_z + static_cast<double>(n.place.z) * g.cell;
                n.z1 = g.origin_z + static_cast<double>(n.place.z + 1) * g.cell;
                n.open = n.place.chunk == kNoChunk ? index->graph_outside().empty() : !index->is_graph(n.place.chunk) && index->overlay(n.place.chunk).empty();
                if (i < seen.size()) {
                    const bool same = same_source && seen[i].place.chunk == n.place.chunk && seen[i].place.x == n.place.x && seen[i].place.z == n.place.z;
                    seen[i] = n;
                    if (same) { ++i; continue; }
                } else {
                    seen.push_back(n);
                }
                if (i < stale.size()) stale[i] = 1;
                changed = true;
                ++i;
            }
        }
        if (i != seen.size()) {
            seen.resize(i);
            changed = true;
        }
        if (stale.size() > seen.size()) {
            stale.resize(seen.size());
            wants.resize(seen.size());
        }
        return changed;
    }

    void submit_decode(std::uint32_t c) {
        Slot& s = slots[c];
        s.io = Io::Decoding;
        Decoded* d = s.data.get();
        jobs::JobDesc job;
        job.name = "stream.decode";
        job.subsystem = "streaming";
        job.signal = &d->done;
        job.background = client();
        const std::optional<schema::Vec3d> frame = block_frame_set ? std::optional(block_frame) : std::nullopt;
        if (client()) {
            d->excluded = s.promoted;
            job.fn = [d, c, frame] { d->ok = decode_client_chunk(*d, c, frame ? &*frame : nullptr); };
            jobs::run(std::move(job));
            return;
        }
        job.fn = [d, c, promoted = s.promoted, frame] { d->ok = decode_chunk(*d, c, promoted, frame ? &*frame : nullptr); };
        jobs::run(std::move(job));
    }

    void drain_done() {
        if (done_count.load(std::memory_order_acquire) == 0) return;
        std::vector<ReadDone> arrived;
        {
            const std::lock_guard lock(mutex);
            arrived.swap(done);
            done_count.store(0, std::memory_order_relaxed);
        }
        for (ReadDone& r : arrived) {
            Slot& s = slots[r.chunk];
            --in_flight;
            in_flight_bytes -= r.charge;
            if (r.proxy) {
                if (r.generation != s.pgeneration || s.pio != ProxyIo::Issued) continue;
                ++counters.proxy_reads;
                counters.proxy_read_bytes += r.bytes.size();
                s.proxy = std::make_unique<ProxyData>();
                if (!r.ok) {
                    s.pio = ProxyIo::Bad;
                    s.proxy->error = r.error;
                    ++counters.proxy_failures;
                    continue;
                }
                s.proxy->bytes = std::move(r.bytes);
                hold_proxy_bytes(s, s.proxy->bytes.size());
                s.pio = ProxyIo::Decoding;
                ProxyData* d = s.proxy.get();
                jobs::JobDesc job;
                job.name = "stream.proxy";
                job.subsystem = "streaming";
                job.signal = &d->done;
                job.background = true;
                job.fn = [d] { d->ok = decode_proxy_package(d->bytes, d->view, d->error); };
                jobs::run(std::move(job));
                continue;
            }
            if (r.generation != s.generation || s.io != Io::Issued) continue;
            ++counters.reads;
            counters.read_bytes += r.bytes.size();
            if (!r.ok) {
                if (read_again(r.chunk)) continue;
                s.io = Io::Bad;
                s.failed_data = true;
                health = Health::Degraded;
                s.data = std::make_unique<Decoded>();
                s.data->error = r.error;
                continue;
            }
            s.data = std::make_unique<Decoded>();
            s.data->bytes = std::move(r.bytes);
            account(s, s.data->bytes.size());
            submit_decode(r.chunk);
        }
    }

    // A swap whose package is bad while a newer one waits: that one is read instead, the old rows stay.
    bool read_again(std::uint32_t c) {
        Slot& s = slots[c];
        if (!s.again || !s.swapped || (s.state != ChunkState::Loading && s.state != ChunkState::Loaded)) return false;
        s.again = false;
        drop_assets(c);
        if (s.state == ChunkState::Loaded) { --counters.loaded; ++counters.loading; s.state = ChunkState::Loading; }
        free_data(s);
        ++s.generation;
        s.io = Io::None;
        list(c);
        return true;
    }

    // A decode job that finished: the chunk is Loaded, or its data is bad.
    void finish_decode(std::uint32_t c) {
        Slot& s = slots[c];
        if (s.io != Io::Decoding || !s.data->done.done()) return;
        if (!s.data->ok) {
            if (read_again(c)) return;
            s.io = Io::Bad;
            s.failed_data = true;
            health = Health::Degraded;
            account(s, 0);
            return;
        }
        s.io = Io::Ready;
        account(s, s.data->bytes.capacity() + s.data->statics.capacity() + s.data->block.shape_bytes());
        if (client() && !s.asked) {
            s.asked = true;
            ++assets_pending;
            if (assets.terrain != nullptr && s.data->client.terrain.head != nullptr) assets.terrain(assets.context, c, s.data->client.terrain);
            if (assets.vegetation != nullptr && s.data->client.vegetation.head != nullptr) assets.vegetation(assets.context, c, s.data->client.vegetation);
            if (assets.want_members && !s.data->client.members.empty()) assets.want_members(assets.context, c, s.data->client.assets, s.data->client.members);
            else if (assets.want != nullptr) assets.want(assets.context, c, s.data->client.assets);
            if (s.late && assets.prefer != nullptr) assets.prefer(assets.context, c);
        }
        promote(c);
    }

    bool filter_client_block(std::uint32_t c, std::string& error) {
        Slot& s = slots[c];
        if (!s.data->client_block() || s.data->excluded == s.promoted) return true;
        bool restored = false;
        if (!prepare_client_block(s.data->client, s.data->view, c, s.data->block, restored, error, s.promoted, block_frame_ptr())) return false;
        s.data->excluded = s.promoted;
        return true;
    }

    [[nodiscard]] bool client() const noexcept { return profile.target == PackageTarget::Client; }

    // A package's rows, each root where the world's origin of now has its authored place.
    [[nodiscard]] bool commit_rows(Slot& s, std::string& error) {
        if (!(client() ? commit_client_package(*world, s.data->client, s.rows, error) : commit_server_package(*world, s.data->view, s.rows, error))) return false;
        if (scene::find_scene_origin(*world) != nullptr)
            for (const ecs::Entity e : s.rows) {
                scene::place_authored(*world, e);
                // a joint to the world names its place there itself
                if (physics::Joint* j = world->get<physics::Joint>(e); j != nullptr && j->body_b.id == 0)
                    (void)scene::from_authored(*world, {static_cast<double>(j->anchor_b.x), static_cast<double>(j->anchor_b.y), static_cast<double>(j->anchor_b.z)}, j->anchor_b, j->rotation_b);
            }
        return true;
    }

    // Loading becomes Loaded with its bytes decoded and, on the client, every asset of the chunk bound
    void promote(std::uint32_t c) {
        Slot& s = slots[c];
        if (s.state != ChunkState::Loading || s.io != Io::Ready) return;
        if (client() && assets.ready != nullptr && !assets.ready(assets.context, c)) return;
        if (client()) --assets_pending;
        s.state = ChunkState::Loaded;
        --counters.loading;
        ++counters.loaded;
    }

    void drop_assets(std::uint32_t c, bool renew = false) {
        Slot& s = slots[c];
        if (!s.asked) return;
        s.asked = false;
        if (s.state == ChunkState::Loading && s.io == Io::Ready) --assets_pending;
        if (renew && assets.renew != nullptr) assets.renew(assets.context, c);
        else if (assets.release != nullptr) assets.release(assets.context, c);
    }

    [[nodiscard]] std::uint32_t twin(std::uint32_t c) const noexcept { return c + static_cast<std::uint32_t>(slots.size()); }

    // A swapped client chunk's old rows, block and asset references go; without new rows its proxy draws from this frame.
    void drop_old(std::uint32_t c, bool to_proxy) {
        Slot& s = slots[c];
        if (!s.swapped) return;
        if (to_proxy && !s.left) ensure_proxy(c);
        counters.destroyed += scene::destroy_owned(*world, scene::chunk_owner(c), s.old_rows, s.old_rows.size());
        s.old_rows.clear();
        const std::uint32_t gone[1] = {c};
        (void)physics::remove_static_blocks(*world, gone);
        if (assets.release != nullptr) assets.release(assets.context, twin(c));
        if (to_proxy && assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, c, false);
        s.swapped = s.left = false;
    }

    // The world's fixed block ids: reserved now, or by a stream that was here before (`before`), whose blocks a client takes over.
    [[nodiscard]] static bool reserve_blocks(ecs::World& w, const WorldIndex& index, const ResidencyProfile& p, bool& before, std::string& error) {
        before = physics::static_blocks_reserved(w, index.unit_count(), p.layer_groups);
        if (!before) return physics::reserve_static_blocks(w, index.unit_count(), p.layer_groups, error);
        if (p.target == PackageTarget::Client) return true;
        for (std::uint32_t c = 0; c < index.unit_count(); ++c)
            if (physics::static_block_resident(w, c)) { error = "the static blocks of this world belong to another residency"; return false; }
        return true;
    }

    // What an ended stream left in this world stays, rows and colliders, until the chunk of this one replaces it, as a changed package's does.
    void take_over() {
        if (!client()) return;
        ecs::Query rows(*world, ecs::QueryDesc{.all = {ecs::type_id<scene::SceneOwner>()}, .include_disabled = true});
        for (ecs::ChunkView& v : rows.chunks()) {
            const auto owners = v.get_read<scene::SceneOwner>();
            const auto ids = v.entities();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                const std::uint32_t c = owners[r].scene ^ scene::kChunkOwnerBase;
                if (c < slots.size()) slots[c].old_rows.push_back(ids[r]);
            }
        }
        for (std::uint32_t c = 0; c < slots.size(); ++c) {
            Slot& s = slots[c];
            if (s.old_rows.empty() && !physics::static_block_resident(*world, c)) continue;
            if (s.state == ChunkState::Failed) { s.old_rows.clear(); continue; }
            s.swapped = s.left = true;
            if (s.state == ChunkState::Unloaded) {
                s.state = ChunkState::Loading;
                s.io = Io::None;
                charge(s, true);
                ++counters.loading;
                ++counters.loads;
                record(0, c, Transition::Load);
            }
            list(c);
        }
    }

    // A changed client package under an activated chunk: the rows stay drawn while the new package loads and binds, and go the tick it activates.
    void swap_client(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        if (s.asked && s.data && assets.want != nullptr) assets.want(assets.context, twin(c), s.data->client.assets);
        drop_assets(c, true);
        s.old_rows = std::move(s.rows);
        s.rows.clear();
        s.swapped = true;
        s.state = ChunkState::Loading;
        --counters.activated;
        ++counters.loading;
        s.lingering = s.deactivate_due = false;
        keep_rows(s, s.old_rows);
        free_data(s);
        ++s.generation;
        s.io = Io::None;
        list(c);
        record(tick, c, Transition::Swap);
        if (s.want >= kWantHeldActive && !s.scheduled) schedule(c, tick);
        apply(c, tick);
    }

    // A changed proxy package: the set handed over goes and the new package is read while the far ring wants it.
    void reload_proxy(std::uint32_t c, const PackageEntry* now) {
        Slot& s = slots[c];
        s.ppresent = now != nullptr && now->present();
        s.pstored = s.ppresent ? now->stored : 0;
        if (s.pio == ProxyIo::Handed) {
            --counters.proxies_handed;
            if (assets.drop_proxies != nullptr) assets.drop_proxies(assets.context, c);
        }
        free_proxy(s);
        ++s.pgeneration;
        s.pio = ProxyIo::None;
        if (s.ploaded && !s.plisted) {
            s.plisted = true;
            proxy_busy.push_back(c);
        }
    }

    void issue(std::uint32_t c, bool urgent) {
        Slot& s = slots[c];
        s.io = Io::Issued;
        ++in_flight;
        in_flight_bytes += s.charge;
        {
            const std::lock_guard lock(mutex);
            const Request r{c, s.generation, false, s.charge, s.stored};
            if (urgent) requests.push_front(r); else requests.push_back(r);
        }
        wake_io.notify_one();
    }

    // The I/O thread takes a late chunk's read (or its proxy package's) next.
    void hurry(std::uint32_t c, bool proxy) {
        const std::lock_guard lock(mutex);
        const std::uint32_t generation = proxy ? slots[c].pgeneration : slots[c].generation;
        const auto it = std::find_if(requests.begin(), requests.end(), [&](const Request& r) { return r.chunk == c && r.proxy == proxy && r.generation == generation; });
        if (it == requests.end() || it == requests.begin()) return;
        const auto r = *it;
        requests.erase(it);
        requests.push_front(r);
    }

    // Block on slow streaming: the tick waits for this chunk's read and decode.
    void wait_ready(std::uint32_t c) {
        JAGE_PROFILE_ZONE("stream.wait", "streaming");
        const core::LoadWait held("a streamed chunk's read and decode");
        Slot& s = slots[c];
        if (s.io == Io::None) issue(c, true);
        else if (s.io == Io::Issued) hurry(c, false);
        while (s.io == Io::Issued) {
            {
                std::unique_lock lock(mutex);
                wake_done.wait(lock, [&] { return !done.empty(); });
            }
            drain_done();
        }
        if (s.io == Io::Decoding) {
            jobs::wait(s.data->done);
            finish_decode(c);
        }
    }

    // The rows of an activated chunk stay in the world without this slot: their chunks map its bytes and keep them.
    void keep_rows(Slot& s, std::span<const ecs::Entity> rows) {
        if (!s.data || rows.empty() || s.data->kept != nullptr) return;
        s.data->kept = std::make_shared<const std::vector<std::uint8_t>>(std::move(s.data->bytes));
        ecs::keep_baked_image(*world, rows, s.data->kept);
    }

    void free_data(Slot& s) {
        if (s.data && s.io == Io::Decoding && !s.data->done.done()) retired.push_back(std::move(s.data));
        s.data.reset();
        account(s, 0);
    }

    void unload(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        drop_old(c, true);
        drop_assets(c);
        if (s.state == ChunkState::Loading) --counters.loading;
        if (s.state == ChunkState::Loaded) --counters.loaded;
        if (s.state == ChunkState::Failed) --counters.failed;
        if (s.state != ChunkState::Failed) charge(s, false);
        unschedule(c, tick, false);
        free_data(s);
        ++s.generation;
        s.io = Io::None;
        s.failed_data = false;
        s.state = ChunkState::Unloaded;
        ++counters.unloads;
        record(tick, c, Transition::Unload);
    }

    void fail(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        if (read_again(c)) return;
        if (s.left) {  // the world keeps what the ended stream gave it
            s.old_rows.clear();
            s.swapped = s.left = false;
        }
        drop_old(c, true);
        drop_assets(c);
        if (assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, c, false);  // its rows are gone or never came
        if (s.state == ChunkState::Loading) --counters.loading;
        if (s.state == ChunkState::Loaded) --counters.loaded;
        unschedule(c, tick, false);
        charge(s, false);
        if (s.data) {
            s.data->bytes = {};
            s.data->block = physics::PreparedBlock{};
        }
        account(s, 0);
        // a chunk that fails while its linger ran out is no longer one to deactivate
        s.lingering = s.deactivate_due = false;
        s.state = ChunkState::Failed;
        ++counters.failed;
        ++counters.failures;
        health = Health::Degraded;
        record(tick, c, Transition::Fail);
        apply(c, tick);
    }

    // Whether a due chunk can be committed now, without a wait: decoded and bound, or known to fail.
    bool can_commit(std::uint32_t c) {
        Slot& s = slots[c];
        finish_decode(c);
        if (s.io == Io::Bad) return true;
        if (s.io != Io::Ready) return false;
        promote(c);
        return s.state == ChunkState::Loaded;
    }

    // A due chunk that stays pending: counted once, and what it lacks goes first.
    void pend(std::uint32_t c) {
        Slot& s = slots[c];
        if (s.late) return;
        s.late = true;
        s.due_ns = platform::monotonic_ns();
        s.late_stage = s.io == Io::None ? LateStage::Unread : s.io == Io::Issued ? LateStage::Reading : LateStage::Decoding;
        ++counters.late;
        if (s.io == Io::None && !reads_paused) issue(c, true);
        else if (s.io == Io::Issued) hurry(c, false);
        else if (s.asked && assets.prefer != nullptr) assets.prefer(assets.context, c);
    }

    void activate(std::uint32_t c, std::uint64_t tick) {
        JAGE_PROFILE_ZONE("stream.commit", "streaming");
        Slot& s = slots[c];
        drain_done();
        finish_decode(c);
        if (pends()) {
            if (s.late && late_log.size() < 4096) late_log.push_back(LateRecord{tick, c, s.late_stage, platform::monotonic_ns() - s.due_ns});
            s.late = false;
        }
        if (s.io == Io::None || s.io == Io::Issued || s.io == Io::Decoding) {
            ++counters.late;
            const LateStage stage = s.io == Io::None ? LateStage::Unread : s.io == Io::Issued ? LateStage::Reading : LateStage::Decoding;
            const std::int64_t began = platform::monotonic_ns();
            wait_ready(c);
            if (late_log.size() < 4096) late_log.push_back(LateRecord{tick, c, stage, platform::monotonic_ns() - began});
        }
        if (s.io != Io::Ready) { fail(c, tick); return; }
        std::string error;
        if (client()) {
            if (s.state == ChunkState::Loading) {
                // block-if-late on the client: the chunk's assets bound now, so no row enters the world unbound
                if (late_log.empty() || late_log.back().tick != tick || late_log.back().chunk != c) {
                    ++counters.late;
                    if (late_log.size() < 4096) late_log.push_back(LateRecord{tick, c, LateStage::Decoding, 0});
                }
                const std::int64_t began = platform::monotonic_ns();
                if (assets.hurry != nullptr) assets.hurry(assets.context, c);
                if (!late_log.empty() && late_log.back().chunk == c && late_log.back().tick == tick) late_log.back().waited_ns += platform::monotonic_ns() - began;
                promote(c);
                if (s.state == ChunkState::Loading) { s.data->error = "its assets did not bind"; fail(c, tick); return; }
            }
            drop_old(c, false);
            if (!filter_client_block(c, error)) { s.data->error = error; fail(c, tick); return; }
            if (!commit_rows(s, error)) { s.data->error = error; fail(c, tick); return; }
            if (s.data->block.ready() && !physics::commit_static_blocks(*world, std::span<physics::PreparedBlock>(&s.data->block, 1), error)) {
                (void)scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
                s.data->error = error;
                fail(c, tick);
                return;
            }
            s.ground = false;  // the chunk's from here on
            unschedule(c, tick, false);
            s.state = ChunkState::Activated;
            --counters.loaded;
            ++counters.activated;
            ++counters.activations;
            record(tick, c, Transition::Activate);
            if (assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, c, true);
            if (std::exchange(s.again, false)) swap_client(c, tick);
            else apply(c, tick);
            return;
        }
        if (!commit_rows(s, error)) { s.data->error = error; fail(c, tick); return; }
        if (!physics::commit_static_blocks(*world, std::span<physics::PreparedBlock>(&s.data->block, 1), error)) {
            (void)scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
            s.data->error = error;
            fail(c, tick);
            return;
        }
        unschedule(c, tick, false);
        s.state = ChunkState::Activated;
        --counters.loaded;
        ++counters.activated;
        ++counters.activations;
        record(tick, c, Transition::Activate);
        if (hooks.activated != nullptr) hooks.activated(hooks.context, *world, c, tick);
        notify_activated(c, tick);
        apply(c, tick);
    }

    void deactivate_step(std::uint64_t tick) {
        JAGE_PROFILE_ZONE("stream.deactivate", "streaming");
        if (deactivating == kNoChunk) {
            std::uint32_t next = kNoChunk;
            for (const std::uint32_t c : busy) {
                const Slot& s = slots[c];
                if (!s.deactivate_due || s.state != ChunkState::Activated) continue;
                if (pends() && !proxy_can_draw(c)) continue;  // its rows draw until its proxy can
                if (next == kNoChunk || s.linger_until < slots[next].linger_until || (s.linger_until == slots[next].linger_until && c < next)) next = c;
            }
            if (next == kNoChunk) return;
            begin_deactivate(next, tick, true);
        }
        end_deactivate(tick);
    }

    // `drawn`: the world is the picture's, so the rows go dark in this tick and the proxy, bound now if late, draws from the same frame.
    void begin_deactivate(std::uint32_t next, std::uint64_t tick, bool drawn) {
        Slot& s = slots[next];
        s.deactivate_due = false;
        if (hooks.deactivating != nullptr) hooks.deactivating(hooks.context, *world, next, tick);
        notify_deactivating(next, tick);
        if (client()) {
            if (drawn) {
                ensure_proxy(next);
                for (const ecs::Entity e : s.rows) world->set_enabled(e, false);
            }
            if (assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, next, false);
        }
        s.state = ChunkState::Deactivating;
        if (!physics::take_static_block(*world, next, s.data->block)) s.data->block = physics::PreparedBlock{};
        account(s, s.data->bytes.capacity() + s.data->statics.capacity() + s.data->block.shape_bytes());
        deactivating = next;
        --counters.activated;
        ++counters.deactivations;
        record(tick, next, Transition::Deactivate);
    }

    // A tick's share of the deactivating chunk's rows; after the last one it is Loaded.
    void end_deactivate(std::uint64_t tick) {
        Slot& s = slots[deactivating];
        counters.destroyed += scene::destroy_owned(*world, scene::chunk_owner(deactivating), s.rows, profile.destroys_per_tick);
        if (!s.rows.empty()) return;
        const std::uint32_t c = deactivating;
        deactivating = kNoChunk;
        s.rows.shrink_to_fit();
        s.state = ChunkState::Loaded;
        ++counters.loaded;
        // a chunk without static content had no block to hand back: it is prepared again from its bytes (a client chunk without statics and terrain needs none)
        s.io = s.data->block.ready() || (client() && !s.data->client_block()) ? Io::Ready : Io::Decoding;
        if (s.io == Io::Decoding) {
            submit_redecode(c);
            list(c);
        }
        record(tick, c, Transition::Deactivated);
        apply(c, tick);
    }

    // No world wants anything: what is queued is taken back, what is read stays until the next world's sources say what goes.
    void want_nothing(std::uint64_t tick) {
        for (std::uint32_t c = 0; c < slots.size(); ++c) {
            Slot& s = slots[c];
            unschedule(c, tick, true);
            s.lingering = s.deactivate_due = s.late = false;
            s.want = kWantNone;
            if (s.state != ChunkState::Unloaded) list(c);
        }
    }

    bool leave(std::uint64_t tick, std::int64_t slice_ns) {
        if (world == nullptr) return true;
        const std::int64_t began = platform::monotonic_ns();
        if (!leaving) {
            leaving = true;
            leave_list.clear();
            for (std::uint32_t c = 0; c < slots.size(); ++c) {
                if (slots[c].swapped) drop_old(c, false);
                if (slots[c].state == ChunkState::Activated) leave_list.push_back(c);
            }
            want_nothing(tick);
        }
        for (;;) {
            if (deactivating == kNoChunk) {
                if (leave_list.empty()) break;
                begin_deactivate(leave_list.back(), tick, false);
                leave_list.pop_back();
            }
            end_deactivate(tick);
            if (platform::monotonic_ns() - began >= slice_ns) return false;
        }
        for (const ChunkListener& l : listener_list()) if (l.ended != nullptr) l.ended(*self, *world);
        forget_world();
        return true;
    }

    // The world is gone or going, its rows and blocks with it. A block is made again from its bytes, on a job; one whose saved shapes were
    // dropped after its first decode is not, so its chunk is read again when the next world wants it.
    void drop_world(std::uint64_t tick) {
        if (world == nullptr) return;
        for (std::uint32_t c = 0; c < slots.size(); ++c) {
            Slot& s = slots[c];
            if (s.swapped) {
                s.old_rows.clear();
                s.swapped = s.left = false;
                if (assets.release != nullptr) assets.release(assets.context, twin(c));
            }
            if (std::exchange(s.ground, false)) { unload(c, tick); continue; }
            if (s.state != ChunkState::Activated && s.state != ChunkState::Deactivating) continue;
            if (s.state == ChunkState::Activated) {
                --counters.activated;
                ++counters.deactivations;
                record(tick, c, Transition::Deactivate);
                if (client() && assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, c, false);
            }
            s.rows.clear();
            s.rows.shrink_to_fit();
            s.state = ChunkState::Loaded;
            ++counters.loaded;
            s.io = s.data->block.ready() || (client() && !s.data->client_block()) ? Io::Ready : Io::Decoding;
            record(tick, c, Transition::Deactivated);
            if (s.io != Io::Decoding) continue;
            if (!made_from_records(s.data->view)) {
                s.io = Io::Ready;
                unload(c, tick);
            } else {
                submit_redecode(c);
            }
        }
        deactivating = kNoChunk;
        want_nothing(tick);
        forget_world();
    }

    void forget_world() {
        delist();
        leaving = false;
        leave_list.clear();
        // another world's server has promotions of its own
        for (const StaticPromotion& p : promotions) slots[p.chunk].promoted.clear();
        promotions.clear();
        world = nullptr;
        sources.reset();
        look_again();
    }

    // Every source's place and walk is taken anew at the next update.
    void look_again() {
        places_changed();
        keep_sources = false;
    }
    void places_changed() {
        seen.clear();
        stale.clear();
        computed = false;
    }

    void enlist() {
        Listeners& registry = listeners();
        const std::lock_guard lock(registry.mutex);
        world_id = world->id();
        registry.worlds[world_id] = self;
        registry.generation.fetch_add(1, std::memory_order_acq_rel);
    }
    void delist() {
        if (world_id == 0) return;
        Listeners& registry = listeners();
        const std::lock_guard lock(registry.mutex);
        if (const auto it = registry.worlds.find(world_id); it != registry.worlds.end() && it->second == self) {
            registry.worlds.erase(it);
            registry.generation.fetch_add(1, std::memory_order_acq_rel);
        }
        world_id = 0;
    }

    // The authored frame the blocks of `w` are placed from; false when its origin names none.
    static bool frame_of(ecs::World& w, std::optional<schema::Vec3d>& out, std::string& error) {
        scene::OriginWatch origin(w);
        (void)origin.moved();
        if (!origin.has_origin()) return true;
        const core::Vec3d frame = origin.frame_origin();
        if (!scene::authored_frame(origin.space(), frame)) {
            error = "the world's SceneOrigin has no authored frame (WorldOrigin frame_ecef) to place its packages' blocks in (manual 18, \"The authored frame\")";
            core::emit(core::Severity::Error, "streaming", error);
            return false;
        }
        out = schema::Vec3d{frame.x, frame.y, frame.z};
        return true;
    }
    [[nodiscard]] bool same_frame(const schema::Vec3d& f) const noexcept { return block_frame_set && f.x == block_frame.x && f.y == block_frame.y && f.z == block_frame.z; }

    void watch_sources() {
        ecs::QueryDesc q;
        q.all = {ecs::type_id<StreamingSource>(), ecs::type_id<scene::LocalToWorld>()};
        sources = std::make_unique<ecs::Query>(*world, std::move(q));
    }

    void submit_redecode(std::uint32_t c) {
        Decoded* d = slots[c].data.get();
        jobs::JobDesc job;
        job.name = "stream.decode";
        job.subsystem = "streaming";
        job.signal = &d->done;
        job.background = client();
        const std::optional<schema::Vec3d> frame = block_frame_set ? std::optional(block_frame) : std::nullopt;
        if (client()) {
            d->excluded = slots[c].promoted;
            job.fn = [d, c, frame] {
                bool restored = false;
                d->ok = prepare_client_block(d->client, d->view, c, d->block, restored, d->error, d->excluded, frame ? &*frame : nullptr);
            };
            jobs::run(std::move(job));
            return;
        }
        job.fn = [d, c, promoted = slots[c].promoted, frame] {
            bool restored = false;
            d->ok = prepare_package_block(d->view, c, d->block, restored, d->error, frame ? &*frame : nullptr);
            if (d->ok && !promoted.empty()) {
                const physics::PreparedBlock full = std::move(d->block);
                d->ok = block_without(d->view, c, promoted, full, d->block, d->error, frame ? &*frame : nullptr);
            }
        };
        jobs::run(std::move(job));
    }

    // Every read handed to the I/O thread back: its reader may be replaced.
    void quiesce() {
        if (in_flight == 0) return;
        const core::LoadWait held("the streamed chunks' reads before a package swap");
        while (in_flight != 0) {
            {
                std::unique_lock lock(mutex);
                wake_done.wait(lock, [&] { return !done.empty(); });
            }
            drain_done();
        }
    }

    // A changed package under an activated chunk: its state out through the hook, the new package read, committed and back in, now.
    void swap_activated(std::uint32_t c, std::uint64_t tick) {
        Slot& s = slots[c];
        if (hooks.deactivating != nullptr) hooks.deactivating(hooks.context, *world, c, tick);
        notify_deactivating(c, tick);
        counters.destroyed += scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
        const std::uint32_t gone[1] = {c};
        (void)physics::remove_static_blocks(*world, gone);
        free_data(s);
        ++s.generation;
        auto d = std::make_unique<Decoded>();
        d->ok = reader.read(reader.context, c, d->bytes, d->error) && decode_chunk(*d, c, s.promoted, block_frame_ptr());
        s.data = std::move(d);
        std::string error;
        const bool ok = s.data->ok && commit_rows(s, error) &&
                        (physics::commit_static_blocks(*world, std::span<physics::PreparedBlock>(&s.data->block, 1), error) ||
                         (scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size()), false));
        record(tick, c, Transition::Swap);
        if (!ok) {
            if (s.data->error.empty()) s.data->error = error;
            s.io = Io::Bad;
            s.state = ChunkState::Loaded;
            --counters.activated;
            ++counters.loaded;
            fail(c, tick);
            return;
        }
        s.io = Io::Ready;
        account(s, s.data->bytes.capacity() + s.data->statics.capacity() + s.data->block.shape_bytes());
        if (hooks.activated != nullptr) hooks.activated(hooks.context, *world, c, tick);
        notify_activated(c, tick);
    }

    // The unit's package changed in its reader: an activated unit goes through its hooks and is read, decoded, bound and committed now.
    bool refresh(std::uint32_t c, std::uint64_t tick, std::string& error) {
        Slot& s = slots[c];
        if (!s.present) {
            // a unit with its first content: the sources' wanted sets are built again with it
            s.present = true;
            computed = false;
            std::fill(stale.begin(), stale.end(), std::uint8_t{1});
        }
        switch (s.state) {
        case ChunkState::Unloaded:
            return true;
        case ChunkState::Failed:
            --counters.failed;
            s.state = ChunkState::Unloaded;
            s.io = Io::None;
            s.failed_data = false;
            s.want = kWantNone;
            ++s.generation;
            computed = false;
            record(tick, c, Transition::Swap);
            return true;
        case ChunkState::Activated:
            if (client() && pends()) {
                swap_client(c, tick);
                if (s.scheduled) s.activate_at = tick;
                return true;
            }
            return refresh_activated(c, tick, error);
        case ChunkState::Deactivating:
            counters.destroyed += scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
            deactivating = kNoChunk;
            drop_assets(c);
            s.state = ChunkState::Loading;
            ++counters.loading;
            break;
        case ChunkState::Loading:
        case ChunkState::Loaded:
            if (pends() && s.swapped && s.io != Io::None && s.io != Io::Bad) { s.again = true; return true; }  // edits that never stop still show
            take_ground(c);
            drop_assets(c);
            if (s.state == ChunkState::Loaded) { --counters.loaded; ++counters.loading; }
            s.state = ChunkState::Loading;
            break;
        }
        free_data(s);
        ++s.generation;
        s.io = Io::None;
        list(c);
        record(tick, c, Transition::Swap);
        return true;
    }

    bool refresh_activated(std::uint32_t c, std::uint64_t tick, std::string& error) {
        Slot& s = slots[c];
        if (hooks.deactivating != nullptr) hooks.deactivating(hooks.context, *world, c, tick);
        notify_deactivating(c, tick);
        counters.destroyed += scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
        physics::PreparedBlock taken;
        (void)physics::take_static_block(*world, c, taken);
        drop_assets(c);
        free_data(s);
        ++s.generation;
        auto d = std::make_unique<Decoded>();
        if (client()) d->excluded = s.promoted;
        d->ok = reader.read(reader.context, c, d->bytes, d->error) &&
                (client() ? decode_client_chunk(*d, c, block_frame_ptr()) : decode_chunk(*d, c, s.promoted, block_frame_ptr()));
        s.data = std::move(d);
        bool ok = s.data->ok;
        if (ok && client()) {
            s.asked = true;
            if (assets.terrain != nullptr && s.data->client.terrain.head != nullptr) assets.terrain(assets.context, c, s.data->client.terrain);
            if (assets.vegetation != nullptr && s.data->client.vegetation.head != nullptr) assets.vegetation(assets.context, c, s.data->client.vegetation);
            if (assets.want_members && !s.data->client.members.empty()) assets.want_members(assets.context, c, s.data->client.assets, s.data->client.members);
            else if (assets.want != nullptr) assets.want(assets.context, c, s.data->client.assets);
            if (assets.hurry != nullptr) assets.hurry(assets.context, c);
            if (assets.ready != nullptr && !assets.ready(assets.context, c)) { s.data->error = "its assets did not bind"; ok = false; }
        }
        if (ok) ok = commit_rows(s, error);
        if (ok && s.data->block.ready() && !physics::commit_static_blocks(*world, std::span<physics::PreparedBlock>(&s.data->block, 1), error)) {
            (void)scene::destroy_owned(*world, scene::chunk_owner(c), s.rows, s.rows.size());
            ok = false;
        }
        record(tick, c, Transition::Swap);
        if (!ok) {
            if (error.empty()) error = s.data->error;
            if (s.data->error.empty()) s.data->error = error;
            s.io = Io::Bad;
            s.state = ChunkState::Loaded;
            --counters.activated;
            ++counters.loaded;
            fail(c, tick);
            return false;
        }
        s.io = Io::Ready;
        account(s, s.data->bytes.capacity() + s.data->statics.capacity() + s.data->block.shape_bytes());
        if (hooks.activated != nullptr) hooks.activated(hooks.context, *world, c, tick);
        notify_activated(c, tick);
        if (client() && assets.sources_drawn != nullptr) assets.sources_drawn(assets.context, c, true);
        return true;
    }

    void walk(std::uint64_t tick) {
        if (!retired.empty()) std::erase_if(retired, [](const std::unique_ptr<Decoded>& d) { return d->done.done(); });
        if (!retired_proxies.empty()) std::erase_if(retired_proxies, [](const std::unique_ptr<ProxyData>& d) { return d->done.done(); });
        if (busy.empty()) {
            if (!proxy_busy.empty()) proxy_step();
            return;
        }
        for (const std::uint32_t c : busy) {
            Slot& s = slots[c];
            finish_decode(c);
            if (assets_pending != 0) promote(c);
            if (s.state == ChunkState::Activated && s.lingering && tick >= s.linger_until) {
                s.lingering = false;
                s.deactivate_due = true;
            }
        }
        std::uint32_t let_go = 0;  // what an ended stream left where no source stands any more
        for (const std::uint32_t c : busy)
            if (slots[c].left && slots[c].want < kWantHeldActive && let_go++ < profile.unloads_per_tick) drop_old(c, true);
        if (pends())
            for (const std::uint32_t c : busy) {
                Slot& s = slots[c];
                if (s.swapped && !s.left && s.want < kWantHeldActive && proxy_can_draw(c)) drop_old(c, true);
            }
        deactivate_step(tick);
        // unloads in chunk order, the profile's count a tick
        picks.clear();
        for (const std::uint32_t c : busy) {
            const Slot& s = slots[c];
            if (s.swapped && pends()) continue;
            if (s.want == kWantNone && (s.state == ChunkState::Loading || s.state == ChunkState::Loaded || s.state == ChunkState::Failed)) picks.push_back(c);
        }
        std::sort(picks.begin(), picks.end());
        if (picks.size() > profile.unloads_per_tick) picks.resize(profile.unloads_per_tick);
        for (const std::uint32_t c : picks) unload(c, tick);
        // reads in queue order while the I/O thread has room
        picks.clear();
        const std::size_t room = !reads_paused && in_flight < profile.reads_in_flight ? profile.reads_in_flight - in_flight : 0;
        for (const std::uint32_t c : busy) {
            const Slot& s = slots[c];
            if (room != 0 && s.state == ChunkState::Loading && s.io == Io::None) picks.push_back(c);
        }
        const std::size_t first = std::min(room, picks.size());
        std::partial_sort(picks.begin(), picks.begin() + static_cast<std::ptrdiff_t>(first), picks.end(), [&](std::uint32_t a, std::uint32_t b) { return key_less(a, b); });
        picks.resize(first);
        for (const std::uint32_t c : picks) {
            if (in_flight >= profile.reads_in_flight || (in_flight != 0 && in_flight_bytes + slots[c].charge > profile.read_bytes_in_flight)) break;
            issue(c, false);
        }
        if (!proxy_busy.empty()) proxy_step();
        std::erase_if(busy, [&](std::uint32_t c) {
            Slot& s = slots[c];
            const bool steady = (s.state == ChunkState::Unloaded) || (s.state == ChunkState::Activated && !s.lingering && !s.deactivate_due) ||
                                (s.state == ChunkState::Loaded && s.io == Io::Ready && s.want != kWantNone && !s.scheduled) ||
                                (s.state == ChunkState::Failed && s.want != kWantNone);
            if (s.swapped && s.want < kWantHeldActive) return false;
            if (steady) s.listed = false;
            return steady;
        });
    }
};

namespace {
// The names of a package's rows enter this process's table here, off the frame thread that commits the rows.
template <typename Package> bool take_names(Package& package, std::string& error) {
    package.names_taken = ecs::read_baked_names(package.entities);
    if (!package.names_taken) error = "the names of the chunk's entities do not read";
    return package.names_taken;
}

bool decode_chunk(Decoded& d, std::uint32_t c, const std::vector<std::uint64_t>& promoted, const schema::Vec3d* frame_ecef) {
    if (!decode_server_package(d.bytes, d.view, d.error) || !take_names(d.view, d.error)) return false;
    bool restored = false;
    if (!prepare_package_block(d.view, c, d.block, restored, d.error, frame_ecef)) return false;
    if (!promoted.empty()) {
        const physics::PreparedBlock full = std::move(d.block);
        if (!block_without(d.view, c, promoted, full, d.block, d.error, frame_ecef)) return false;
    }
    drop_saved_shapes(d.bytes, d.view);
    return true;
}

// A client package: its rows' view, its static colliders moved out of the bytes and restored, its terrain built from section 6.
bool decode_client_chunk(Decoded& d, std::uint32_t c, const schema::Vec3d* frame_ecef) {
    if (!decode_client_package(d.bytes, d.client, d.error) || !take_names(d.client, d.error)) return false;
    const std::span<const std::uint8_t> statics = d.client.statics;
    if (!statics.empty()) {
        d.statics.assign(statics.begin(), statics.end());
        if (!decode_server_package(d.statics, d.view, d.error)) return false;
    }
    if (!d.client_block()) return true;
    bool restored = false;
    if (!prepare_client_block(d.client, d.view, c, d.block, restored, d.error, d.excluded, frame_ecef)) return false;
    if (statics.empty()) return true;
    drop_saved_shapes(d.statics, d.view);
    // the bytes stay as read: every other section's views point into them
    d.client.statics = {};
    return true;
}
}  // namespace

ResidencyProfile ResidencyProfile::server() noexcept { return ResidencyProfile{}; }

ResidencyProfile ResidencyProfile::client() noexcept {
    ResidencyProfile p;
    p.tick_hz = 60;
    p.reads_in_flight = 2;
    p.memory_budget = std::uint64_t{2} << 30;
    p.target = PackageTarget::Client;
    p.late = LatePolicy::Pend;
    p.proxy_radius = 4;
    return p;
}

std::string_view layer_state_name(LayerState state) noexcept {
    switch (state) {
    case LayerState::Unloaded: return "unloaded";
    case LayerState::Loaded: return "loaded";
    case LayerState::Activated: return "activated";
    }
    return "unknown";
}

std::string_view state_name(ChunkState state) noexcept {
    switch (state) {
    case ChunkState::Unloaded: return "unloaded";
    case ChunkState::Loading: return "loading";
    case ChunkState::Loaded: return "loaded";
    case ChunkState::Activated: return "activated";
    case ChunkState::Deactivating: return "deactivating";
    case ChunkState::Failed: return "failed";
    }
    return "unknown";
}

std::string_view transition_name(Transition t) noexcept {
    switch (t) {
    case Transition::Load: return "load";
    case Transition::Request: return "request";
    case Transition::Activate: return "activate";
    case Transition::Linger: return "linger";
    case Transition::Hold: return "hold";
    case Transition::Deactivate: return "deactivate";
    case Transition::Deactivated: return "deactivated";
    case Transition::Unload: return "unload";
    case Transition::Cancel: return "cancel";
    case Transition::Fail: return "fail";
    case Transition::Swap: return "swap";
    case Transition::ProxyLoad: return "proxy-load";
    case Transition::ProxyUnload: return "proxy-unload";
    }
    return "unknown";
}

Residency* residency_of(const ecs::World& world) noexcept {
    Listeners& registry = listeners();
    const std::lock_guard lock(registry.mutex);
    const auto it = registry.worlds.find(world.id());
    return it != registry.worlds.end() ? it->second : nullptr;
}

Residency* residency_of(const ecs::World& world, ResidencyLookup& cache) noexcept {
    Listeners& registry = listeners();
    const std::uint64_t generation = registry.generation.load(std::memory_order_acquire);
    if (cache.generation == generation && cache.world == world.id()) return cache.residency;
    cache.residency = residency_of(world);
    cache.generation = generation;
    cache.world = world.id();
    return cache.residency;
}

Residency::Residency() : impl_(std::make_unique<Impl>()) { impl_->self = this; }

Residency::~Residency() {
    if (impl_ == nullptr) return;
    close();
    std::optional<core::LoadWait> held;
    if (!closed()) held.emplace("the chunks of a stream that ends");
    impl_.reset();
}

bool Residency::closed() const noexcept {
    const Impl& m = *impl_;
    if (m.thread.joinable && !m.io_ended.load(std::memory_order_acquire)) return false;
    const auto done = [](const auto& d) { return d == nullptr || d->done.done(); };
    return std::all_of(m.slots.begin(), m.slots.end(), [&](const Slot& s) { return done(s.data) && done(s.proxy); }) &&
           std::all_of(m.retired.begin(), m.retired.end(), done) && std::all_of(m.retired_proxies.begin(), m.retired_proxies.end(), done);
}

void Residency::close() {
    impl_->delist();
    if (impl_->world != nullptr) {
        for (const ChunkListener& l : listener_list()) if (l.ended != nullptr) l.ended(*this, *impl_->world);
        for (Slot& s : impl_->slots) impl_->keep_rows(s, s.rows);
    }
    impl_->world = nullptr;
    impl_->sources.reset();
    { const std::lock_guard lock(impl_->mutex); impl_->stop = true; }
    impl_->wake_io.notify_all();
}

bool Residency::attach(ecs::World& world, const WorldIndex& index, PackageReader reader, const ResidencyProfile& profile, std::string& error) {
    Impl& m = *impl_;
    if (m.world != nullptr) { error = "the residency is attached already"; return false; }
    if (reader.read == nullptr) { error = "no package reader"; return false; }
    if (!index.has_target(profile.target)) { error = "the world index names no " + std::string(target_name(profile.target)) + " packages (a build's or jage streaming pack's index names them in section 5)"; return false; }
    if (profile.commits_per_tick == 0 || profile.destroys_per_tick == 0 || profile.unloads_per_tick == 0 || profile.reads_in_flight == 0 || !(profile.tick_hz > 0)) {
        error = "a residency profile needs at least one commit, destroy, unload and read a tick and a tick rate";
        return false;
    }
    std::optional<schema::Vec3d> frame;
    if (!Impl::frame_of(world, frame, error)) return false;
    bool before = false;
    if (!Impl::reserve_blocks(world, index, profile, before, error)) return false;
    m.block_frame_set = frame.has_value();
    if (frame) m.block_frame = *frame;
    m.world = &world;
    m.index = &index;
    m.reader = reader;
    m.profile = profile;
    m.slots.resize(index.unit_count());
    const std::size_t layers = std::max<std::size_t>(1, index.layer_names().size());
    m.layer_own.assign(layers, LayerState::Activated);
    m.layer_effective.assign(layers, LayerState::Activated);
    m.layer_cap.assign(layers, kWantActive);
    for (std::uint32_t c = 0; c < index.unit_count(); ++c) {
        const PackageEntry* p = index.package(profile.target, c);
        Slot& s = m.slots[c];
        s.present = p != nullptr && p->present() && index.unit_present(c);
        m.unit_layer.push_back(static_cast<std::uint8_t>(index.unit_layer(c)));
        if (s.present && (index.record(index.unit_chunk(c)).flags & flags::kAlwaysLoaded) != 0) m.always.push_back(c);
        // restored shapes take up to 8 % more than their saved bytes (manual 41, "Measured: residency"): an eighth on top keeps the budget
        s.charge = s.present ? p->stored + p->stored / 8 : 0;
        s.stored = s.present ? p->stored : 0;
    }
    // the far ring: a client with a radius, an index naming proxy packages and a reader for them
    m.proxies_on = profile.target == PackageTarget::Client && profile.proxy_radius > 0 && index.has_target(PackageTarget::Proxy) && reader.read_proxy != nullptr;
    m.proxy_chunk.assign(index.chunk_count(), 0);
    if (m.proxies_on)
        for (std::uint32_t c = 0; c < index.unit_count(); ++c) {
            const PackageEntry* p = index.package(PackageTarget::Proxy, c);
            Slot& s = m.slots[c];
            s.ppresent = p != nullptr && p->present() && (index.record(index.unit_chunk(c)).flags & (flags::kAbsent | flags::kFailed)) == 0;
            s.pstored = s.ppresent ? p->stored : 0;
            if (s.ppresent) m.proxy_chunk[index.unit_chunk(c)] = 1;
        }
    if (before) m.take_over();
    m.watch_sources();
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Impl::io_main, &m, m.thread)) { error = "the streaming I/O thread did not start"; return false; }
    m.enlist();
    return true;
}

bool Residency::leave(std::uint64_t tick, std::int64_t slice_ns) {
    JAGE_PROFILE_ZONE("stream.leave", "streaming");
    return impl_->leave(tick, slice_ns);
}

void Residency::drop_world(std::uint64_t tick) { impl_->drop_world(tick); }

bool Residency::enter(ecs::World& world, std::uint64_t tick, std::string& error) {
    Impl& m = *impl_;
    if (m.index == nullptr) { error = "the residency was never attached"; return false; }
    if (m.world != nullptr) { error = "the residency is in a world: leave it first"; return false; }
    std::optional<schema::Vec3d> frame;
    if (!Impl::frame_of(world, frame, error)) return false;
    bool before = false;
    if (!Impl::reserve_blocks(world, *m.index, m.profile, before, error)) return false;
    m.world = &world;
    if (frame && !m.same_frame(*frame)) {  // the blocks were made for another frame: every chunk is read anew
        for (std::uint32_t c = 0; c < m.slots.size(); ++c) if (m.slots[c].state != ChunkState::Unloaded) m.unload(c, tick);
        m.block_frame = *frame;
        m.block_frame_set = true;
    }
    if (before) m.take_over();
    m.watch_sources();
    m.look_again();
    m.enlist();
    return true;
}

const ecs::World* Residency::world() const noexcept { return impl_->world; }
void Residency::keep_sources(bool on) noexcept { impl_->keep_sources = on; }

void Residency::keep_units(std::span<const std::uint32_t> units) {
    Impl& m = *impl_;
    std::vector<std::uint32_t> next(units.begin(), units.end());
    std::sort(next.begin(), next.end());
    next.erase(std::unique(next.begin(), next.end()), next.end());
    if (next == m.kept) return;
    m.kept = std::move(next);
    m.computed = false;
}
std::uint64_t Residency::stored_bytes(std::uint32_t unit) const noexcept { return unit < impl_->slots.size() ? impl_->slots[unit].charge : 0; }
void Residency::places_changed() noexcept { impl_->places_changed(); }

void Residency::update(ecs::World& world, std::uint64_t tick) {
    JAGE_PROFILE_ZONE("stream.update", "streaming");
    Impl& m = *impl_;
    if (m.world != &world || m.leaving) return;
    if ((!m.keep_sources && m.sources_changed()) || !m.computed) {
        const std::int64_t t0 = platform::thread_cpu_ns();
        m.recompute(tick);
        const std::int64_t spent = platform::thread_cpu_ns() - t0;
        m.counters.wanted_ns += spent;
        m.counters.wanted_max_ns = std::max(m.counters.wanted_max_ns, spent);
    }
    m.drain_done();
    m.walk(tick);
    core::counter("stream-late", "streaming", static_cast<std::int64_t>(m.counters.late));
    core::counter("stream-resident", "streaming", static_cast<std::int64_t>(m.counters.resident_bytes));
    core::counter("stream-activated", "streaming", m.counters.activated);
}

void Residency::commit(ecs::World& world, std::uint64_t tick) {
    Impl& m = *impl_;
    if (m.world != &world || m.leaving) return;
    m.counters.pending = m.counters.swaps_pending = 0;
    if (m.pending_activations == 0) return;
    const bool pends = m.pends();
    if (pends) m.drain_done();
    for (std::uint32_t k = 0; k < m.profile.commits_per_tick; ++k) {
        std::uint32_t next = kNoChunk;
        for (const std::uint32_t c : m.busy) {
            const Slot& s = m.slots[c];
            if (!s.scheduled || s.activate_at > tick || (s.state != ChunkState::Loading && s.state != ChunkState::Loaded)) continue;
            if (!pends && s.swapped && s.io != Io::Bad && (s.state != ChunkState::Loaded || s.io != Io::Ready)) continue;  // old rows draw until it is ready
            if (pends && !m.can_commit(c)) {
                m.pend(c);
                continue;
            }
            if (next == kNoChunk || m.key_less(c, next)) next = c;
        }
        if (next == kNoChunk) break;
        m.activate(next, tick);
    }
    if (pends)
        for (const std::uint32_t c : m.busy) {
            const Slot& s = m.slots[c];
            if (s.swapped && s.scheduled) ++m.counters.swaps_pending;
            if (s.scheduled && s.late && s.state == ChunkState::Loading) ++m.counters.pending;
        }
}

bool Residency::commit_ready(ecs::World& world, std::uint64_t tick) {
    Impl& m = *impl_;
    if (m.world != &world || m.leaving || m.pending_activations == 0) return false;
    std::uint32_t next = kNoChunk;
    for (const std::uint32_t c : m.busy) {
        const Slot& s = m.slots[c];
        if (!s.scheduled || s.activate_at > tick || s.state != ChunkState::Loaded || s.io != Io::Ready) continue;
        if (next == kNoChunk || s.distance < m.slots[next].distance || (s.distance == m.slots[next].distance && m.key_less(c, next))) next = c;
    }
    if (next == kNoChunk) return false;
    m.activate(next, tick);
    return true;
}

bool Residency::commit_ground(ecs::World& world, std::uint64_t tick) {
    JAGE_PROFILE_ZONE("stream.ground", "streaming");
    Impl& m = *impl_;
    if (m.world != &world || m.leaving || !m.client() || m.pending_activations == 0) return false;
    std::uint32_t next = kNoChunk;
    for (const std::uint32_t c : m.busy) {
        const Slot& s = m.slots[c];
        if (!s.scheduled || s.ground || s.swapped || s.io != Io::Ready || (s.state != ChunkState::Loading && s.state != ChunkState::Loaded) || !s.data->client_block()) continue;
        if (next == kNoChunk || s.distance < m.slots[next].distance || (s.distance == m.slots[next].distance && m.key_less(c, next))) next = c;
    }
    if (next == kNoChunk) return false;
    Slot& s = m.slots[next];
    std::string error;
    if (!m.filter_client_block(next, error) || (s.data->block.ready() && !physics::commit_static_blocks(world, std::span<physics::PreparedBlock>(&s.data->block, 1), error))) {
        s.data->error = error;
        m.fail(next, tick);
        return true;
    }
    s.ground = true;
    return true;
}
bool Residency::ground_in(std::uint32_t unit) const noexcept {
    if (unit >= impl_->slots.size()) return false;
    const Slot& s = impl_->slots[unit];
    if (s.state == ChunkState::Activated || s.swapped || s.ground) return true;
    return impl_->client() && s.io == Io::Ready && (s.state == ChunkState::Loading || s.state == ChunkState::Loaded) && !s.data->client_block();
}

ChunkState Residency::state(std::uint32_t chunk) const noexcept { return chunk < impl_->slots.size() ? impl_->slots[chunk].state : ChunkState::Unloaded; }
bool Residency::can_activate(std::uint32_t unit) const noexcept {
    const Impl& m = *impl_;
    if (unit >= m.slots.size() || !m.slots[unit].present || m.slots[unit].state == ChunkState::Failed) return false;
    const std::uint8_t layer = m.unit_layer[unit];
    return layer < m.layer_effective.size() && m.layer_effective[layer] == LayerState::Activated;
}
bool Residency::failed(std::uint32_t unit) const noexcept {
    if (unit >= impl_->slots.size()) return false;
    const Slot& s = impl_->slots[unit];
    return s.state == ChunkState::Failed || (s.state == ChunkState::Loading && s.io == Io::Bad);
}
Health Residency::health() const noexcept { return impl_->health; }
void Residency::pause_reads(bool on) noexcept { impl_->reads_paused = on; }
bool Residency::due(std::uint32_t chunk) const noexcept { return chunk < impl_->slots.size() && impl_->slots[chunk].scheduled && impl_->slots[chunk].late; }
bool Residency::swapping(std::uint32_t chunk) const noexcept { return chunk < impl_->slots.size() && impl_->slots[chunk].swapped; }
bool Residency::requested(std::uint32_t chunk) const noexcept { return chunk < impl_->slots.size() && impl_->slots[chunk].scheduled; }
bool Residency::resident(ecs::Entity source) const noexcept {
    const auto& m = *impl_;
    if (!m.computed || !m.world || !m.world->alive(source) || !m.world->enabled(source)) return false;
    const auto* current = m.world->get_read<StreamingSource>(source);
    const auto* transform = m.world->get_read<scene::LocalToWorld>(source);
    if (!current || !transform) return false;
    // where sources_changed has it
    const scene::GridFrame grid(*m.world);
    const auto* wp = m.stands_by_doubles() && !m.world->has<ecs::Parent>(source) ? m.world->get_read<scene::WorldPosition>(source) : nullptr;
    const schema::Vec3d at = wp != nullptr ? grid.from_world(wp->ecef) : grid.from_local(transform->position());
    const auto place = m.index->place_of(at.x, at.y, at.z);
    for (std::size_t i = 0; i < m.seen.size() && i < m.wants.size(); ++i) {
        const auto& seen = m.seen[i];
        if (seen.entity != source.index) continue;
        if (seen.place.x != place.x || seen.place.z != place.z || seen.place.chunk != place.chunk ||
            current->target != seen.source.target || current->load_radius != seen.source.load_radius ||
            current->activate_radius != seen.source.activate_radius) return false;
        const auto count = m.index->chunk_count();
        for (const auto& w : m.wants[i]) {
            if (w.level == kWantHeldLoad || w.level == kWantNone) continue;
            for (std::size_t u = w.chunk; u < m.slots.size(); u += count) {
                const auto& slot = m.slots[u];
                if (!slot.present) continue;
                const auto level = std::min(w.level, m.layer_cap[m.unit_layer[u]]);
                if (level == kWantActive && slot.state != ChunkState::Activated) return false;
                if (level >= kWantLoad && slot.state != ChunkState::Loaded && slot.state != ChunkState::Activated) return false;
            }
        }
        return true;
    }
    return false;
}

std::uint32_t Residency::pending_activations() const noexcept { return impl_->pending_activations; }
std::string Residency::queued_names(bool due) const {
    constexpr std::size_t kNamed = 4;
    std::string out;
    std::size_t n = 0;
    if (impl_->pending_activations == 0) return out;
    for (std::uint32_t u = 0; u < impl_->slots.size(); ++u) {
        if (!impl_->slots[u].scheduled || (due && !impl_->slots[u].late)) continue;
        if (n++ < kNamed) out += (n == 1 ? "" : ", ") + impl_->index->unit_name(u);
    }
    return n > kNamed ? out + " and " + std::to_string(n - kNamed) + " more" : out;
}
bool Residency::settled() const noexcept {
    const Impl& m = *impl_;
    return m.busy.empty() && m.proxy_busy.empty() && m.in_flight == 0 && m.retired.empty() && m.retired_proxies.empty() && m.deactivating == kNoChunk && m.pending_activations == 0;
}
const ResidencyCounters& Residency::counters() const noexcept JAGE_LIFETIMEBOUND { return impl_->counters; }
core::Sha256 Residency::sequence_hash() const {
    core::Sha256Stream s = impl_->hash;
    return s.finish();
}
std::span<const ecs::Entity> Residency::rows(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
    return chunk < impl_->slots.size() ? std::span<const ecs::Entity>(impl_->slots[chunk].rows) : std::span<const ecs::Entity>{};
}
std::string_view Residency::failure(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
    if (chunk >= impl_->slots.size()) return {};
    const Slot& s = impl_->slots[chunk];
    if (s.data && !s.data->error.empty()) return s.data->error;
    return s.proxy && s.pio == ProxyIo::Bad ? std::string_view(s.proxy->error) : std::string_view();
}
void Residency::keep_log(bool on) { impl_->keep_log = on; }
std::span<const TransitionRecord> Residency::log() const noexcept JAGE_LIFETIMEBOUND { return impl_->log; }
std::span<const LateRecord> Residency::late_log() const noexcept JAGE_LIFETIMEBOUND { return impl_->late_log; }

std::string_view late_stage_name(LateStage stage) noexcept {
    switch (stage) {
    case LateStage::Unread: return "its read";
    case LateStage::Reading: return "its read in flight";
    case LateStage::Decoding: return "its decode";
    }
    return "?";
}
void Residency::fault_reads(ReadFault fault, bool (*spared)(std::uint32_t unit)) noexcept {
    if (fault != ReadFault::None) g_read_spared.store(spared, std::memory_order_relaxed);
    g_read_fault.store(fault, std::memory_order_release);
}
void Residency::set_read_delay_ns(std::int64_t ns) noexcept { impl_->read_delay_ns.store(ns, std::memory_order_relaxed); }
void Residency::set_chunk_assets(const ChunkAssets& assets) noexcept { impl_->assets = assets; }
std::uint32_t Residency::pending_assets() const noexcept { return impl_->assets_pending; }
std::uint32_t Residency::broken() const noexcept {
    if (impl_->health != Health::Degraded && impl_->counters.proxy_failures == 0) return kNoChunk;
    for (std::uint32_t c = 0; c < impl_->slots.size(); ++c) {
        const Slot& s = impl_->slots[c];
        if (failed(c) || (s.ploaded && s.pio == ProxyIo::Bad)) return c;
    }
    return kNoChunk;
}
std::uint32_t Residency::pending_loads() const noexcept {
    return static_cast<std::uint32_t>(std::count_if(impl_->busy.begin(), impl_->busy.end(), [&](std::uint32_t c) {
        const Slot& s = impl_->slots[c];
        return (s.state == ChunkState::Loading && s.io != Io::Bad) || (s.state == ChunkState::Loaded && s.io == Io::Decoding);
    }));
}
std::uint32_t Residency::pending_proxies() const noexcept { return impl_->counters.proxies_wanted - impl_->counters.proxies_handed - static_cast<std::uint32_t>(std::count_if(impl_->slots.begin(), impl_->slots.end(), [](const Slot& s) { return s.ploaded && s.pio == ProxyIo::Bad; })); }

std::uint32_t Residency::reads_unanswered() const noexcept { return impl_->in_flight - impl_->done_count.load(std::memory_order_acquire); }
void Residency::set_hooks(const ChunkHooks& hooks) noexcept { impl_->hooks = hooks; }
const WorldIndex* Residency::index() const noexcept { return impl_->index; }

std::span<std::uint8_t> Residency::package_bytes(std::uint32_t chunk) noexcept JAGE_LIFETIMEBOUND {
    if (package(chunk) == nullptr) return {};
    return std::span<std::uint8_t>(impl_->slots[chunk].data->bytes);
}

const ServerPackage* Residency::package(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
    if (chunk >= impl_->slots.size()) return nullptr;
    const Slot& s = impl_->slots[chunk];
    return s.data && (s.io == Io::Ready) && (s.state == ChunkState::Loaded || s.state == ChunkState::Activated || s.state == ChunkState::Deactivating) ? &s.data->view : nullptr;
}

bool Residency::adopt(ecs::World& world, std::uint32_t chunk, ecs::Entity e) {
    Impl& m = *impl_;
    if (m.world != &world || chunk >= m.slots.size() || m.slots[chunk].state != ChunkState::Activated || !world.alive(e)) return false;
    if (!world.has<scene::SceneOwner>(e)) world.add(e, ecs::type_id<scene::SceneOwner>());
    world.get<scene::SceneOwner>(e)->scene = scene::chunk_owner(chunk);
    m.slots[chunk].rows.push_back(e);
    return true;
}

std::span<const StaticPromotion> Residency::promotions() const noexcept { return impl_->promotions; }

bool Residency::follow_promotions(std::span<const StaticPromotion> changes, bool reset, std::string& error) {
    Impl& m = *impl_;
    if (!m.client()) { error = "static promotions require a client residency"; return false; }
    const std::size_t kept = reset ? 0 : std::min(m.promotions.size(), kMaxStaticPromotions);
    if (changes.size() > kMaxStaticPromotions - kept) { error = "more than " + std::to_string(kMaxStaticPromotions) + " static promotions"; return false; }
    for (const auto& p : changes) {
        if (p.chunk >= m.slots.size() || p.stable == 0) { error = "invalid chunk or stable id in a static promotion"; return false; }
    }
    std::vector<std::uint32_t> dirty;
    if (reset) {
        for (const auto& p : m.promotions) {
            auto& ids = m.slots[p.chunk].promoted;
            if (!ids.empty()) { ids.clear(); dirty.push_back(p.chunk); }
        }
        m.promotions.clear();
    }
    for (const auto& p : changes) {
        auto& ids = m.slots[p.chunk].promoted;
        const auto it = std::lower_bound(ids.begin(), ids.end(), p.stable);
        if (it != ids.end() && *it == p.stable) continue;
        ids.insert(it, p.stable);
        dirty.push_back(p.chunk);
        m.promotions.push_back(p);
    }
    std::sort(dirty.begin(), dirty.end());
    dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
    for (const auto c : dirty) {
        Slot& s = m.slots[c];
        if ((s.state != ChunkState::Activated && !s.ground) || !s.data->client_block()) continue;
        if (s.data->excluded == s.promoted) continue;
        if (!m.filter_client_block(c, error)) return false;
        physics::PreparedBlock old;
        const bool had = physics::take_static_block(*m.world, c, old);
        if (!physics::commit_static_blocks(*m.world, std::span(&s.data->block, 1), error)) {
            std::string why;
            if (had) (void)physics::commit_static_blocks(*m.world, std::span(&old, 1), why);
            return false;
        }
    }
    return true;
}

bool Residency::promoted(std::uint32_t chunk, std::uint64_t stable) const noexcept {
    return chunk < impl_->slots.size() && std::binary_search(impl_->slots[chunk].promoted.begin(), impl_->slots[chunk].promoted.end(), stable);
}

ecs::Entity Residency::promote(ecs::World& world, std::uint32_t chunk, std::uint64_t stable, std::string& error) {
    JAGE_PROFILE_ZONE("stream.promote", "streaming");
    Impl& m = *impl_;
    if (m.world != &world || chunk >= m.slots.size() || m.slots[chunk].state != ChunkState::Activated || !m.slots[chunk].data) {
        error = "chunk " + std::string(m.index != nullptr && chunk < m.slots.size() ? m.index->name(chunk) : std::string_view("?")) + " is not activated";
        return {};
    }
    Slot& s = m.slots[chunk];
    const ServerPackage& v = s.data->view;
    const StableEntry* found = v.find(stable);
    if (found == nullptr || found->kind != static_cast<std::uint32_t>(StableKind::Static)) {
        error = "chunk " + std::string(m.index->name(chunk)) + " holds no static object " + std::to_string(stable);
        return {};
    }
    const auto at = std::lower_bound(s.promoted.begin(), s.promoted.end(), stable);
    if (at == s.promoted.end() || *at != stable) {
        if (m.promotions.size() >= std::min(m.profile.promotion_limit, kMaxStaticPromotions)) {
            error = "the promotion log is full at " + std::to_string(m.promotions.size()) + " entries";
            return {};
        }
        s.promoted.insert(at, stable);
        physics::PreparedBlock old, fresh;
        const bool had = physics::take_static_block(world, chunk, old);
        if (!block_without(v, chunk, s.promoted, old, fresh, error, m.block_frame_ptr()) ||
            !physics::commit_static_blocks(world, std::span<physics::PreparedBlock>(&fresh, 1), error)) {
            s.promoted.erase(std::lower_bound(s.promoted.begin(), s.promoted.end(), stable));
            std::string why;
            if (had) (void)physics::commit_static_blocks(world, std::span<physics::PreparedBlock>(&old, 1), why);
            return {};
        }
        m.promotions.push_back({chunk, stable});
    }
    const ecs::Entity e = promoted_entity(world, v, v.statics[found->index], chunk);
    s.rows.push_back(e);
    return e;
}

bool Residency::set_layer_state(std::uint32_t layer, LayerState state) {
    Impl& m = *impl_;
    if (layer >= m.layer_own.size()) return false;
    if (m.layer_own[layer] == state) return true;
    m.layer_own[layer] = state;
    const std::span<const std::uint32_t> parents = m.index->layer_parents();
    // parents come before children only by name, so settle the chain of each layer from its root
    for (std::uint32_t l = 0; l < m.layer_own.size(); ++l) {
        LayerState e = m.layer_own[l];
        for (std::uint32_t p = l < parents.size() ? parents[l] : kNoChunk; p != kNoChunk; p = parents[p]) e = std::min(e, m.layer_own[p]);
        m.layer_effective[l] = e;
        m.layer_cap[l] = e == LayerState::Activated ? kWantActive : e == LayerState::Loaded ? kWantLoad : kWantNone;
    }
    m.capped = std::any_of(m.layer_cap.begin(), m.layer_cap.end(), [](std::uint8_t c) { return c != kWantActive; });
    m.computed = false;
    ++m.counters.layer_changes;
    return true;
}

LayerState Residency::layer_state(std::uint32_t layer) const noexcept { return layer < impl_->layer_own.size() ? impl_->layer_own[layer] : LayerState::Unloaded; }

std::uint32_t follow_layer_states(Residency& residency, std::span<const std::uint8_t> states) {
    std::uint32_t changed = 0;
    const std::uint32_t n = std::min<std::uint32_t>(residency.layer_count(), static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t l = 0; l < n; ++l) {
        const LayerState want = states[l] > static_cast<std::uint8_t>(LayerState::Activated) ? LayerState::Activated : static_cast<LayerState>(states[l]);
        if (residency.layer_state(l) != want && residency.set_layer_state(l, want)) ++changed;
    }
    return changed;
}

LayerState Residency::layer_effective(std::uint32_t layer) const noexcept { return layer < impl_->layer_effective.size() ? impl_->layer_effective[layer] : LayerState::Unloaded; }
std::uint32_t Residency::layer_count() const noexcept { return static_cast<std::uint32_t>(impl_->layer_own.size()); }

bool Residency::refresh(ecs::World& world, std::uint32_t unit, std::uint64_t tick, std::string& error) {
    JAGE_PROFILE_ZONE("stream.refresh", "streaming");
    Impl& m = *impl_;
    if (m.world != &world) { error = "the residency is not attached to this world"; return false; }
    if (unit >= m.slots.size()) { error = "no unit " + std::to_string(unit); return false; }
    return m.refresh(unit, tick, error);
}

bool Residency::check_swap(const WorldIndex& next, std::string& error) const {
    const Impl& m = *impl_;
    if (!next.has_target(m.profile.target)) { error = "the patched world names no " + std::string(target_name(m.profile.target)) + " packages"; return false; }
    const GridLookup& a = m.index->grid();
    const GridLookup& b = next.grid();
    if (next.unit_count() != m.index->unit_count() || next.chunk_count() != m.index->chunk_count() || a.nx != b.nx || a.nz != b.nz || a.cell != b.cell || a.origin_x != b.origin_x || a.origin_z != b.origin_z) {
        error = "a content patch keeps the world's grid and chunks; this one changes them (a new world is a build patch)";
        return false;
    }
    return true;
}

bool Residency::swap_packages(ecs::World& world, const WorldIndex& next, PackageReader reader, std::uint64_t tick, std::vector<std::uint32_t>& changed, std::string& error) {
    JAGE_PROFILE_ZONE("stream.swap", "streaming");
    Impl& m = *impl_;
    changed.clear();
    if (m.world != &world) { error = "the residency is not attached to this world"; return false; }
    const PackageTarget target = m.profile.target;
    if (reader.read == nullptr) { error = "the patched world has no reader"; return false; }
    if (!check_swap(next, error)) return false;
    m.quiesce();
    {
        const std::lock_guard lock(m.mutex);
        m.reader = reader;
    }
    const auto same = [](const PackageEntry* x, const PackageEntry* y) { return x == nullptr ? y == nullptr : y != nullptr && x->stored == y->stored && std::memcmp(x->sha256, y->sha256, 32) == 0; };
    // the listeners of the swapped chunks read the new index (its world-wide facts, navigation's settings among them)
    const WorldIndex& old = *m.index;
    m.index = &next;
    for (std::uint32_t c = 0; c < next.unit_count(); ++c) {
        if (m.client() && !same(old.package(PackageTarget::Proxy, c), next.package(PackageTarget::Proxy, c))) m.reload_proxy(c, next.package(PackageTarget::Proxy, c));
        const PackageEntry* was = old.package(target, c);
        const PackageEntry* now = next.package(target, c);
        if (was != nullptr && now != nullptr && same(was, now)) continue;
        changed.push_back(c);
        Slot& s = m.slots[c];
        const bool charged = s.state == ChunkState::Loading || s.state == ChunkState::Loaded || s.state == ChunkState::Activated || s.state == ChunkState::Deactivating;
        if (charged) m.charge(s, false);
        s.present = now != nullptr && now->present() && next.unit_present(c);
        s.charge = s.present ? now->stored + now->stored / 8 : 0;
        s.stored = s.present ? now->stored : 0;
        if (charged) m.charge(s, true);
        switch (s.state) {
        case ChunkState::Unloaded:
        case ChunkState::Failed:
            break;
        case ChunkState::Deactivating:
            m.drop_assets(c);
            m.counters.destroyed += scene::destroy_owned(world, scene::chunk_owner(c), s.rows, s.rows.size());
            m.deactivating = kNoChunk;
            s.state = ChunkState::Loading;
            ++m.counters.loading;
            m.free_data(s);
            ++s.generation;
            s.io = Io::None;
            m.list(c);
            m.record(tick, c, Transition::Swap);
            break;
        case ChunkState::Loading:
        case ChunkState::Loaded:
            m.take_ground(c);
            m.drop_assets(c);
            if (s.state == ChunkState::Loaded) { --m.counters.loaded; ++m.counters.loading; }
            s.state = ChunkState::Loading;
            m.free_data(s);
            ++s.generation;
            s.io = Io::None;
            m.list(c);
            m.record(tick, c, Transition::Swap);
            break;
        case ChunkState::Activated:
            if (m.client()) m.swap_client(c, tick);
            else m.swap_activated(c, tick);
            break;
        }
    }
    // every source's place and walk came from the old index
    m.look_again();
    m.always.clear();
    for (std::uint32_t c = 0; c < m.slots.size(); ++c)
        if (m.slots[c].present && (next.record(next.unit_chunk(c)).flags & flags::kAlwaysLoaded) != 0) m.always.push_back(c);
    return true;
}

void set_build_opener(BuildOpener opener) noexcept { g_opener.store(opener); }
BuildOpener build_opener() noexcept { return g_opener.load(); }

}  // namespace jage::streaming
