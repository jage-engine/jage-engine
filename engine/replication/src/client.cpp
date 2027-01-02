#include "jage/replication/anticheat.hpp"
// The client side of replication: snapshots against acknowledged baselines, the clock synchronised to the server's tick, remote ghosts
// interpolated through a jitter buffer, owned ghosts predicted with rollback and resimulation on correction, inputs sent redundantly.
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/streaming/residency.hpp"
#include "internal.hpp"
#include "jage/scripting/host.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/history.hpp"

namespace jage::replication {
using namespace detail;

namespace {

schema::Quat quat_mul(const schema::Quat& a, const schema::Quat& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
schema::Quat quat_conj(const schema::Quat& q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
schema::Vec3 rotate(const schema::Quat& q, const schema::Vec3& v) noexcept {
    const schema::Quat r = quat_mul(quat_mul(q, schema::Quat{v.x, v.y, v.z, 0}), quat_conj(q));
    return {r.x, r.y, r.z};
}
// a pose's position and rotation `f` of the way from a to b, the rotation by the shorter arc
void blend_pose(scene::Transform& a, const scene::Transform& b, float f) noexcept {
    a.position = {a.position.x + (b.position.x - a.position.x) * f, a.position.y + (b.position.y - a.position.y) * f, a.position.z + (b.position.z - a.position.z) * f};
    const float sign = a.rotation.x * b.rotation.x + a.rotation.y * b.rotation.y + a.rotation.z * b.rotation.z + a.rotation.w * b.rotation.w < 0 ? -1.0f : 1.0f;
    const schema::Quat q{a.rotation.x + (sign * b.rotation.x - a.rotation.x) * f, a.rotation.y + (sign * b.rotation.y - a.rotation.y) * f,
                         a.rotation.z + (sign * b.rotation.z - a.rotation.z) * f, a.rotation.w + (sign * b.rotation.w - a.rotation.w) * f};
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n > 0) a.rotation = {q.x / n, q.y / n, q.z / n, q.w / n};
}
double length(const schema::Vec3& v) noexcept {
    const auto x = static_cast<double>(v.x), y = static_cast<double>(v.y), z = static_cast<double>(v.z);
    return std::sqrt(x * x + y * y + z * z);
}
double length(const schema::Vec3d& v) noexcept { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
schema::Quatd quat_mul(const schema::Quatd& a, const schema::Quatd& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
schema::Quatd quat_conj(const schema::Quatd& q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
schema::Quatd normalize_quatd(const schema::Quatd& q) noexcept {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return n > 0.0 ? schema::Quatd{q.x / n, q.y / n, q.z / n, q.w / n} : schema::Quatd{};
}
schema::Quat to_quatf(const schema::Quatd& q) noexcept {
    return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)};
}
schema::Quatd to_quatd(const schema::Quat& q) noexcept {
    return {static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w)};
}
void blend_world_pose(schema::Vec3d& ap, schema::Quatd& ar, const schema::Vec3d& bp, const schema::Quatd& br, double f) noexcept {
    ap = {ap.x + (bp.x - ap.x) * f, ap.y + (bp.y - ap.y) * f, ap.z + (bp.z - ap.z) * f};
    const double sign = ar.x * br.x + ar.y * br.y + ar.z * br.z + ar.w * br.w < 0.0 ? -1.0 : 1.0;
    ar = normalize_quatd({ar.x + (sign * br.x - ar.x) * f, ar.y + (sign * br.y - ar.y) * f, ar.z + (sign * br.z - ar.z) * f, ar.w + (sign * br.w - ar.w) * f});
}
double quat_angle(const schema::Quatd& q) noexcept {
    return 2.0 * core::detmath::atan2(std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z), std::fabs(q.w));
}
schema::Quatd quat_with_angle(const schema::Quatd& q, double angle) noexcept {
    const double s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1e-12 || angle <= 0.0) return {};
    double sn = 0.0, cs = 1.0;
    core::detmath::sincos(angle * 0.5, sn, cs);
    const double k = (q.w < 0.0 ? -1.0 : 1.0) * sn / s;
    return {q.x * k, q.y * k, q.z * k, cs};
}
schema::Vec3 world_delta_to_local(const scene::SceneOrigin* origin, const core::Vec3d& delta) noexcept {
    if (origin != nullptr && origin->space == scene::WorldSpace::Geodetic) {
        const core::Vec3d l = core::geo::mul(core::geo::engine_rotation(core::geo::enu_frame_at(origin->ecef)), delta);
        return {static_cast<float>(l.x), static_cast<float>(l.y), static_cast<float>(l.z)};
    }
    return {static_cast<float>(delta.x), static_cast<float>(delta.y), static_cast<float>(delta.z)};
}
// the rotation angle in radians, 0 to pi, exact near 0 where acos is not
float quat_angle(const schema::Quat& q) noexcept {
    return 2 * static_cast<float>(core::detmath::atan2(static_cast<double>(std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z)), static_cast<double>(std::fabs(q.w))));
}
// the same axis turned by `angle` radians
schema::Quat quat_with_angle(const schema::Quat& q, float angle) noexcept {
    const float s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1e-9f || angle <= 0) return {};
    double sn = 0, cs = 1;
    core::detmath::sincos(static_cast<double>(angle * 0.5f), sn, cs);
    const float k = (q.w < 0 ? -1.0f : 1.0f) * static_cast<float>(sn) / s;
    return {q.x * k, q.y * k, q.z * k, static_cast<float>(cs)};
}

// Whether a snapshot may wait for the next frame: for `wait` frames after one that polled none, twice as long each time that runs out.
struct EvenFrames {
    static constexpr std::uint32_t kFirstWait = 32, kLongestWait = 128;
    std::uint32_t since = 0, wait = kFirstWait;
    bool on = false;
    void note(bool none) noexcept {
        if (none) {
            on = true;
            since = 0;
        } else if (on && ++since >= wait) {
            on = false;
            wait = std::min(wait * 2, kLongestWait);
        }
    }
};

// A time line of the drawn frames in ticks: it runs with the frame's time and eases towards its estimate, never back.
struct DrawnLine {
    double at = 0;
    bool set = false;
    void advance(double to, double ticks, double ease) noexcept {
        const double run = at + ticks, gap = to - run;
        if (!set || gap > 1) at = to;
        else if (gap >= -1) at = run + gap * (1 - core::detmath::exp(-ticks / ease));
        set = true;
    }
};

// A ghost's poses before and after the last step, between which the frames draw it.
struct DrawnPose {
    scene::Transform before{}, after{}, written{};  // written: what the receive gave an interpolated ghost
    std::uint32_t step = 0;                         // the step `before` is of
    std::int32_t deck = 0;                          // the carrier it stood on before the step
    double pace = -1;                               // metres a step, a jump held to what the pace before it allowed; below 0: unknown
    bool seen = false, by_step = false;             // `after` was read; the step's systems wrote an interpolated ghost's pose
    bool jumped = false;                            // the step's way is no motion
};

bool same_pose(const scene::Transform& a, const scene::Transform& b) noexcept { return std::memcmp(&a, &b, sizeof a) == 0; }
double way_between(const schema::Vec3& a, const schema::Vec3& b) noexcept { return length(schema::Vec3{b.x - a.x, b.y - a.y, b.z - a.z}); }
double way_between(const schema::Vec3d& a, const schema::Vec3d& b) noexcept { return length(schema::Vec3d{b.x - a.x, b.y - a.y, b.z - a.z}); }
// a pose in the frame of a carrier, and back
scene::Transform seen_from(const scene::Transform& deck, scene::Transform t) noexcept {
    const schema::Quat inv = quat_conj(deck.rotation);
    t.position = rotate(inv, {t.position.x - deck.position.x, t.position.y - deck.position.y, t.position.z - deck.position.z});
    t.rotation = quat_mul(inv, t.rotation);
    return t;
}
scene::Transform placed_on(const scene::Transform& deck, scene::Transform t) noexcept {
    const schema::Vec3 shift = rotate(deck.rotation, t.position);
    t.position = {deck.position.x + shift.x, deck.position.y + shift.y, deck.position.z + shift.z};
    t.rotation = quat_mul(deck.rotation, t.rotation);
    return t;
}

struct Received {
    NetTick tick{};
    std::vector<std::uint8_t> image;
    bool enabled = true;  // the server's ECS enable bit of that state
};

struct GhostState {
    std::int32_t id = 0;
    ecs::Entity entity{};
    GhostType* type = nullptr;
    NetGhostMode mode = NetGhostMode::Interpolated;
    std::int32_t owner = 0;
    std::uint8_t hands = 0;            // the server's count of its owners
    NetTick told{};                    // the snapshot that told its owner and mode
    bool predicted = false;
    Audience audience = Audience::Other;
    NetTick checked{};                 // the newest server state reconciliation compared
    bool server_enabled = true;        // the server's bit an interpolated ghost applied last
    bool fading = false;               // a correction's offset is fading on its presented Transform
    bool carrier = false;              // NetCarrier, not predicted: posed on the predicted timeline
    std::int32_t frame = -1;           // an interpolated ghost: the carrier it was drawn on last, 0 beside one, -1 not drawn yet
    bool handed = false;               // its fading offset holds a change of that frame or the end of its prediction
    float extrapolated = 0;            // ticks drawn past the newest state in the last step, 0 when interpolated or held
    NetTick run_from{}, run_to{};      // the pair it ran on from in the last step
    schema::Vec3 fade_position{};
    schema::Quat fade_rotation{};
    NetTick starts{};                  // this server's first tick with a command of ours: before it the body stands as it came
    DrawnPose pose;
    std::vector<Received> ring;        // sized to the keyframe age plus the round trip, so any baseline the server uses is here
    std::uint32_t head = 0, count = 0;
    std::uint32_t layout = 0;          // the type's layout serial of the images held

    [[nodiscard]] std::uint32_t size() const noexcept { return static_cast<std::uint32_t>(ring.size()); }
    [[nodiscard]] const Received* at_or_before(NetTick t) const {
        for (std::uint32_t i = 0; i < count; ++i) {
            const Received& r = back(i);
            if (!r.tick.newer_than(t)) return &r;
        }
        return nullptr;
    }
    [[nodiscard]] const Received* at(NetTick t) const {
        const Received* r = at_or_before(t);
        return r != nullptr && r->tick == t ? r : nullptr;
    }
    // Grows the ring to n entries, the oldest first.
    void reserve(std::uint32_t n) {
        if (n <= size()) return;
        std::vector<Received> bigger(n);
        for (std::uint32_t i = 0; i < count; ++i) bigger[count - 1 - i] = std::move(ring[(head + size() - i) % size()]);
        ring = std::move(bigger);
        head = count == 0 ? 0 : count - 1;
    }
    [[nodiscard]] const Received& newest() const { return ring[head]; }
    [[nodiscard]] const Received& back(std::uint32_t i) const { return ring[(head + size() - i) % size()]; }
    // Takes the image by swapping: the caller keeps the slot's old storage for its next decode.
    void push(NetTick t, std::vector<std::uint8_t>& image, bool enabled) {
        if (count == 0 || ring[head].tick != t) {
            head = count == 0 ? 0 : (head + 1) % size();
            if (count < size()) ++count;
            ring[head].tick = t;
        }
        ring[head].image.swap(image);
        ring[head].enabled = enabled;
    }
};

bool read_ghost_id(BitReader& r, std::int32_t& last) noexcept {
    const std::uint64_t delta = r.varint();
    if (!r.ok() || delta == 0 || delta > static_cast<std::uint64_t>(INT32_MAX - last)) return false;
    last += static_cast<std::int32_t>(delta);
    return true;
}

// One decoded snapshot item, applied only when the whole snapshot decoded.
struct Item {
    std::uint8_t kind = 0;  // 1 spawn, 2 update, 3 despawn, 4 an update whose baseline is lost: its role alone
    bool told = false;      // it names the ghost's owner and mode
    std::uint8_t hands = 0;  // the server's count of the ghost's owners
    std::int32_t id = 0;
    GhostType* type = nullptr;
    std::int32_t owner = 0;
    NetGhostMode mode{};
    NetTick spawn_tick{};
    Audience audience = Audience::Other;
    bool enabled = true;
    std::vector<std::uint8_t> image;
};

struct PredictedSpawn {
    ecs::Entity entity{};
    std::uint64_t type = 0;
    NetTick tick{};
    DrawnPose pose{};
};

struct InputSlot {
    ecs::Entity entity{};
    InputHistory history;
    bool sampled = false;
};

}  // namespace

struct ClientReplication::Impl final : EntityMap {
    ClientReplication* self = nullptr;
    std::unique_ptr<Protection> protection;
    ecs::World& world;
    std::uint64_t world_id;  // what the destructor unbinds by: the world may have gone first
    sim::Simulation& sim;
    net::Client& transport;
    ClientConfig config;
    std::function<std::int64_t()> clock;
    std::function<std::int64_t()> transport_clock;  // set_transport_clock: real time under a scaled clock
    [[nodiscard]] std::int64_t transport_now() const { return transport_clock ? transport_clock() : now_or(clock); }
    std::uint64_t session = 0;
    GhostTypes types;
    std::unordered_map<std::int32_t, GhostState> ghosts;
    std::unordered_map<std::uint64_t, std::int32_t> id_of_entity;
    std::unordered_map<std::uint64_t, InputSlot> inputs;
    ecs::Entity singleton{}, conn{};
    std::int32_t conn_id = 0;
    std::vector<VoicePacket> voice;
    bool welcomed = false, in_game_sent = false, disconnected = false, version_sent = false;
    NetVersionStatus version_status = NetVersionStatus::None;
    std::string refusal_text;
    NetProtocolVersion sent_version{};
    NetProtocolVersion server_version{};  // the server's, which comes only with its refusal
    bool server_version_known = false;
    bool version_reply = false;  // the server's version arrived: the close that follows is its refusal, not the game's own
    bool closing_here = false;       // this side closed it: its reason is ours, not ClosedByPeer
    NetDisconnectReason close_reason = NetDisconnectReason::Requested;
    std::vector<NetConnectionEvent> connection_events;
    std::vector<NetConnectionEvent> carried;  // made by a call (a connect, a switch, a read close): listed by the next receive only
    std::uint32_t server_hz = 0, send_hz = 0, keyframe_ticks = 60, neutral_after = 4;
    scene::WorldSpace server_world_space = scene::WorldSpace::Local;
    bool space_from_server = false;  // a Welcome gave this world its space, so the next server may give it another
    bool told_unplaced = false;      // this connection said once that its WorldPositions find no place
    std::unordered_set<std::uint64_t> told_transform_only;
    // snapshots
    NetTick newest_snapshot{};
    std::uint32_t ack_mask = 0;
    std::uint32_t timeline = 0;        // the server's timeline, 1 plus its restores to an earlier step, as its newest snapshot named it; 0 before one
    bool old_timeline = false;         // the snapshot in decoding belongs to a timeline before it
    bool timeline_started = false;     // a snapshot of this receive started a new one: the step's tick follows the new clock
    bool fresh_snapshot = false;
    bool recheck = false;  // a new state the clock was not ahead of: checked again at the frame's next step
    std::int64_t last_arrival = 0;
    std::int64_t resumed_at = -1;  // what this end took up to here waited while it stood; 0: set by the next take
    struct Arrival {
        net::Event::Kind kind = net::Event::Kind::None;
        std::uint8_t channel = 0;
        std::vector<std::uint8_t> data;
        std::int64_t at = 0;
        net::DisconnectReason reason = net::DisconnectReason::None;
        std::uint16_t game_code = 0;
        bool by_peer = false;
    };
    std::vector<Arrival> arrivals;   // received, not yet processed; reused
    std::size_t arrival_count = 0;
    std::size_t arrival_bytes = 0;
    double jitter = 0;               // in ticks of the unscaled clock: the spacing's deviation from the send interval over the time scale
    std::array<std::uint32_t, 8> cadence{};  // tick distances of the newest snapshots: the smallest is the server's send period
    std::uint32_t cadence_count = 0, cadence_next = 0;
    struct Spacing {
        double ticks = 0, scale = 1, jitter_before = 0;
    };
    std::array<Spacing, 8> spacings{};  // the newest arrival spacings, to measure the jitter again against a new interval
    std::uint32_t spacing_count = 0, spacing_next = 0;
    std::uint32_t ring_applied = 0;  // the ring size every ghost holds at least: a snapshot raises it, a spawn lowers it to its own
    // the clock
    bool synced = false;
    std::uint64_t server_step = 0;     // the server's step near its ticks, which are the low 32 bits of it
    std::uint64_t welcome_step = 0;    // what the welcome told: it counts from this server's first snapshot, as its ticks do
    double offset = 0, recv_offset = 0, lead = 0, interp_delay = 2;  // the offsets count from base_tick at base_ns
    double interp_floor = 0;  // the interpolation tick the newest step showed: the timeline stands there while the estimate is below it
    double drawn_view = 0;    // the tick the last step drew for non-extrapolated ghosts: never past newest_snapshot
    std::int64_t base_ns = 0, base_tick = 0;  // the newest snapshot's arrival and tick
    NetTick next{}, current{};
    StepCount local;  // the steps before the clock is synchronised
    double slack = 0;
    // the lead each tick's command went out with: its change since the echoed command is still in flight
    static constexpr std::uint32_t kSentRing = 128;
    std::array<std::uint32_t, kSentRing> sent_tick{};
    std::array<double, kSentRing> sent_lead{};
    std::int64_t skip_until = 0;  // on the client's scaled clock, hz ticks after the last frame that skipped ticks: the lead holds
    double skip_rtt = 0;          // the round trip before the first of those frames
    double held = 0;              // the estimate the steps are counted from: the raw one held until it moves a quarter tick away
    bool held_set = false;
    std::uint32_t last_due = 1;   // the steps of the frame before
    // the frame lattice (manual 27, "The count's frame lattice"): the newest frames, their snapshots and strays, the placement
    static constexpr std::uint32_t kLatticeFrames = 32, kLatticeLeast = 16, kLatticeStrays = 2, kLatticeSettle = 12, kLatticeRested = 12, kLatticeDrift = 96;
    static constexpr double kLatticeGap = 0.2, kLatticeKeep = 0.25, kLatticeLand = 0.25, kLatticeStill = 1.0 / 8, kLatticeRest = 0.375;
    static constexpr double kLatticeFit = 1.0 / 8, kLatticeMargin = 1.0 / 8;
    std::array<double, kLatticeFrames> win_v{};
    std::array<std::uint8_t, kLatticeFrames> win_snaps{}, win_stray{};
    std::uint32_t win_n = 0, polled_snapshots = 0;
    // the intake (manual 27, "Even frames"): the snapshots left for the next step, at most one
    static constexpr double kEvenFrame = 1.0 / 128;
    EvenFrames even_intake;
    std::uint32_t left_snapshots = 0;
    bool frame_began = false;  // no step of this frame has read its arrivals yet
    double place = 0, kappa = 0, slack_error = 0, lead_step = 0, frame_ticks = 1;
    bool locked = false, slack_seen = false, slack_pending = false;
    std::uint32_t strays_run = 0, quick = 0, unlocked_frames = 0, settle = 0, settle_tick = 0;
    std::uint32_t moves_wait = 0, moves_back = 32;  // the unlocked count's moves off states two at once: frames to wait, the next wait
    std::uint32_t rest_run = 0;  // slack readings in a row within kLatticeRest of the target: the lead's loop at rest
    std::int64_t epoch_ns = 0;
    bool epoch_set = false;
    std::uint32_t steps_left = 0, steps_unsent = 0;  // of the frame's steps_due, and the steps since the last command packet
    struct FrameStall {
        std::int64_t at = -1;
        std::int64_t length_ns = 0;
        std::uint32_t owed = 0, took = 0;
        std::uint64_t step_frame = 0;
    };
    std::uint64_t step_frame_seq = 0;
    std::int64_t last_frame_ns = -1, frame_start_ns = -1;
    std::uint32_t frame_owed = 0, frame_took = 0;
    bool in_frame = false;
    FrameStall recent_stall{};
    // the first stretch with the clock not ahead of a predicted ghost's new state: since when, its two ticks, any stall and the Warning flags
    std::int64_t not_ahead_since = -1;
    NetTick not_ahead_tick{}, not_ahead_state{};
    FrameStall not_ahead_stall{};
    bool not_ahead_told = false, not_ahead_stall_told = false, not_ahead_reported = false;
    // prediction
    sim::HistoryRing history;
    std::vector<PredictedSpawn> predicted_spawns;
    scene::OriginWatch origin_watch{world};  // the poses and offsets kept for drawing follow a move of the origin
    std::vector<std::int32_t> nacks;  // ghosts whose baseline was gone: the server sends them whole
    std::vector<ecs::Entity> target_scratch;
    std::vector<std::uint8_t> press_scratch;
    // events
    std::vector<ReceivedEvent> received;
    std::vector<ReceivedEvent> carried_received;  // read with a close by a call: received by the next receive only
    bool defer_expiry = false;
    std::vector<std::pair<ecs::Entity, std::uint64_t>> event_entities;
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> carried_entities;  // event components read with a close by a call: made by the next receive
    std::vector<ecs::Entity> expiring_entities;  // those the last receive made, destroyed by the next
    bool reading_close = false;
    std::unordered_map<std::uint64_t, std::unique_ptr<ecs::Query>> event_queries;
    std::vector<std::uint64_t> type_bytes_order;
    ClientStats stats;
    NonFiniteReport non_finite;
    std::vector<streaming::StaticPromotion> promotions;
    std::size_t promotions_applied = 0;  // of `promotions`, handed to the residency since the welcome
    std::uint64_t promotions_generation = 0;  // the residencies' registry then: one that came into this world since has none of them
    bool reset_promotions = false;
    streaming::ResidencyLookup residency_lookup;
    std::vector<std::uint8_t> layer_states, decoded_layers;  // as the newest snapshot set them, and as the one in decoding carries them
    NetTick layer_tick{};
    std::vector<std::uint8_t> packet, scratch, interpolated, resync_image;
    std::uint64_t extrapolated_last = 0;  // ghosts run on in the step before, for the profiler counter
    std::vector<Item> items;           // reused: an item keeps its image's storage from snapshot to snapshot
    std::size_t item_count = 0;
    BitWriter command_writer;
    std::vector<std::uint8_t> last_commands;
    std::size_t command_groups = 0;  // in the packet under way, else in the newest
    BitWriter group_writer, group_ticks;
    net::Event polled;
    // the next item of the snapshot in decoding, its image's storage kept
    Item& next_item() {
        if (item_count == items.size()) items.emplace_back();
        Item& it = items[item_count++];
        std::vector<std::uint8_t> keep;
        keep.swap(it.image);
        it = Item{};
        it.image.swap(keep);
        it.image.clear();
        return it;
    }
    // correction smoothing: the ghosts with a fading offset, the poses before a rollback, the Transforms a frame presents over
    struct RollbackPose {
        std::int32_t id = 0;
        bool has_world = false;
        scene::WorldPosition world_pos{};
        scene::Transform transform{};
    };
    std::vector<std::int32_t> fading;
    std::vector<RollbackPose> before_rollback;
    std::vector<RollbackPose> given_up;  // the predicted poses of ghosts this client no longer predicts, until they are interpolated
    std::vector<std::int32_t> late;  // ghosts whose newest state is older than any replay and differs: taken as they are
    NetTick log_window{};             // the correction log's current second of predicted ticks
    std::uint32_t log_lines = 0;      // lines told in it
    std::uint64_t log_left_out = 0;   // lines the rate left out since the last one told
    std::vector<std::int32_t> carriers;  // NetCarrier ghosts this client interpolates no more but poses per predicted tick
    bool prediction_held = false;        // hold_prediction
    bool bodies_moved = false;           // a replay restored predicted poses: the physics bodies follow before the step's queries
    std::vector<ecs::Entity> movers;     // the entities whose bodies a carrier pose or a replay moves
    // an interpolated character on a carrier or in the air off one: drawn in the carrier's frame of its interpolated states
    struct PosePart { std::uint32_t index = 0; bool world = false; };  // the component of a ghost type that holds its pose
    struct Rider {
        std::int32_t carrier = 0;        // 0: beside its last one, drawn where its states say
        GhostState* ghost = nullptr;
        const Received* a = nullptr;
        const Received* b = nullptr;
        float f = 0;
        PosePart part{};
    };
    std::vector<Rider> riders;
    struct Presented {
        ecs::Entity entity{};
        std::int32_t id = 0;
        scene::Transform simulated{}, drawn{};
        std::size_t matrices = 0, matrices_end = 0;  // its subtree's range in presented_matrices
    };
    std::vector<Presented> presented;  // the ghosts the frame draws beside their simulated pose, until the next step
    std::vector<std::pair<ecs::Entity, scene::LocalToWorld>> presented_matrices;  // their subtrees' as the step composed them
    std::vector<ecs::Entity> subtree;
    // what steps place beside the ghosts (DrawnBetweenSteps), the poses of those that name no ghost, and the drawn ghosts by entity
    struct Beside {
        ecs::Entity entity{};
        std::uint64_t ghost = 0;
    };
    std::unique_ptr<ecs::Query> beside_query;
    std::vector<Beside> beside;
    std::unordered_map<std::uint64_t, DrawnPose> beside_poses;
    std::vector<std::pair<std::uint64_t, std::size_t>> drawn_by_entity;
    // drawing between steps (manual 27, "Between two steps"): the frame's two time lines, read by no step
    static constexpr double kDrawnEase = 0.25;  // seconds: what a line takes a gap to its estimate with
    DrawnLine own_line, view_line;
    double frame_count = 0;          // the frame's step count, whole and part
    double drawn_part = -1;          // how far the frame draws own bodies from the tick before to the newest; -1: at the step's pose
    std::uint32_t step_serial = 0;
    NetTime step_time{};             // the step's NetTime while the frame's stands in the world
    bool time_drawn = false;
    std::vector<std::uint8_t> drawn_image;
    // a switch: the owned bodies of the server before, kept until the next one's
    std::vector<ecs::Entity> stand_ins;
    std::int64_t switch_started = 0;
    static constexpr std::int64_t kStandingTold = 1'000'000'000;  // a shorter standstill is a hitch the game is not told of
    static constexpr std::int64_t kOwnStand = 250'000'000;       // a frame longer than this is a standstill of this end
    bool standing_told = false;
    float stood_seconds = 0;
    // stand-ins that run on (manual 27, "Switching servers"): ghosts under negative ids no server confirms, their commands kept for the next one
    static constexpr double kRunOnSlew = 0.05;            // how much slower than time the count runs until the lead is the usual one
    static constexpr std::size_t kKeptFill = 2 * net::kFragmentBytes;  // a packet takes on kept commands up to here
    static constexpr std::uint32_t kRunOnTicks = 80;      // kept commands at most: fewer than the ticks ahead a server takes
    struct RunOn {
        bool on = false, stopped = false;                 // stand-ins run on; as many commands are kept as one correction replays
        NetTick from{};                                   // the tick the travelling record is of, in the client's present count
        bool counting = false;                            // the count runs on by the clock, no estimate moves it
        double count = 0, over = 0;                       // the frame's count, and how far it is past the usual one
        ecs::Entity target{};                             // the stand-in the player's inputs drive
        struct Home {
            std::vector<std::uint8_t> image;
            bool enabled = true;
        };
        std::unordered_map<std::int32_t, Home> homes;     // each stand-in as the old server had it at `from`
        double moved = -1;                                // the count's way in this frame, below 0 when an estimate made it
        std::int32_t arrived = 0;                         // the next server's body, spawned in this receive
        struct Part {                                     // kept ticks of one stream, sent until a packet with them is known to be there
            std::uint64_t stream = 0;                     // its key in `inputs`
            NetTick first{}, last{}, packet{};
            std::uint32_t sent = 0;
            bool there = false;
        };
        std::vector<Part> parts;                          // the oldest ticks first
        std::size_t streams = 0;                          // that left kept commands
        std::vector<std::pair<NetTick, std::size_t>> packets;  // which parts each packet carried
    } run;
    std::int64_t count_reach = 0;                         // the clock of the newest count
    std::int32_t next_stand_in = -1;

    static ClientConfig bounded(ClientConfig c) noexcept {
        c.max_resimulation = std::min(c.max_resimulation, 1024u);
        return c;
    }

    Impl(ecs::World& w, sim::Simulation& s, net::Client& t, ClientConfig c, std::function<std::int64_t()> clk)
        : world(w), world_id(w.id()), sim(s), transport(t), config(bounded(c)), clock(std::move(clk)), history(std::max(c.prediction_history, bounded(c).max_resimulation + 1)) {
        lead = static_cast<double>(config.target_command_slack);
        interp_delay = config.min_interpolation_ticks;
        singleton = world.create<NetTime, NetTickRate, NetWorldInfo, NetDriver, NetProtocolVersion>();
        beside_query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{.all = {ecs::type_id<DrawnBetweenSteps>(), ecs::type_id<scene::Transform>()},
                                                                         .none = {ecs::type_id<NetGhost>(), ecs::type_id<NetGhostPrefab>(), ecs::type_id<NetPredictedSpawn>()},
                                                                         .absent = {ecs::type_id<ecs::Parent>()}});
        *world.get<NetProtocolVersion>(singleton) = protocol_version(config.game_version);
        NetTickRate* rate = world.get<NetTickRate>(singleton);
        rate->simulation_hz = sim.clock().base_hz;
        rate->send_hz = sim.clock().base_hz;
        world.get<NetWorldInfo>(singleton)->role = config.predict ? NetRole::Client : NetRole::ThinClient;
        conn = world.create<NetConnection, NetCommandTarget>();
        world.get<NetConnection>(conn)->state = NetLinkState::Connecting;
    }

    [[nodiscard]] std::uint64_t to_wire(std::uint64_t entity) const override {
        const auto it = id_of_entity.find(entity);
        return it == id_of_entity.end() ? 0 : static_cast<std::uint64_t>(static_cast<std::uint32_t>(it->second));
    }
    [[nodiscard]] std::uint64_t from_wire(std::uint64_t ghost) const override {
        const auto it = ghosts.find(static_cast<std::int32_t>(ghost));
        return it == ghosts.end() ? 0 : it->second.entity.id();
    }

    void set_session(std::uint64_t s) {
        session = s;
        world.get<NetWorldInfo>(singleton)->session = s;
        world.get<NetDriver>(singleton)->session = s;
        if (world.alive(conn)) world.get<NetConnection>(conn)->session = s;
    }

    [[nodiscard]] double hz() const noexcept { return static_cast<double>(sim.clock().base_hz); }
    [[nodiscard]] double server_now(std::int64_t now) const noexcept { return static_cast<double>(base_tick) + ticks_at(offset, base_ns, now, hz()); }
    // The transport's round trip (real time) in ticks of this world's scaled clock: the server ticks time_scale times as fast as real time, and 0 while paused.
    [[nodiscard]] double rtt_ticks() const noexcept { return transport.connection_stats().rtt_ms * hz() / 1000.0 * sim.time_scale(); }
    // The client steps a tick: with the server's clock, or on its own count between two servers.
    [[nodiscard]] bool counting() const noexcept { return synced || run.on; }
    // The clock's round trip: a skip's own wait raises the transport's samples, so for a second after it no higher than before.
    [[nodiscard]] double clock_rtt() const noexcept { return now_or(clock) < skip_until ? std::min(rtt_ticks(), skip_rtt) : rtt_ticks(); }
    [[nodiscard]] double target(std::int64_t now) const noexcept { return server_now(now) + clock_rtt() / 2 + lead; }
    // The jitter in ticks of the scaled clock at the current time scale.
    [[nodiscard]] double jitter_ticks() const noexcept { return jitter * sim.time_scale(); }
    // Ticks of server state a ghost keeps: the keyframe age plus the round trip in scaled ticks, which a baseline never outlasts (the server keyframes past the age).
    [[nodiscard]] std::uint32_t ring_ticks() const noexcept {
        return std::max<std::uint32_t>(32, keyframe_ticks + 1 + static_cast<std::uint32_t>(std::min<double>(keyframe_ticks, std::ceil(rtt_ticks()))) + 4);
    }
    [[nodiscard]] double interp_estimate(std::int64_t now) const noexcept { return static_cast<double>(base_tick) + ticks_at(recv_offset, base_ns, now, hz()) - interp_delay; }
    // Late snapshots and a grown delay pull the estimate back: the timeline stands at what it showed until the estimate passes it.
    [[nodiscard]] double interp_tick(std::int64_t now) const noexcept { return std::max(interp_estimate(now), interp_floor); }
    // The tick remote ghosts without NetExtrapolation draw at: the interpolation timeline, never past the newest snapshot.
    [[nodiscard]] double view_tick(std::int64_t now) const noexcept {
        if (!synced || !newest_snapshot.valid()) return 0;
        return std::min(interp_tick(now), static_cast<double>(newest_snapshot.value));
    }
    // A cadence change moves the timeline at once by the change of the delay.
    void set_delay_at_once() noexcept {
        const double before = interp_delay;
        interp_delay = delay_target();
        interp_floor += before - interp_delay;
        view_line.at += before - interp_delay;
    }
    [[nodiscard]] double send_interval() const noexcept { return hz() / static_cast<double>(send_hz == 0 ? sim.clock().base_hz : send_hz); }
    // the jitter buffer's delay: the send interval plus twice the jitter plus one tick, within the configured bounds
    [[nodiscard]] double delay_target() const noexcept {
        return std::clamp(send_interval() + 2 * jitter_ticks() + 1, static_cast<double>(config.min_interpolation_ticks), static_cast<double>(config.max_interpolation_ticks));
    }
    void reset_cadence() noexcept {
        cadence_count = 0;
        cadence_next = 0;
        spacing_count = 0;
        spacing_next = 0;
    }
    // The jitter of the newest n spacings measured again against the current interval, from the jitter before them.
    void remeasure_jitter(std::uint32_t n) noexcept {
        n = std::min(n, spacing_count);
        if (n == 0) return;
        const auto size = static_cast<std::uint32_t>(spacings.size());
        const double interval = send_interval();
        std::uint32_t i = (spacing_next + size - n) % size;
        jitter = spacings[i].jitter_before;
        for (std::uint32_t k = 0; k < n; ++k, i = (i + 1) % size) jitter += (std::fabs(spacings[i].ticks - interval) / spacings[i].scale - jitter) * 0.1;
    }
    void warn_interval() const {
        const double interval = send_interval();
        if (interval > static_cast<double>(config.max_interpolation_ticks))
            core::emit(core::Severity::Warning, "replication",
                       "the send interval of " + std::to_string(static_cast<std::uint32_t>(interval)) + " ticks is above max_interpolation_ticks " + std::to_string(config.max_interpolation_ticks) +
                           ": remote ghosts reach their newest snapshot before the next arrives");
    }
    // A raised rate shows with its first distance, a lowered one once every distance in the ring is a multiple of it; the delay follows at once.
    void note_cadence(std::uint32_t distance) {
        cadence[cadence_next] = distance;
        cadence_next = (cadence_next + 1) % static_cast<std::uint32_t>(cadence.size());
        cadence_count = std::min<std::uint32_t>(cadence_count + 1, static_cast<std::uint32_t>(cadence.size()));
        if (server_hz == 0 || send_hz == 0) return;
        std::uint32_t smallest = cadence[0];
        for (std::uint32_t i = 1; i < cadence_count; ++i) smallest = std::min(smallest, cadence[i]);
        const std::uint32_t period = std::max<std::uint32_t>(1, server_hz / send_hz);
        if (smallest == 0 || server_hz % smallest != 0 || smallest == period) return;
        if (smallest > period) {
            if (cadence_count < cadence.size()) return;
            for (const std::uint32_t d : cadence)
                if (d % smallest != 0) return;
        }
        send_hz = server_hz / smallest;
        world.get<NetTickRate>(singleton)->send_hz = send_hz;
        // the spacings since the change were measured against the old interval; the newest distance's spacing follows
        if (smallest > period) remeasure_jitter(cadence_count - 1);
        set_delay_at_once();
        warn_interval();
    }

    // a write on change keeps the chunk's enable version still
    void apply_enabled(ecs::Entity e, bool on) {
        if (world.enabled(e) != on) world.set_enabled(e, on);
    }
    // an interpolated ghost takes the server's toggles, so the client's own toggle stands until the server's next one
    void apply_server_enabled(GhostState& g, bool on) {
        if (g.server_enabled == on) return;
        g.server_enabled = on;
        apply_enabled(g.entity, on);
    }
    // a predicted state: the ghost image, then one byte of the enable bit
    void record_state(const GhostState& g) {
        scratch.clear();
        capture_ghost(*g.type, world, g.entity, scratch, this, nullptr, Capture::Replay);
        scratch.push_back(static_cast<std::uint8_t>(world.enabled(g.entity) ? 1 : 0));
        history.record_bytes(g.entity, scratch);
    }
    // A world position's place relative to the origin; without one the world's own axes.
    void set_local(const scene::WorldPosition& wp, scene::Transform& out) const noexcept {
        if (const scene::SceneOrigin* o = scene::find_scene_origin(world)) {
            out.position = scene::to_local(*o, wp.ecef);
            out.rotation = scene::to_local_rotation(*o, wp);
        } else {
            out.position = {static_cast<float>(wp.ecef.x), static_cast<float>(wp.ecef.y), static_cast<float>(wp.ecef.z)};
            out.rotation = to_quatf(wp.rotation);
        }
    }
    // A Local world without an origin gives no place to a WorldPosition.
    [[nodiscard]] bool places_world() const noexcept {
        return scene::find_scene_origin(world) != nullptr || server_world_space == scene::WorldSpace::Flat || scene::world_space(world) == scene::WorldSpace::Flat;
    }
    // Keeps a root ghost's local Transform aligned with its WorldPosition immediately after a restore.
    void sync_entity_transform(ecs::Entity e) {
        if (!world.alive(e) || ecs::parent_of(world, e).valid()) return;
        const scene::WorldPosition* wp = world.get_read<scene::WorldPosition>(e);
        scene::Transform* tr = world.get<scene::Transform>(e);
        if (wp == nullptr || tr == nullptr) return;
        if (places_world()) {
            set_local(*wp, *tr);
        } else if (!std::exchange(told_unplaced, true)) {
            core::emit(server_world_space == scene::WorldSpace::Geodetic ? core::Severity::Error : core::Severity::Warning, "replication",
                       "a ghost carries WorldPosition and this client's " + std::string(scene::world_space_name(server_world_space)) +
                           " world has no SceneOrigin to place it by: its Transform stays the prefab's; give the world a FloatingOrigin (manual 18)");
        }
    }
    // The other way: a root's WorldPosition follows the Transform a drawn pose was written to.
    void place_world(ecs::Entity e) {
        if (!world.has<scene::WorldPosition>(e) || ecs::parent_of(world, e).valid()) return;
        const scene::Transform* tr = world.get_read<scene::Transform>(e);
        if (tr == nullptr || !places_world()) return;
        scene::WorldPosition& wp = *world.get<scene::WorldPosition>(e);
        if (const scene::SceneOrigin* o = scene::find_scene_origin(world)) {
            wp.ecef = scene::to_world(*o, tr->position);
            wp.rotation = scene::to_world_rotation(*o, wp.ecef, tr->rotation);
        } else {
            wp.ecef = {static_cast<double>(tr->position.x), static_cast<double>(tr->position.y), static_cast<double>(tr->position.z)};
            wp.rotation = to_quatd(tr->rotation);
        }
    }
    [[nodiscard]] bool large_world_session() const noexcept {
        return server_world_space != scene::WorldSpace::Local || scene::find_scene_origin(world) != nullptr;
    }
    // The server alone decides what it sends: a ghost turned away here would leave every following snapshot without its base.
    void tell_transform_only(const GhostType& t) {
        if (!large_world_session() || t.transform < 0 || t.world_position >= 0) return;
        if (world.alive(t.prefab) && ecs::parent_of(world, t.prefab).valid()) return;
        if (std::find(t.components.begin(), t.components.end(), ecs::type_id<ecs::Parent>()) != t.components.end()) return;
        if (told_transform_only.insert(t.hash).second)
            core::emit(core::Severity::Warning, "replication",
                       "ghost type " + t.name + " comes by its Transform alone in a " + std::string(scene::world_space_name(server_world_space)) +
                           " world: it stands right only under a parent; a root ghost there carries WorldPosition");
    }
    [[nodiscard]] static bool recorded_enabled(std::span<const std::uint8_t> state) noexcept { return state.empty() || state.back() != 0; }
    void restore_state(const GhostState& g, const std::uint8_t* image, bool enabled) {
        restore_ghost(*g.type, image, world, g.entity, this, g.audience);
        sync_entity_transform(g.entity);
        apply_enabled(g.entity, enabled);
    }

    void send_bytes(std::uint8_t channel, const BitWriter& w) {
        packet.clear();
        w.copy_to(packet);
        (void)transport.send(channel, packet);
    }

    // --- snapshots ----------------------------------------------------------------------------

    GhostType* adhoc_type(std::vector<std::uint64_t> components) { return types.adhoc(std::move(components)); }

    // A reload gave a ghost type's component another program: its received images and the predicted history go, the next update asks for a keyframe.
    void drop_old_layouts() {
        bool dropped = false;
        for (auto& [id, g] : ghosts) {
            if (g.type == nullptr || g.layout == g.type->layout) continue;
            g.layout = g.type->layout;
            g.count = 0;
            g.head = 0;
            g.checked = NetTick{};
            dropped = true;
        }
        if (dropped) history.clear();
    }

    bool decode_snapshot(BitReader& r, NetTick& tick, std::uint32_t& line) {
        item_count = 0;
        old_timeline = false;
        tick.value = static_cast<std::uint32_t>(r.varint());
        line = static_cast<std::uint32_t>(r.varint());
        if (!r.ok()) return false;
        // sent before the restore and arrived after its first snapshot: its ticks and baselines name the old timeline
        if (newest_snapshot.valid() && static_cast<std::int32_t>(line - timeline) < 0) {
            old_timeline = true;
            return true;
        }
        const NetTick echo{static_cast<std::uint32_t>(r.varint())};  // the newest command tick the server had
        const double reported_slack = static_cast<double>(r.svarint()) / 16.0;
        const std::uint64_t common = r.varint();  // ticks back to the baseline an update record names with one bit
        const std::uint64_t layers = r.varint();
        if (!r.ok() || layers > kMaxSnapshotLayers) return false;
        decoded_layers.resize(static_cast<std::size_t>(layers));
        for (std::uint8_t& l : decoded_layers) l = static_cast<std::uint8_t>(r.read(2));
        const std::uint64_t despawns = r.varint();
        if (!r.ok() || despawns > 65536) return false;
        std::int32_t last = 0;
        for (std::uint64_t i = 0; i < despawns; ++i) {
            if (!read_ghost_id(r, last)) return false;
            Item& it = next_item();
            it.kind = 3;
            it.id = last;
        }
        const std::uint64_t spawns = r.varint();
        if (!r.ok() || spawns > 65536) return false;
        for (const auto& t : types.all()) t->refresh();
        drop_old_layouts();
        last = 0;
        for (std::uint64_t i = 0; i < spawns && r.ok(); ++i) {
            if (!read_ghost_id(r, last)) return false;
            Item& it = next_item();
            it.kind = 1;
            it.id = last;
            const std::uint64_t type = r.read(64);
            GhostType* t = types.find(type);
            if ((type >> 63) != 0) {
                const std::uint64_t n = r.varint();
                if (!r.ok() || n > kMaxGhostComponents) return false;
                std::vector<std::uint64_t> comps(static_cast<std::size_t>(n));
                for (std::uint64_t& c : comps) c = r.read(64);
                if (t == nullptr) t = adhoc_type(std::move(comps));
            }
            if (t == nullptr) {
                core::emit(core::Severity::Error, "replication", "a snapshot spawns ghost type " + std::to_string(type) + ", which this client has no prefab of");
                return false;
            }
            it.type = t;
            it.told = true;
            it.owner = static_cast<std::int32_t>(r.svarint());
            it.hands = static_cast<std::uint8_t>(r.read(8));
            std::uint64_t mode = r.read(2);
            it.enabled = mode != 3;
            if (!it.enabled) mode = r.read(2);
            it.mode = static_cast<NetGhostMode>(mode);
            it.spawn_tick.value = static_cast<std::uint32_t>(r.varint());
            it.audience = t->scoped && r.bit() ? Audience::Owner : Audience::Other;
            if (!decode_ghost(*t, nullptr, r, it.image, it.audience)) return false;
        }
        const std::uint64_t updates = r.varint();
        if (!r.ok() || updates > 65536) return false;
        last = 0;
        for (std::uint64_t i = 0; i < updates && r.ok(); ++i) {
            if (!read_ghost_id(r, last)) return false;
            Item& it = next_item();
            it.kind = 2;
            it.id = last;
            std::uint64_t back = common;
            if (!r.bit()) {
                back = r.read(4);
                if (back == 15) {
                    const std::uint64_t x = r.varint();
                    it.enabled = (x & 1u) == 0;
                    it.told = (x & 2u) != 0;
                    back = (x >> 2) + ((x & 3u) == 0 ? 15u : 0u);
                    if (it.told) {
                        it.owner = static_cast<std::int32_t>(r.svarint());
                        it.hands = static_cast<std::uint8_t>(r.read(8));
                        const std::uint64_t mode = r.read(2);
                        if (mode == 3) return false;
                        it.mode = static_cast<NetGhostMode>(mode);
                    }
                }
            }
            const auto g = ghosts.find(it.id);
            // a ghost spawned earlier in this snapshot cannot be updated by it
            if (!r.ok() || g == ghosts.end()) return false;
            const std::uint8_t* base = nullptr;
            bool lost = false;
            if (back != 0) {
                const Received* rec = g->second.at(NetTick{tick.value - static_cast<std::uint32_t>(back)});
                lost = rec == nullptr;
                if (rec != nullptr) base = rec->image.data();
            }
            it.type = g->second.type;
            it.audience = it.type->scoped && r.bit() ? Audience::Owner : Audience::Other;
            if (!decode_ghost(*it.type, base, r, it.image, it.audience, lost)) return false;
            if (lost) {
                // the rest of the snapshot still applies; this ghost asks for a keyframe
                ++stats.stale;
                nacks.push_back(it.id);
                // the acknowledgement covers its role: that much of it is taken
                if (it.told) it.kind = 4;
                else --item_count;
                continue;
            }
        }
        if (!r.ok()) return false;
        // the server's smoothed slack of the inputs up to `echo`, plus the lead moved since that one went out
        slack = reported_slack;
        if (!run.parts.empty() && echo.valid()) confirm_kept(echo);
        // no command of this client reached the server yet: its slack says nothing about the lead
        if (!echo.valid()) return true;
        slack_seen = true;
        const std::uint32_t k = echo.value % kSentRing;
        const bool known = sent_tick[k] == echo.value;
        // while frames skip ticks and for a second after the last, the slack reads the gap between packets, which no lead cures
        if (now_or(clock) < skip_until) return true;
        const double in_flight = known ? lead + place + run.over - sent_lead[k] : 0;
        const double wanted = static_cast<double>(config.target_command_slack) + run.over - slack - in_flight;
        rest_run = std::fabs(wanted) <= kLatticeRest ? rest_run + 1 : 0;
        if (locked) {
            // a locked count answers the slack in lattice steps (count_steps): the lead stands
            if (settle > 0 && echo.value >= settle_tick) --settle;
            slack_error = wanted;
            slack_pending = settle == 0;
        } else {
            // a count that finds no lock drifts across the server's ticks and its slack sweeps with it: the lead follows the sweep's mean
            const bool drifts = unlocked_frames >= kLatticeDrift && std::fabs(wanted) <= 1;
            lead = std::clamp(lead + (drifts ? 0.02 : 0.1) * wanted, 0.5, 32.0);
        }
        return true;
    }

    // The predicted spawn of this client the server's spawn takes over: the same type, the nearest tick within the window.
    ecs::Entity adopt(const Item& it) {
        if (it.owner == 0 || it.owner != conn_id) return {};
        std::size_t best = predicted_spawns.size();
        std::int32_t best_d = static_cast<std::int32_t>(config.predicted_spawn_ticks) + 1;
        for (std::size_t i = 0; i < predicted_spawns.size(); ++i) {
            const PredictedSpawn& p = predicted_spawns[i];
            const std::int32_t d = std::abs(p.tick.since(it.spawn_tick));
            if (p.type == it.type->hash && world.alive(p.entity) && d < best_d) {
                best = i;
                best_d = d;
            }
        }
        if (best == predicted_spawns.size()) return {};
        const ecs::Entity e = predicted_spawns[best].entity;
        predicted_spawns[best] = predicted_spawns.back();
        predicted_spawns.pop_back();
        world.remove(e, ecs::type_id<NetPredictedSpawn>());
        return e;
    }

    [[nodiscard]] bool its_own(std::int32_t owner) const noexcept { return owner != 0 && owner == conn_id; }

    // The owner and the mode on a ghost with the marks they give it; true when this client predicts it.
    bool mark_role(ecs::Entity e, std::int32_t owner, NetGhostMode mode) {
        world.get<NetGhost>(e)->mode = mode;
        if (owner != 0 && !world.has<NetOwner>(e)) world.add(e, ecs::type_id<NetOwner>());
        if (NetOwner* o = world.get<NetOwner>(e)) o->connection = owner;
        const bool owned = its_own(owner);
        const bool predicted = config.predict && (mode == NetGhostMode::Predicted || (mode == NetGhostMode::OwnerPredicted && owned));
        // the marks follow this ghost, never its prefab: a prefab may carry them
        const auto mark = [&](ecs::TypeId type, bool on) {
            if (on && !world.has(e, type)) world.add(e, type);
            else if (!on && world.has(e, type)) world.remove(e, type);
        };
        mark(ecs::type_id<NetOwnedLocally>(), owned);
        mark(ecs::type_id<NetPredicted>(), predicted);
        mark(ecs::type_id<Simulated>(), predicted && !prediction_held);
        return predicted;
    }

    // The server gave a living ghost another owner or mode: the marks, who predicts it and whose input drives it follow at once.
    void take_role(GhostState& s, const Item& it, NetTick tick) {
        if (!it.told || (s.told.valid() && !tick.newer_than(s.told))) return;
        s.told = tick;
        const auto past = static_cast<std::uint8_t>(it.hands - std::exchange(s.hands, it.hands));
        if ((past == 0 && it.mode == s.mode) || !world.alive(s.entity)) return;
        const bool owned = its_own(it.owner), gained = owned && !its_own(s.owner), was = s.predicted;
        // the server ends the input of every connection that did not become the owner, also of one it gave the body back to since
        if (past > 1 || (past == 1 && !owned)) std::erase_if(inputs, [&](const auto& i) { return i.second.entity.id() == s.entity.id(); });
        if (gained && !stand_ins.empty() && !run.on) end_stand_ins(true);
        s.owner = it.owner;
        s.mode = it.mode;
        s.predicted = mark_role(s.entity, it.owner, it.mode);
        if (gained && run.on && (run.arrived == 0 || stand_in_of(s.type) != 0)) run.arrived = s.id;
        if (s.predicted == was) return;
        // a prediction starts from the server's state of this snapshot; an end of one fades from the predicted pose to the interpolated
        s.checked = s.starts = NetTick{};
        s.run_from = s.run_to = NetTick{};
        s.extrapolated = 0;
        s.frame = -1;
        if (was) {
            keep_pose(s.id, s.entity, given_up);
            s.server_enabled = world.enabled(s.entity);  // the bit the prediction left, not the spawn's
        }
        s.carrier = config.predict && !s.predicted && world.has<NetCarrier>(s.entity);
        std::erase(carriers, s.id);
        if (s.carrier) carriers.push_back(s.id);
    }

    void spawn(Item& it, NetTick tick) {
        GhostType& t = *it.type;
        tell_transform_only(t);
        ecs::Entity e = adopt(it);
        if (e.valid()) {
        } else if (world.alive(t.prefab)) {
            e = ecs::instantiate_subtree(world, t.prefab);
            if (world.has<NetGhostPrefab>(e)) world.remove(e, ecs::type_id<NetGhostPrefab>());
        } else {
            std::vector<ecs::TypeId> comps(t.components.begin(), t.components.end());
            comps.push_back(ecs::type_id<NetGhost>());
            e = world.create(comps);
        }
        if (!e.valid()) return;
        world.set_enabled(e, it.enabled);
        if (!world.has<NetGhost>(e)) world.add(e, ecs::type_id<NetGhost>());
        NetGhost* g = world.get<NetGhost>(e);
        g->id = it.id;
        g->type = t.hash;
        g->spawn_tick = it.spawn_tick;
        const bool owned = its_own(it.owner);
        if (owned && !stand_ins.empty() && !run.on) end_stand_ins(true);
        const bool predicted = mark_role(e, it.owner, it.mode);
        GhostState& s = ghosts[it.id];
        forget_fading(it.id);
        s = GhostState{};
        s.id = it.id;
        s.entity = e;
        s.type = &t;
        s.layout = t.layout;
        s.mode = it.mode;
        s.owner = it.owner;
        s.told = tick;
        s.hands = it.hands;
        s.predicted = predicted;
        s.audience = it.audience;
        s.server_enabled = it.enabled;
        s.ring.resize(ring_ticks());
        ring_applied = std::min<std::uint32_t>(ring_applied, s.size());
        s.carrier = config.predict && !predicted && world.has<NetCarrier>(e);
        std::erase(carriers, it.id);
        if (s.carrier) carriers.push_back(it.id);
        id_of_entity[e.id()] = it.id;
        restore_ghost(t, it.image.data(), world, e, this, it.audience);
        sync_entity_transform(e);
        s.push(tick, it.image, it.enabled);
        ++t.ghosts;
        ++stats.spawns;
        // with several owned ghosts in one snapshot the one of a stand-in's type takes over
        if (owned && run.on && (run.arrived == 0 || stand_in_of(&t) != 0)) run.arrived = it.id;
    }

    void despawn(std::int32_t id) {
        const auto it = ghosts.find(id);
        if (it == ghosts.end()) return;
        if (world.alive(it->second.entity)) ecs::destroy_subtree(world, it->second.entity);
        id_of_entity.erase(it->second.entity.id());
        if (it->second.type->ghosts > 0) --it->second.type->ghosts;
        ghosts.erase(it);
        forget_fading(id);
        std::erase(carriers, id);
        ++stats.despawns;
    }

    // An owned ghost leaves the replication and stays as it stood: no ghost, not predicted or simulated, marked NetStandIn.
    void stand_in(std::int32_t id) {
        const auto it = ghosts.find(id);
        if (it == ghosts.end()) return;
        const ecs::Entity e = it->second.entity;
        // the stand-in keeps the pose the frame drew, the fading correction included
        const auto drawn = std::find_if(presented.begin(), presented.end(), [&](const Presented& p) { return p.entity == e; });
        const bool moved = drawn != presented.end() || it->second.fading;
        if (drawn != presented.end()) presented.erase(drawn);
        else if (it->second.fading)
            if (scene::Transform* t = world.get<scene::Transform>(e)) {
                t->position = {t->position.x + it->second.fade_position.x, t->position.y + it->second.fade_position.y, t->position.z + it->second.fade_position.z};
                t->rotation = quat_mul(it->second.fade_rotation, t->rotation);
            }
        if (moved) place_world(e);
        if (world.has<NetGhost>(e)) world.remove(e, ecs::type_id<NetGhost>());
        if (world.has<NetPredicted>(e)) world.remove(e, ecs::type_id<NetPredicted>());
        if (world.has<Simulated>(e)) world.remove(e, ecs::type_id<Simulated>());
        if (!world.has<NetStandIn>(e)) world.add(e, ecs::type_id<NetStandIn>());
        id_of_entity.erase(e.id());
        if (it->second.type->ghosts > 0) --it->second.type->ghosts;
        ghosts.erase(it);
        forget_fading(id);
        std::erase(carriers, id);
        stand_ins.push_back(e);
    }

    void drop_stand_ins() {
        for (const ecs::Entity e : stand_ins) {
            std::erase_if(inputs, [&](const auto& s) { return s.second.entity.id() == e.id(); });
            if (const auto it = id_of_entity.find(e.id()); it != id_of_entity.end() && it->second < 0) despawn(it->second);
            else if (world.alive(e)) ecs::destroy_subtree(world, e);
        }
        stand_ins.clear();
        run.on = run.stopped = false;
        run.counting = run.counting && synced;
        run.arrived = 0;
        run.target = {};
        run.homes.clear();
    }

    void tell_switch(NetSwitchPhase phase) {
        if (!world.alive(conn)) return;
        if (!world.has<NetSwitch>(conn)) world.add(conn, ecs::type_id<NetSwitch>());
        *world.get<NetSwitch>(conn) = NetSwitch{phase, static_cast<float>(static_cast<double>(transport_now() - switch_started) / 1e9)};
    }

    [[nodiscard]] std::uint32_t kept_most() const noexcept { return std::min({config.max_resimulation, kRunOnTicks, history.capacity() - 1}); }

    // The running stand-in of a ghost type, 0 for none.
    [[nodiscard]] std::int32_t stand_in_of(const GhostType* type) const {
        for (const auto& [id, g] : ghosts)
            if (id < 0 && g.type == type) return id;
        return 0;
    }

    // An own body that can run on without its server: predicted, simulated, in play, on no carrier, since that server is what moves one.
    [[nodiscard]] bool runs_on(const GhostState& g) const {
        return g.predicted && g.type->posed() && world.enabled(g.entity) && world.has<Simulated>(g.entity) && deck_of(g.entity) == 0;
    }

    // An owned ghost leaves the replication and is predicted on from its player's input, under a negative id.
    void run_on(std::int32_t id) {
        const auto it = ghosts.find(id);
        GhostState g = std::move(it->second);
        ghosts.erase(it);
        const ecs::Entity e = g.entity;
        if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(conn); t != nullptr && t->target.id == e.id()) run.target = e;
        RunOn::Home& home = run.homes[next_stand_in];
        if (const Received* r = g.at(run.from)) {
            home.image = r->image;
            home.enabled = r->enabled;
        } else if (const std::span<const std::uint8_t> then = history.find_bytes(run.from.value, e); !then.empty()) {
            home.image.assign(then.begin(), then.end());
            home.enabled = recorded_enabled(then);
        } else if (g.count != 0) {
            home.image = g.newest().image;
            home.enabled = g.newest().enabled;
        }
        if (const auto f = std::find(fading.begin(), fading.end(), id); f != fading.end()) *f = next_stand_in;
        g.id = next_stand_in--;
        g.owner = 0;
        g.count = 0;
        g.checked = g.run_from = g.run_to = g.starts = NetTick{};
        id_of_entity[e.id()] = g.id;
        if (world.has<NetGhost>(e)) world.remove(e, ecs::type_id<NetGhost>());
        if (!world.has<NetStandIn>(e)) world.add(e, ecs::type_id<NetStandIn>());
        stand_ins.push_back(e);
        const std::int32_t key = g.id;
        ghosts.insert_or_assign(key, std::move(g));
    }

    // The count takes other numbers for the same ticks; its phase and everything drawn stay.
    void renumber(std::int32_t by) {
        const auto moved = [by](NetTick t) { return NetTick{t.value + static_cast<std::uint32_t>(by)}; };
        next = moved(next);
        current = moved(current);
        run.count += by;
        frame_count += by;
        own_line.at += by;
        history.clear();
    }
    void renumber_kept(ecs::Entity e, std::int32_t by) {
        for (auto& [key, s] : inputs)
            if (s.entity.id() == e.id())
                for (std::size_t i = 0; i < s.history.size(); ++i) s.history[i].tick.value += static_cast<std::uint32_t>(by);
    }
    // A new server counts its ticks from its own start: the running count takes the numbers nearest to that server's usual count.
    void join_count(double usual) {
        const auto by = core::saturate_cast<std::int32_t>(std::round(usual - run.count));
        for (const ecs::Entity e : stand_ins) renumber_kept(e, by);
        run.from.value += static_cast<std::uint32_t>(by);
        renumber(by);
    }

    // The next server's body takes over: it starts from its own state with the first kept command on a tick the server can still take, the
    // reconcile replays the rest, and what is left against the drawn stand-in fades.
    void take_over() {
        const auto it = ghosts.find(std::exchange(run.arrived, 0));
        if (it == ghosts.end() || !run.on) return;
        GhostState& g = it->second;
        const std::int32_t stand = stand_in_of(g.type);
        const auto s = ghosts.find(stand);
        const scene::Transform* drawn = s != ghosts.end() && world.alive(s->second.entity) ? world.get_read<scene::Transform>(s->second.entity) : nullptr;
        scene::Transform* pose = world.alive(g.entity) ? world.get<scene::Transform>(g.entity) : nullptr;
        if (drawn != nullptr && pose != nullptr && g.predicted && synced && current.valid()) {
            const ecs::Entity from = s->second.entity;
            const auto kept = static_cast<std::uint32_t>(std::clamp<std::int32_t>(current.since(run.from) - 1, 0, static_cast<std::int32_t>(kept_most())));
            const NetTick first{current.value + 1};
            const auto by = static_cast<std::int32_t>(first.value - run.from.value - 1);
            move_kept(from, g.entity, by, kept);
            renumber(static_cast<std::int32_t>(first.value + kept - current.value));
            g.starts = first;
            *pose = *drawn;
            const scene::WorldPosition* stood = world.get_read<scene::WorldPosition>(from);
            if (scene::WorldPosition* wp = world.get<scene::WorldPosition>(g.entity); wp != nullptr && stood != nullptr) *wp = *stood;
            g.fade_position = s->second.fade_position;
            g.fade_rotation = s->second.fade_rotation;
            g.pose.pace = s->second.pose.pace;
            if (s->second.fading) {
                g.fading = true;
                forget_fading(g.id);
                fading.push_back(g.id);
            }
            if (run.target.id() == from.id())
                if (NetCommandTarget* t = world.get<NetCommandTarget>(conn); t != nullptr && t->target.id == 0) t->target = schema::EntityRef{g.entity.id()};
        }
        end_stand_ins(true);
    }
    // The `count` commands after the record's tick go to the arrived body, their running press counts from zero as this server counts.
    void move_kept(ecs::Entity from, ecs::Entity to, std::int32_t by, std::uint32_t count) {
        forget_kept();
        std::vector<InputSlot> moved;
        for (auto& [key, s] : inputs)
            if (s.entity.id() == from.id() && world.has(to, s.history.type())) moved.push_back(std::move(s));
        std::erase_if(inputs, [&](const auto& s) { return s.second.entity.id() == from.id(); });
        for (const InputSlot& s : moved) {
            const std::uint64_t type = s.history.type();
            InputHistory kept(type, 128);
            const std::uint8_t* before = s.history.counts_before(NetTick{run.from.value + 1});
            for (std::size_t i = 0; i < s.history.size(); ++i) {
                const InputEntry& e = s.history[i];
                if (!e.tick.newer_than(run.from) || e.tick.since(run.from) > static_cast<std::int32_t>(count)) continue;
                scratch = e.value;
                take_presses(type, scratch.data(), before);
                kept.add(NetTick{e.tick.value + static_cast<std::uint32_t>(by)}, scratch);
            }
            // the held input stands in the new body until the game writes the next, its presses spent
            const Program* p = full_program(type);
            void* value = world.get(to, type);
            if (p != nullptr && value != nullptr && !kept.empty()) {
                restore(*p, kept[kept.size() - 1].value.data(), value, this);
                press_scratch.assign(kept[kept.size() - 1].value.begin(), kept[kept.size() - 1].value.end());
                to_presses(type, static_cast<std::uint8_t*>(value), press_scratch.data(), press_scratch.data());
            }
            // the streams share a fragment, so the first packet has the oldest ticks of each
            const Program* wire = command_program(type);
            for (std::size_t i = 0, n = 0; wire != nullptr && i < kept.size(); i += n) {
                group_ticks.clear();
                n = write_ticks(kept, *wire, i, kept.size() - i, net::kFragmentBytes / moved.size());
                run.parts.push_back(RunOn::Part{to.id() ^ type, kept[i].tick, kept[i + n - 1].tick, NetTick{}, 0, false});
            }
            if (wire != nullptr && !kept.empty()) ++run.streams;
            inputs[to.id() ^ type] = InputSlot{to, std::move(kept), false};
        }
        std::sort(run.parts.begin(), run.parts.end(), [](const RunOn::Part& a, const RunOn::Part& b) { return a.first != b.first ? b.first.newer_than(a.first) : a.stream < b.stream; });
    }

    // The server read the packet of tick `echo`: what it carried of the kept commands is there.
    void confirm_kept(NetTick echo) {
        for (const auto& [tick, part] : run.packets)
            if (tick == echo) run.parts[part].there = true;
        std::erase_if(run.packets, [echo](const auto& p) { return !p.first.newer_than(echo); });
        if (std::all_of(run.parts.begin(), run.parts.end(), [](const RunOn::Part& p) { return p.there; })) forget_kept();
    }
    void forget_kept() {
        run.parts.clear();
        run.packets.clear();
        run.streams = 0;
    }

    // The next server refused or was lost: the stand-ins stand where the old one had them, once, through the fading offset.
    void stop_running_on() {
        if (stand_ins.empty()) return;
        before_rollback.clear();
        for (auto& [id, g] : ghosts) {
            if (id >= 0 || !world.alive(g.entity)) continue;
            if (world.has<Simulated>(g.entity)) world.remove(g.entity, ecs::type_id<Simulated>());
            if (world.has<NetPredicted>(g.entity)) world.remove(g.entity, ecs::type_id<NetPredicted>());
            const auto home = run.homes.find(id);
            if (!world.has<scene::Transform>(g.entity) || home == run.homes.end() || home->second.image.empty()) continue;
            keep_pose(id, g.entity);
            restore_state(g, home->second.image.data(), home->second.enabled);
        }
        fade_corrections();
        bodies_moved = true;
        run.on = run.counting = false;
        run.over = 0;
        inputs.clear();
        tell_switch(NetSwitchPhase::Failed);
    }

    void end_stand_ins(bool arrived) {
        drop_stand_ins();
        if (arrived) {
            ++stats.switches;
            stats.switch_ms = static_cast<double>(transport_now() - switch_started) / 1e6;
            tell_switch(NetSwitchPhase::Arrived);
        } else {
            tell_switch(NetSwitchPhase::TimedOut);
            core::emit(core::Severity::Warning, "replication", "no body from the next server within " + std::to_string(static_cast<int>(config.stand_in_seconds)) + " s: the stand-in goes");
        }
    }

    // `from`: the tick of the old server the travelling body is of; none, and the stand-ins stand.
    void begin_switch(NetTick from) {
        // a switch while stand-ins wait (a retry, a chained grant) keeps them and the time it started
        const bool waiting = !stand_ins.empty();
        carry_events();
        mark_carried();
        std::vector<std::int32_t> running;
        // a grant slower than one correction replays: a part of its commands would lead elsewhere, so the stand-ins stand as without a tick
        const std::int32_t past = from.valid() && next.newer_than(from) ? next.since(from) - 1 : -1;
        if (!waiting && config.predict && synced && past >= 0 && past <= static_cast<std::int32_t>(kept_most()))
            for (const auto& [id, g] : ghosts)
                if (g.owner != 0 && g.owner == conn_id && world.alive(g.entity) && runs_on(g)) running.push_back(id);
        if (!running.empty()) {
            present_end();
            run = RunOn{};
            run.on = run.counting = true;
            run.from = from;
            // from the last granted step, not from the count: a server that stood let one step through
            run.count = frame_count + std::max(0.0, static_cast<double>(next.value) - std::ceil(frame_count));
            for (const std::int32_t id : running) run_on(id);
        }
        std::vector<std::int32_t> ids;
        for (const auto& [id, g] : ghosts)
            if (id >= 0 && !(g.owner != 0 && g.owner == conn_id && world.alive(g.entity))) std::erase_if(presented, [&](const Presented& p) { return p.entity == g.entity; });
        for (const auto& [id, g] : ghosts)
            if (id >= 0) ids.push_back(id);
        for (const std::int32_t id : ids) {
            const GhostState& g = ghosts.at(id);
            if (g.owner != 0 && g.owner == conn_id && world.alive(g.entity)) stand_in(id);
            else despawn(id);
        }
        forget_server();
        if (!waiting) switch_started = transport_now();
        tell_switch(NetSwitchPhase::Waiting);
    }

    // a lost connection connects again in place: nothing of the old server stays, and the connection is in no game until the welcome
    void begin_rejoin() {
        mark_carried();
        drop_stand_ins();
        run = RunOn{};
        if (world.alive(conn) && world.has<NetSwitch>(conn)) world.remove(conn, ecs::type_id<NetSwitch>());
        std::vector<std::int32_t> ids;
        for (const auto& [id, g] : ghosts) ids.push_back(id);
        for (const std::int32_t id : ids) despawn(id);
        drop_unsent_event_entities();
        forget_server();
        if (!world.alive(conn)) return;
        for (const ecs::TypeId t : {ecs::type_id<NetDisconnectRequest>(), ecs::type_id<NetConnectionId>(), ecs::type_id<NetInGame>()})
            if (world.has(conn, t)) world.remove(conn, t);
    }

    // event components the game made while the connection read Disconnected: refused like send, never sent to the next server
    void drop_unsent_event_entities() {
        std::vector<ecs::Entity> gone;
        for (const std::uint64_t type : event_component_types()) {
            if ((event_component_routes(type) & kRouteToServer) == 0) continue;
            auto& q = event_queries[type];
            if (q == nullptr) q = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{type, ecs::type_id<NetEventTarget>()}, {ecs::type_id<NetEventSource>()}, {}, {}, false});
            q->each_chunk([&](ecs::ChunkView& v) { for (std::uint32_t row = 0; row < v.count; ++row) gone.push_back(v.entities()[row]); });
        }
        for (const ecs::Entity e : gone) world.destroy(e);
    }

    void forget_lattice() {
        win_n = polled_snapshots = strays_run = quick = unlocked_frames = settle = 0;
        even_intake = EvenFrames{};
        left_snapshots = 0;
        frame_began = false;
        moves_wait = 0;
        moves_back = 32;
        rest_run = 0;
        frame_ticks = 1;
        place = 0;
        locked = slack_seen = slack_pending = false;
        epoch_set = false;
        stats.clock_locked = false;
        stats.clock_placement_ticks = 0;
    }

    // The server restored an earlier step: whatever its old ticks name goes, the clock synchronises again as on a new connection.
    // The route's measures stay: round trip, jitter, delay and lead. Each ghost keeps its newest state, one tick before the new one.
    void start_timeline(NetTick tick) {
        ++stats.timelines;
        core::counter("net.repl.client.timelines", "net", 1);
        const NetTick before{tick.value - 1};
        for (auto& [id, g] : ghosts) {
            if (g.count == 0) continue;
            g.count = 1;
            g.ring[g.head].tick = before;
            g.checked = before;
            g.told = NetTick{};
            g.run_from = g.run_to = NetTick{};
        }
        for (const PredictedSpawn& p : predicted_spawns)
            if (world.alive(p.entity)) ecs::destroy_subtree(world, p.entity);
        predicted_spawns.clear();
        history.clear();
        for (auto& [key, s] : inputs)
            if (!run.on || !world.has<NetStandIn>(s.entity)) s.history.restart();
        run.counting = run.on;
        run.over = 0;
        forget_kept();
        nacks.clear();
        layer_tick = NetTick{};
        newest_snapshot = NetTick{};
        ack_mask = 0;
        recheck = false;
        reset_cadence();
        synced = false;
        drawn_view = 0;
        offset = recv_offset = 0;
        sent_tick.fill(0);
        sent_lead.fill(0);
        skip_until = 0;
        held_set = false;
        last_due = 1;
        forget_lattice();
        not_ahead_since = -1;
        not_ahead_stall = {};
        not_ahead_reported = false;
        timeline_started = true;
    }

    // what belonged to the old server: its ticks, clock, inputs, baselines and the connection's id and target
    void forget_server() {
        forget_standing();
        for (const PredictedSpawn& p : predicted_spawns)
            if (world.alive(p.entity)) ecs::destroy_subtree(world, p.entity);
        predicted_spawns.clear();
        // a stand-in that runs on keeps its commands, its count and its fading offset
        std::erase_if(inputs, [&](const auto& s) { return !run.on || !world.alive(s.second.entity) || !world.has<NetStandIn>(s.second.entity); });
        voice.clear();
        arrival_count = 0;
        arrival_bytes = 0;
        conn_id = 0;
        welcomed = in_game_sent = disconnected = version_sent = closing_here = server_version_known = version_reply = false;
        version_status = NetVersionStatus::None;
        server_world_space = scene::WorldSpace::Local;
        told_transform_only.clear();
        refusal_text.clear();
        newest_snapshot = NetTick{};
        ack_mask = 0;
        timeline = 0;
        timeline_started = false;
        fresh_snapshot = recheck = false;
        last_arrival = 0;
        resumed_at = -1;
        jitter = 0;
        reset_cadence();
        ring_applied = 0;
        synced = false;
        drawn_view = 0;
        offset = recv_offset = slack = 0;
        lead = static_cast<double>(config.target_command_slack);
        interp_delay = config.min_interpolation_ticks;
        if (!run.on) {
            next = current = NetTick{};
            run.counting = false;
        }
        run.over = 0;
        forget_kept();
        local = StepCount{};
        sent_tick.fill(0);
        sent_lead.fill(0);
        steps_left = steps_unsent = 0;
        last_frame_ns = frame_start_ns = -1;
        frame_owed = frame_took = 0;
        in_frame = false;
        recent_stall = {};
        skip_until = 0;
        held_set = false;
        last_due = 1;
        forget_lattice();
        stats.command_groups = 0;
        not_ahead_since = -1;
        not_ahead_stall = {};
        not_ahead_told = not_ahead_stall_told = not_ahead_reported = false;
        nacks.clear();
        layer_states.clear();
        decoded_layers.clear();
        layer_tick = NetTick{};
        std::erase_if(fading, [&](std::int32_t id) { return !run.on || id >= 0; });
        before_rollback.clear();
        given_up.clear();
        presented.clear();
        presented_matrices.clear();
        if (world.alive(conn) && world.has<NetDisconnectRequest>(conn)) world.remove(conn, ecs::type_id<NetDisconnectRequest>());
        if (world.alive(conn)) {
            world.get<NetConnection>(conn)->state = NetLinkState::Connecting;
            carried.push_back(NetConnectionEvent{conn, 0, NetLinkState::Connecting, NetDisconnectReason::None, 0});
            if (world.has<NetConnectionId>(conn)) world.get<NetConnectionId>(conn)->value = 0;
            if (NetCommandTarget* t = world.get<NetCommandTarget>(conn)) t->target = schema::EntityRef{};
        }
    }

    void forget_fading(std::int32_t id) {
        if (const auto f = std::find(fading.begin(), fading.end(), id); f != fading.end()) {
            *f = fading.back();
            fading.pop_back();
        }
    }

    void on_snapshot(BitReader& r, std::size_t bytes, std::int64_t now) {
        NetTick tick{};
        std::uint32_t line = 0;
        if (!decode_snapshot(r, tick, line)) {
            ++stats.malformed;
            return;
        }
        if (old_timeline) {
            ++stats.snapshots_of_old_timeline;
            return;
        }
        if (newest_snapshot.valid() && line != timeline) start_timeline(tick);
        timeline = line;
        if (!layer_tick.valid() || tick.since(layer_tick) > 0) {
            layer_tick = tick;
            layer_states = decoded_layers;
        }
        for (std::size_t n = 0; n < item_count; ++n) {
            Item& it = items[n];
            if (it.kind == 3) despawn(it.id);
            else if (it.kind == 1 && !ghosts.contains(it.id)) spawn(it, tick);
            else {
                const auto g = ghosts.find(it.id);
                if (g == ghosts.end()) continue;
                GhostState& s = g->second;
                take_role(s, it, tick);
                if (it.kind == 4) continue;
                // a predicted ghost takes the server's state at reconciliation, an interpolated one when the interpolation reaches it
                s.audience = it.audience;
                s.push(tick, it.image, it.enabled);
            }
        }
        // the acknowledgement window
        if (!newest_snapshot.valid()) {
            newest_snapshot = tick;
            ack_mask = 0;
        } else if (tick.newer_than(newest_snapshot)) {
            const std::uint32_t shift = static_cast<std::uint32_t>(tick.since(newest_snapshot));
            ack_mask = shift >= 32 ? 0 : (ack_mask << shift) | (1u << (shift - 1));
            newest_snapshot = tick;
            note_cadence(shift);
        } else {
            const std::uint32_t back = static_cast<std::uint32_t>(newest_snapshot.since(tick));
            if (back >= 1 && back <= 32) ack_mask |= 1u << (back - 1);
        }
        fresh_snapshot = true;
        ++stats.snapshots;
        stats.snapshot_bytes += bytes;
        // the clock: the server's tick now and the newest snapshot tick now, both counted from this snapshot
        const double moved = ticks_at(static_cast<double>(base_tick - static_cast<std::int64_t>(tick.value)), base_ns, now, hz());
        offset += moved;
        held += moved;
        recv_offset += moved;
        base_ns = now;
        base_tick = tick.value;
        const double sample = clock_rtt() / 2;
        stats.clock_error_ticks = offset - sample;
        const double recv_sample = 0;
        if (!synced || std::fabs(sample - offset) > 30) {
            // the lattice was measured on the old count and would pull the new one back to it
            if (synced) forget_lattice();
            offset = sample;
            recv_offset = recv_sample;
        } else {
            // the server is at least half a round trip past a snapshot it sent: a stale estimate rises to that at once, a high one falls by a tenth
            offset = offset < sample ? sample : offset + (sample - offset) * 0.1;
            recv_offset += (recv_sample - recv_offset) * 0.1;
        }
        // the jitter buffer: snapshot spacing against the send interval
        const double interval = send_interval();
        const double scale = sim.time_scale();
        // the first one after the standstill came later than the first take: it and what came with it waited as well
        if (resumed_at > 0 && last_arrival < resumed_at && now > resumed_at) resumed_at = now;
        const bool waited = now <= resumed_at;  // its spacing is this end's pause, not the route's
        if (last_arrival != 0 && scale > 0 && !waited) {
            const double spacing = static_cast<double>(now - last_arrival) * hz() / 1e9;
            spacings[spacing_next] = Spacing{spacing, scale, jitter};
            spacing_next = (spacing_next + 1) % static_cast<std::uint32_t>(spacings.size());
            spacing_count = std::min<std::uint32_t>(spacing_count + 1, static_cast<std::uint32_t>(spacings.size()));
            jitter += (std::fabs(spacing - interval) / scale - jitter) * 0.1;
        }
        last_arrival = now;
        if (!waited) interp_delay += (delay_target() - interp_delay) * 0.05;
        // a round trip or a time scale that rose since a ghost spawned grows its ring
        const std::uint32_t ring_wanted = ring_ticks();
        if (ring_wanted > ring_applied) {
            for (auto& [id, g] : ghosts) g.reserve(ring_wanted);
            ring_applied = ring_wanted;
        }
        if (!synced) {
            synced = true;
            if (welcome_step != 0) server_step = std::exchange(welcome_step, 0);
            interp_floor = 0;
            view_line.set = false;
            drawn_view = 0;
            if (run.on) {
                join_count(target(now));
            } else {
                own_line.set = false;
                next.value = core::saturate_cast<std::uint32_t>(std::max(1.0, std::floor(target(now))));
            }
        }
    }

    // --- events -------------------------------------------------------------------------------

    void on_event(BitReader& r) {
        const std::uint64_t type = r.read(64);
        const Program* p = full_program(type);
        const schema::Type* t = schema::find_type(type);
        if (!r.ok() || p == nullptr || t == nullptr || !decode(*p, nullptr, r, scratch)) return;
        if (t->is_event) {
            if (t->route != schema::EventRoute::ServerToClients && t->route != schema::EventRoute::ServerToOwner) return;
            ReceivedEvent ev{conn, type, std::vector<std::uint8_t>(t->size), false};
            if (t->trivial || t->copy == nullptr) std::memcpy(ev.value.data(), t->defaults, t->size);
            else t->copy(ev.value.data(), t->defaults);
            restore(*p, scratch.data(), ev.value.data(), this);
            if (type == ecs::type_id<AntiCheatServerMessage>()) {
                const auto* m = reinterpret_cast<const AntiCheatServerMessage*>(ev.value.data());
                protection->receive(0, m->provider, m->bytes, m->length);
            } else received.push_back(std::move(ev));
        } else {
            if ((event_component_routes(type) & kRouteToClients) == 0 || !t->is_component) return;
            const ecs::TypeId comps[] = {type, ecs::type_id<NetEventSource>()};
            const ecs::Entity e = world.create(comps);
            if (void* v = world.get(e, type)) restore(*p, scratch.data(), v, this);
            world.get<NetEventSource>(e)->connection.id = conn.id();
            if (reading_close) {
                carried_entities.emplace_back(type, std::vector<std::uint8_t>{});
                if (const void* v = world.get_read(e, type)) capture(*p, v, carried_entities.back().second);
                world.destroy(e);
            } else {
                event_entities.emplace_back(e, newest_snapshot.value);
            }
        }
        ++stats.events_received;
    }

    bool send_event_value(std::uint64_t type, const void* value, bool reliable, bool typed) {
        const Program* p = full_program(type);
        const schema::Type* t = schema::find_type(type);
        if (p == nullptr || t == nullptr || !welcomed) return false;
        if (typed && (!t->is_event || t->route != schema::EventRoute::ClientToServer)) return false;
        std::vector<std::uint8_t> image;
        capture(*p, value, image, this, &non_finite.lanes);
        if (!non_finite.lanes.empty()) non_finite.tell(ecs::Entity{}, "client", stats.non_finite_sent);
        clamp_to_schema(*p, image.data());
        BitWriter w;
        w.write(static_cast<std::uint8_t>(Msg::Event), 8);
        w.write(type, 64);
        encode(*p, nullptr, image.data(), w);
        send_bytes(reliable ? kChannelReliable : kChannelUnreliable, w);
        ++stats.events_sent;
        return true;
    }

    void send_event_entities() {
        for (const std::uint64_t type : event_component_types()) {
            if ((event_component_routes(type) & kRouteToServer) == 0) continue;
            auto& q = event_queries[type];
            if (q == nullptr) q = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{type, ecs::type_id<NetEventTarget>()}, {ecs::type_id<NetEventSource>()}, {}, {}, false});
            std::vector<ecs::Entity> sent;
            q->each_chunk([&](ecs::ChunkView& v) {
                const auto* values = static_cast<const std::uint8_t*>(v.column_read(type));
                const schema::Type* t = schema::find_type(type);
                for (std::uint32_t row = 0; row < v.count; ++row) {
                    (void)send_event_value(type, values + static_cast<std::size_t>(row) * t->size, true, false);
                    sent.push_back(v.entities()[row]);
                }
            });
            if (welcomed)
                for (const ecs::Entity e : sent) world.destroy(e);
        }
    }

    // --- inputs -------------------------------------------------------------------------------

    void input_targets(std::vector<ecs::Entity>& out) {
        out.clear();
        if (const NetCommandTarget* t = world.get_read<NetCommandTarget>(conn); t != nullptr && t->target.id != 0 && world.alive(ecs::Entity::from_id(t->target.id))) {
            // as the server: a body another connection owns takes no command from this one
            const auto id = id_of_entity.find(t->target.id);
            const auto g = id != id_of_entity.end() ? ghosts.find(id->second) : ghosts.end();
            if (g == ghosts.end() || g->second.owner == 0 || g->second.owner == conn_id) out.push_back(ecs::Entity::from_id(t->target.id));
        }
        for (const auto& [id, g] : ghosts) {
            if (id < 0 && run.on && !run.stopped && world.alive(g.entity)) out.push_back(g.entity);
            if (g.owner != conn_id || conn_id == 0) continue;
            const NetAutoCommandTarget* a = world.get_read<NetAutoCommandTarget>(g.entity);
            if (a != nullptr && a->enabled && std::find(out.begin(), out.end(), g.entity) == out.end()) out.push_back(g.entity);
        }
    }

    void sample_inputs() {
        if (!counting() || !current.valid() || (conn_id == 0 && !run.on)) return;
        std::vector<ecs::Entity>& targets = target_scratch;
        targets.clear();
        input_targets(targets);
        for (auto& [key, s] : inputs) s.sampled = false;
        for (const ecs::Entity e : targets) {
            const ecs::Archetype* a = world.archetype_of(e);
            if (a == nullptr) continue;
            // a disabled target sends the neutral input, so the history, the slack and the running presses go on
            const bool on = world.enabled(e);
            for (const ecs::Archetype::Column& col : a->columns()) {
                if (!is_input(col.type)) continue;
                const Program* p = full_program(col.type);
                if (p == nullptr) continue;
                InputSlot& s = inputs[e.id() ^ col.type];
                if (s.entity.id() != e.id() || s.history.type() != col.type) s = InputSlot{e, InputHistory(col.type, 128), false};
                // a command stream the game wrote for this tick stays as written
                if (const InputEntry* written = s.history.at(current); written != nullptr && written->tick == current) {
                    s.sampled = true;
                    continue;
                }
                if (on) {
                    scratch.clear();
                    capture(*p, world.get_read(e, col.type), scratch, this, &non_finite.lanes);
                    if (!non_finite.lanes.empty()) non_finite.tell(e, "client", stats.non_finite_sent);
                    clamp_to_schema(*p, scratch.data());
                } else {
                    scratch = p->defaults;
                }
                to_running(col.type, scratch.data(), s.history.counts_before(current));
                s.history.add(current, scratch);
                s.sampled = true;
            }
        }
    }

    // the input of tick t into the component, its presses the difference to the tick before
    void apply_inputs(NetTick t) {
        for (auto& [key, s] : inputs) {
            if (!world.alive(s.entity) || !world.enabled(s.entity)) continue;
            const std::uint64_t type = s.history.type();
            const Program* p = full_program(type);
            void* value = world.get(s.entity, type);
            if (p == nullptr || value == nullptr) continue;
            const InputEntry* now = s.history.at(t);
            // as the server: no input yet or none for longer than neutral_after is the neutral one, a gap repeats the last
            if (now == nullptr || t.since(now->tick) > static_cast<std::int32_t>(neutral_after)) {
                restore(*p, p->defaults.data(), value, this);
                press_scratch.assign(p->defaults.begin(), p->defaults.end());
                to_presses(type, static_cast<std::uint8_t*>(value), press_scratch.data(), press_scratch.data());
                continue;
            }
            const std::uint8_t* before = s.history.counts_before(t);
            restore(*p, now->value.data(), value, this);
            // the first input presses its whole running count, as the server's applied counts start at zero
            if (before == nullptr) press_scratch.assign(now->value.size(), 0);
            else press_scratch.assign(before, before + now->value.size());
            to_presses(type, static_cast<std::uint8_t*>(value), now->value.data(), press_scratch.data());
        }
    }

    // The ticks of a history from `first` on into group_ticks, at most `n` and 16, beyond two only up to `most` bytes: how many.
    std::size_t write_ticks(const InputHistory& all, const Program& p, std::size_t first, std::size_t n, std::size_t most) {
        n = std::min(n, kMaxCommandEntries);
        for (std::size_t i = 0; i < n; ++i) {
            const InputEntry& e = all[first + i];
            const InputEntry* prev = i == 0 ? nullptr : &all[first + i - 1];
            group_ticks.varint(prev == nullptr ? e.tick.value : static_cast<std::uint32_t>(e.tick.since(prev->tick)));
            encode(p, prev == nullptr ? nullptr : prev->value.data(), e.value.data(), group_ticks);
            if (i >= 2 && group_ticks.byte_size() > most) return i;
        }
        return n;
    }
    // Ticks of a stream as the packet's next group, unless the packet would pass `most` bytes.
    bool put_group(const InputSlot& s, const Program& p, std::size_t first, std::size_t n, std::size_t most) {
        const NetCommandTarget* t = world.get_read<NetCommandTarget>(conn);
        group_ticks.clear();
        group_ticks.varint(t != nullptr && t->target.id == s.entity.id() ? 0 : to_wire(s.entity.id()));
        group_ticks.write(s.history.type(), 64);
        group_ticks.varint(n);
        // the count of groups takes the packet's one byte more
        if (write_ticks(s.history, p, first, n, most) < n || command_writer.bits() + 8 + group_writer.bits() + group_ticks.bits() > most * 8) return false;
        group_writer.append(group_ticks);
        ++command_groups;
        return true;
    }
    // A stream's newest ticks: the frame's, never fewer than input_redundancy, at most 16 and past one as many as fit into `most` bytes.
    void add_group(const InputSlot& s, const Program& p, std::size_t most) {
        const std::size_t have = s.history.size();
        std::size_t n = std::min<std::size_t>({have, kMaxCommandEntries, std::max<std::size_t>({1, config.input_redundancy, steps_unsent})});
        if (command_groups < kMaxCommandGroups)
            while (n != 0 && !put_group(s, p, have - n, n, n == 1 ? kMaxCommandBytes : most)) --n;
    }
    // The groups the streams left go to the kept commands, the parts sent least often and of those the oldest ticks first: one of every
    // stream within the server's limit, further ones while the packet stays small.
    void add_kept() {
        for (std::size_t taken = 0; command_groups < kMaxCommandGroups;) {
            RunOn::Part* part = nullptr;
            for (RunOn::Part& p : run.parts)
                if (!p.there && p.packet != current && (part == nullptr || p.sent < part->sent)) part = &p;
            if (part == nullptr) return;
            const auto it = inputs.find(part->stream);
            const Program* p = it != inputs.end() && world.alive(it->second.entity) ? command_program(it->second.history.type()) : nullptr;
            std::size_t first = 0, n = 0;
            if (p != nullptr) {
                // what left the history, and the ticks that are over on the server, go no more
                const InputHistory& all = it->second.history;
                const auto over = [&](NetTick t) { return part->first.newer_than(t) || (newest_snapshot.valid() && !t.newer_than(newest_snapshot)); };
                while (first < all.size() && over(all[first].tick)) ++first;
                while (first + n < all.size() && n < kMaxCommandEntries && !all[first + n].tick.newer_than(part->last)) ++n;
            }
            if (n == 0) {
                part->there = true;
                continue;
            }
            if (!put_group(it->second, *p, first, n, taken < run.streams ? kMaxCommandBytes : kKeptFill)) return;
            ++taken;
            part->packet = current;
            ++part->sent;
            run.packets.emplace_back(current, static_cast<std::size_t>(part - run.parts.data()));
        }
    }

    void send_commands() {
        BitWriter& w = command_writer;
        w.clear();
        w.write(static_cast<std::uint8_t>(Msg::Commands), 8);
        w.varint(newest_snapshot.value);
        w.write(ack_mask, 32);
        w.varint(timeline);
        const double shown = drawn_view;
        w.varint(current.valid() && shown > 0 ? static_cast<std::uint64_t>(std::max(0.0, static_cast<double>(current.value) - shown)) : 0);
        const std::size_t n_nacks = std::min<std::size_t>(nacks.size(), 64);
        w.varint(n_nacks);
        for (std::size_t i = 0; i < n_nacks; ++i) w.varint(static_cast<std::uint32_t>(nacks[i]));
        nacks.clear();
        if (steps_unsent > kMaxCommandEntries) {
            stats.ticks_unsent += steps_unsent - kMaxCommandEntries;
            core::counter("net.repl.client.ticks_unsent", "net", steps_unsent - static_cast<std::uint32_t>(kMaxCommandEntries));
        }
        command_groups = 0;
        group_writer.clear();
        // a stream whose type has no command program (refused, chapter 27 "Default values") sends no group
        const auto goes = [&](const InputSlot& s) { return s.sampled && world.alive(s.entity) && !world.has<NetStandIn>(s.entity) ? command_program(s.history.type()) : nullptr; };
        std::size_t streams = 0, share = 0;
        for (const auto& [key, s] : inputs) streams += goes(s) != nullptr ? 1 : 0;
        streams = std::min(streams, kMaxCommandGroups);
        // each stream has its share of the packet and what the ones before it left
        for (const auto& [key, s] : inputs)
            if (const Program* p = goes(s); p != nullptr && share < streams) add_group(s, *p, kMaxCommandBytes * ++share / streams);
        if (!run.parts.empty()) add_kept();
        w.varint(command_groups);
        w.append(group_writer);
        send_bytes(kChannelSnapshot, w);
        last_commands.clear();
        w.copy_to(last_commands);
        ++stats.commands;
        stats.command_groups = static_cast<std::uint32_t>(command_groups);
    }

    // The newest server state of every predicted ghost, instead of a prediction.
    void show_server_states() {
        for (auto& [id, g] : ghosts)
            if (g.predicted && g.count != 0 && world.alive(g.entity)) restore_state(g, g.newest().image.data(), g.newest().enabled);
        bodies_moved = true;
    }
    void hold_prediction(bool on) {
        if (on == prediction_held) return;
        prediction_held = on;
        for (auto& [id, g] : ghosts) {
            if (!g.predicted || !world.alive(g.entity)) continue;
            const bool has = world.has<Simulated>(g.entity);
            if (on && has) world.remove(g.entity, ecs::type_id<Simulated>());
            else if (!on && !has) world.add(g.entity, ecs::type_id<Simulated>());
            g.checked = {};
        }
        recheck = recheck || !on;  // the first step after it replays the inputs from the newest server state
    }

    // --- prediction ---------------------------------------------------------------------------

    void record_prediction(NetTick t) {
        if (!config.predict) return;
        history.begin(t.value);
        for (const auto& [id, g] : ghosts) {
            if (!g.predicted || !world.alive(g.entity)) continue;
            record_state(g);
        }
    }

    void apply_server_fields(const GhostState& g, const Received& r) {
        const std::uint64_t mask = image_mask(r.image.data());
        for (std::uint32_t i = 0; i < g.type->count(); ++i) {
            const Program* p = g.type->programs[i];
            if ((mask >> i & 1u) == 0 || p == nullptr || p->prediction == Prediction::All) continue;
            const auto type = g.type->components[i];
            const auto* image = image_part(r.image.data(), i);
            const auto* live = static_cast<const std::uint8_t*>(world.get_read(g.entity, type));
            if (live == nullptr) continue;
            // Keep unchanged scalar fields off the ECS write path.
            for (const FieldOp& op : p->ops) {
                if (op.prediction == Prediction::All || !receives(op.send_to, g.audience)) continue;
                if (op.nested == nullptr && op.code != FieldCode::Entity &&
                    std::memcmp(live + op.offset, image + op.offset, static_cast<std::size_t>(op.count) * op.stride) == 0) continue;
                if (void* value = world.get(g.entity, type)) restore_server_fields(*p, image, value, this, g.audience);
                break;
            }
        }
    }

    void reconcile() {
        if (!config.predict || !synced || !current.valid()) return;
        // predicted spawns the server never made: gone once their tick is confirmed and the window has passed
        for (std::size_t i = 0; i < predicted_spawns.size();) {
            const PredictedSpawn& p = predicted_spawns[i];
            if (!world.alive(p.entity) || (newest_snapshot.valid() && newest_snapshot.since(p.tick) > static_cast<std::int32_t>(config.predicted_spawn_ticks))) {
                if (world.alive(p.entity)) ecs::destroy_subtree(world, p.entity);
                predicted_spawns[i] = predicted_spawns.back();
                predicted_spawns.pop_back();
                continue;
            }
            ++i;
        }
        if (prediction_held) { show_server_states(); return; }
        if (!fresh_snapshot && !recheck) return;
        JAGE_PROFILE_ZONE("net.repl.client.predict", "net");
        // each predicted ghost against the server's state at its own newest tick, once per new state
        NetTick from{};
        late.clear();
        // a replay starts from a tick the history holds and replays at most max_resimulation ticks
        const std::uint32_t window = std::min(config.max_resimulation + 1, history.capacity());
        bool skipped = false, checked = false;
        NetTick skipped_state{};
        for (auto& [id, g] : ghosts) {
            if (!g.predicted || g.count == 0 || !world.alive(g.entity)) continue;
            // an arrived body stands as it came until its first command: every state before that is the one that tick starts from
            const NetTick state = g.newest().tick, before = g.checked;
            const bool stands = g.starts.valid() && g.starts.newer_than(state);
            const NetTick t = stands ? NetTick{g.starts.value - 1} : state;
            if (!stands) g.starts = NetTick{};
            if (before.valid() && !state.newer_than(before)) continue;
            apply_server_fields(g, g.newest());
            if (!current.newer_than(t)) {
                skipped = true;
                if (!skipped_state.valid() || t.newer_than(skipped_state)) skipped_state = t;
                continue;
            }
            checked = true;
            g.checked = state;
            ++stats.predictions_checked;
            if (static_cast<std::uint32_t>(current.since(t)) > window) {
                scratch.clear();
                capture_ghost(*g.type, world, g.entity, scratch, this, nullptr, Capture::Replay);
                if (needs_correction(g, scratch.data(), world.enabled(g.entity), true)) late.push_back(id);
                continue;
            }
            // what the last state left is what stands there; no record of this client's says it
            const Received* stood = stands && before.valid() ? g.at(before) : nullptr;
            const auto mine = stood != nullptr ? std::span<const std::uint8_t>(stood->image) : history.find_bytes(t.value, g.entity);
            if (!needs_correction(g, mine.empty() ? nullptr : mine.data(), stood != nullptr ? stood->enabled : recorded_enabled(mine), false)) continue;
            if (!from.valid() || from.newer_than(t)) from = t;
        }
        recheck = skipped;
        // the frame's next steps are further ahead: only its last step that still is not counts
        note_ahead(skipped && steps_left <= 1, checked, skipped_state);
        if (!from.valid() && late.empty()) return;
        ++stats.corrections;
        core::counter("net.repl.client.corrections", "net", 1);
        before_rollback.clear();
        for (const auto& [id, g] : ghosts) {
            if (!g.predicted || !world.alive(g.entity)) continue;
            keep_pose(id, g.entity);
        }
        if (from.valid()) replay_from(from);
        // a state too old to replay from is the server's word all the same: a ghost that came to rest there would never be sent again
        for (const std::int32_t id : late)
            if (const auto it = ghosts.find(id); it != ghosts.end() && world.alive(it->second.entity)) restore_state(it->second, it->second.newest().image.data(), it->second.newest().enabled);
        bodies_moved = bodies_moved || !late.empty();
        fade_corrections();
    }

    // The cause of a predicted ghost's correction into its type's table; with the log on, a line (manual 27, "Correction attribution").
    bool needs_correction(GhostState& g, const std::uint8_t* mine, bool mine_enabled, bool late_state) {
        const Received& r = g.newest();
        GhostDifference d;
        if (mine == nullptr) d.cause = CorrectionCause::NoRecord;
        else if (mine_enabled != r.enabled) d.cause = CorrectionCause::Enabled;
        else if (!ghost_first_difference(*g.type, mine, r.image.data(), config.correction_epsilon, g.audience, d)) return false;
        ++stats.corrected_ghosts;
        count_correction(*g.type, d);
        if (config.correction_log || correction_log()) tell_correction(g, d, mine_enabled, late_state);
        return true;
    }

    void tell_correction(const GhostState& g, const GhostDifference& d, bool mine_enabled, bool late_state) {
        // at most correction_log_per_second lines a second of predicted ticks
        const std::uint32_t hz = server_hz != 0 ? server_hz : sim.clock().base_hz;
        if (!log_window.valid() || current.since(log_window) >= static_cast<std::int32_t>(std::max<std::uint32_t>(hz, 1)) || current.since(log_window) < 0) {
            log_window = current;
            log_lines = 0;
        }
        if (log_lines >= config.correction_log_per_second) {
            ++stats.correction_lines_dropped;
            ++log_left_out;
            return;
        }
        ++log_lines;
        ++stats.correction_lines;
        const Received& r = g.newest();
        std::string line = "correction at tick " + std::to_string(r.tick.value) + " (predicted " + std::to_string(current.value) + "): ghost " + std::to_string(g.id) + " " + g.type->name + ", ";
        std::string component, field;
        double step = 0;
        if (const std::uint32_t slot = correction_slot(*g.type, d); slot != UINT32_MAX) (void)correction_slot_name(*g.type, slot, component, field, step);
        switch (d.cause) {
            case CorrectionCause::NoRecord: line += "no prediction recorded at the tick"; break;
            case CorrectionCause::Enabled:
                line += std::string("the enable bit predicted ") + (mine_enabled ? "on" : "off") + " confirmed " + (r.enabled ? "on" : "off");
                break;
            case CorrectionCause::Components: line += "the components present differ"; break;
            case CorrectionCause::ComponentEnabled: line += component + " enable bit differs"; break;
            case CorrectionCause::Field: {
                line += component + "." + field;
                if (d.field.op != nullptr && d.field.op->count > 1) line += " element " + std::to_string(d.field.element);
                line += " predicted ";
                append_value(line, d.field, false);
                line += " confirmed ";
                append_value(line, d.field, true);
                char numbers[128] = {};
                if (d.field.numeric && step > 0) std::snprintf(numbers, sizeof numbers, " (difference %.9g, %.3g steps of %.9g)", d.field.gap, d.field.steps, step);
                else if (d.field.numeric) std::snprintf(numbers, sizeof numbers, " (difference %.9g, not quantised)", d.field.gap);
                line += numbers;
                if (d.field.near_step) line += ": near the step, a value off the grid";
                else line += ": a misprediction";
                break;
            }
            case CorrectionCause::None: line += "no field found apart"; break;
        }
        if (late_state) line += "; the state is older than any replay and taken as it is";
        if (log_left_out != 0) {
            line += " (" + std::to_string(log_left_out) + " lines left out before this one)";
            log_left_out = 0;
        }
        core::emit(core::Severity::Info, "replication", line);
    }

    // The newest record of `e` before tick `t`: a replay that starts in ticks a frame skipped finds a ghost the server sent no state of there.
    [[nodiscard]] std::span<const std::uint8_t> record_before(NetTick t, ecs::Entity e) const {
        const std::uint64_t oldest = history.oldest();
        for (std::uint64_t key = t.value; key > oldest && key > 1;) {
            --key;
            if (const std::span<const std::uint8_t> r = history.find_bytes(key, e); !r.empty()) return r;
        }
        return {};
    }

    // A stalled frame in or right before this step: either a long gap at count_steps or a step held past the frame step budget.
    [[nodiscard]] FrameStall active_stall(std::int64_t now) const noexcept {
        const std::uint32_t cap = std::max<std::uint32_t>(1, world.get_read<NetTickRate>(singleton)->max_steps_per_frame);
        const std::int64_t tick_ns = 1'000'000'000 / std::max<std::uint32_t>(1, sim.clock().base_hz);
        const std::int64_t cap_ns = static_cast<std::int64_t>(std::min<std::uint32_t>(cap, 1000)) * tick_ns;
        const std::int64_t step_stall_ns = std::max<std::int64_t>(tick_ns, std::min<std::int64_t>(cap_ns, 50'000'000));
        const std::int64_t window_ns = std::max<std::int64_t>(4 * tick_ns, 250'000'000);
        FrameStall best{};
        if (recent_stall.at >= 0 && step_frame_seq >= recent_stall.step_frame && step_frame_seq - recent_stall.step_frame <= 1 && now >= recent_stall.at && now - recent_stall.at <= window_ns) best = recent_stall;
        if (in_frame && frame_start_ns >= 0 && now > frame_start_ns) {
            const std::int64_t elapsed_ns = now - frame_start_ns;
            if (elapsed_ns > step_stall_ns && (best.at < 0 || elapsed_ns > best.length_ns)) {
                const std::uint32_t extra = static_cast<std::uint32_t>(std::min<std::int64_t>(elapsed_ns / tick_ns, std::numeric_limits<std::uint32_t>::max()));
                best = FrameStall{now, elapsed_ns, std::max(frame_owed, frame_took) + extra, frame_took, step_frame_seq};
            }
        }
        return best;
    }

    // The clock against the predicted ghosts' new states: each receive that left one unchecked is counted, a stall and a fault each told once.
    void note_ahead(bool skipped, bool checked, NetTick state) {
        const std::int64_t now = now_or(clock);
        if (skipped) {
            ++stats.reconcile_skipped;
            core::counter("net.repl.client.reconcile_skipped", "net", 1);
            if (not_ahead_since < 0) {
                not_ahead_since = now;
                not_ahead_tick = current;
                not_ahead_state = state;
                not_ahead_stall = active_stall(now);
                not_ahead_reported = false;
            }
        }
        const bool over = checked && !skipped;
        if (not_ahead_since >= 0 && !not_ahead_reported && (over || now - not_ahead_since >= 1'000'000'000)) {
            const bool stall = over && not_ahead_stall.at >= 0;
            bool& told = stall ? not_ahead_stall_told : not_ahead_told;
            if (!told) {
                const long long ms = (now - not_ahead_since) / 1'000'000;
                std::string line = "the client's tick " + std::to_string(not_ahead_tick.value) + " was not ahead of its predicted ghosts' server state of tick " +
                                   std::to_string(not_ahead_state.value) + ": their reconciliation stood for " + std::to_string(ms) + " ms";
                if (stall) {
                    const long long frame_ms = not_ahead_stall.length_ns / 1'000'000;
                    line += " after a frame of " + std::to_string(frame_ms) + " ms that owed " + std::to_string(not_ahead_stall.owed) +
                            (not_ahead_stall.owed == 1 ? " step" : " steps") + " and took " + std::to_string(not_ahead_stall.took) + " (a stall of this process)";
                } else if (!over) {
                    line += " and still does";
                }
                core::emit(core::Severity::Warning, "replication", line);
                told = true;
            }
            not_ahead_reported = true;
        }
        if (over) {
            not_ahead_since = -1;
            not_ahead_stall = {};
            not_ahead_reported = false;
        }
    }

    // A ghost's state of tick t; of an arrived body its newest at the tick before its first command.
    [[nodiscard]] static const Received* state_at(const GhostState& g, NetTick t) noexcept {
        if (g.count != 0 && g.starts.valid() && t.value + 1 == g.starts.value) return &g.newest();
        return g.at(t);
    }

    void replay_from(NetTick from) {
        // a stand-in is no server's to correct: it takes no part in a replay
        std::vector<ecs::Entity> aside;
        for (const auto& [id, g] : ghosts)
            if (id < 0 && world.alive(g.entity) && world.has<Simulated>(g.entity)) aside.push_back(g.entity);
        for (const ecs::Entity e : aside) world.remove(e, ecs::type_id<Simulated>());
        // back to the oldest mismatch: each ghost as the server had it then, else as this client predicted it then
        for (auto& [id, g] : ghosts) {
            if (!g.predicted || g.count == 0 || !world.alive(g.entity)) continue;
            const Received* r = g.at_or_before(from);
            if (const Received* here = state_at(g, from)) {
                r = here;
                restore_state(g, r->image.data(), r->enabled);
                continue;
            }
            auto mine = history.find_bytes(from.value, g.entity);
            if (mine.empty()) mine = record_before(from, g.entity);
            if (!mine.empty()) restore_state(g, mine.data(), recorded_enabled(mine));
            // The prediction record may predate receipt of the last server fields at this tick.
            if (r != nullptr) apply_server_fields(g, *r);
        }
        // spawns predicted after it come again from the replay, if they are still predicted
        for (std::size_t i = 0; i < predicted_spawns.size();) {
            if (predicted_spawns[i].tick.newer_than(from)) {
                if (world.alive(predicted_spawns[i].entity)) ecs::destroy_subtree(world, predicted_spawns[i].entity);
                predicted_spawns[i] = predicted_spawns.back();
                predicted_spawns.pop_back();
                continue;
            }
            ++i;
        }
        NetTime* time = world.get<NetTime>(singleton);
        const std::uint64_t step = sim.step() + 1;  // the step about to run simulates `current`
        collect_movers(true);
        for (std::uint32_t t = from.value + 1; t != current.value; ++t) {
            time->server_tick = NetTick{t};
            time->resimulating = 1;
            apply_inputs(NetTick{t});
            const std::uint64_t k = step - (current.value - t);
            // the replay's queries see every body where this tick starts: the restored predicted ones and the carriers
            pose_carriers(NetTick{t});
            if (!movers.empty()) physics::pose_bodies(world, movers);
            bodies_moved = true;
            sim.predict(k == 0 ? 1 : k);
            // a ghost with a server state of this tick takes it, the others keep the replay's, their Transform derived as at a step's end
            for (auto& [id, g] : ghosts) {
                if (!g.predicted || !world.alive(g.entity)) continue;
                if (const Received* r = state_at(g, NetTick{t})) restore_state(g, r->image.data(), r->enabled);
                else if (g.type->world_position >= 0) scene::lead_transform(world, g.entity);
            }
            for (const PredictedSpawn& p : predicted_spawns)
                if (world.alive(p.entity)) scene::lead_transform(world, p.entity);
            record_prediction(NetTick{t});
            ++stats.resimulated_ticks;
        }
        time->server_tick = current;
        time->resimulating = 0;
        for (const ecs::Entity e : aside) world.add(e, ecs::type_id<Simulated>());
    }

    // A snapshot of tick t arrived: the newest, or one of the 32 before it the acknowledgement mask holds.
    [[nodiscard]] bool snapshot_arrived(NetTick t) const noexcept {
        if (!newest_snapshot.valid() || t.newer_than(newest_snapshot)) return false;
        const auto back = static_cast<std::uint32_t>(newest_snapshot.since(t));
        return back == 0 || (back <= 32 && (ack_mask >> (back - 1) & 1u) != 0);
    }

    [[nodiscard]] static PosePart pose_part(const GhostType& t) noexcept {
        return {static_cast<std::uint32_t>(t.world_position >= 0 ? t.world_position : t.transform), t.world_position >= 0};
    }
    // A state's pose as a Transform relative to the origin; a WorldPosition leaves `out`'s scale.
    [[nodiscard]] bool image_pose(const Received& r, PosePart part, scene::Transform& out) const noexcept {
        if ((image_mask(r.image.data()) >> part.index & 1u) == 0) return false;
        const std::uint8_t* from = image_part(r.image.data(), part.index);
        if (!part.world) {
            std::memcpy(&out, from, sizeof out);
            return true;
        }
        if (!places_world()) return false;
        scene::WorldPosition wp{};
        std::memcpy(&wp, from, sizeof wp);
        set_local(wp, out);
        return true;
    }

    // The states a carrier's pose `past` of a tick after tick k is made of: one, a blend of the two around it, or a run ahead of the newest two by
    // their motion. A snapshot that arrived without it says it stood (only changed ghosts are sent): after the newest state it holds, before it the older pose stood.
    struct CarrierAt {
        const Received* base = nullptr;
        const Received* other = nullptr;  // none: the base alone
        bool ahead = false;
        double way = 0, span = 1;         // ticks from the base, of the ticks between the two
    };
    [[nodiscard]] CarrierAt carrier_at(const GhostState& g, NetTick k, double past) const {
        CarrierAt at;
        const Received* b = nullptr;
        const Received* older = nullptr;
        for (std::uint32_t i = 0; i < g.count; ++i) {
            const Received& r = g.back(i);
            if (r.tick.newer_than(k)) b = &r;
            else if (at.base == nullptr) at.base = &r;
            else {
                older = &r;
                break;
            }
        }
        if (at.base == nullptr) std::swap(at.base, b);
        if (at.base == nullptr || (!k.newer_than(at.base->tick) && past <= 0)) return at;
        const Received& a = *at.base;
        at.way = static_cast<double>(k.since(a.tick)) + past;
        if (b != nullptr) {
            at.other = b;
            at.span = static_cast<double>(b->tick.since(a.tick));
        } else if (older != nullptr && !newest_snapshot.newer_than(a.tick)) {
            NetTick moved_from = older->tick;
            const NetTick last_before = NetTick{a.tick.value - 1};
            for (NetTick t = last_before; t.newer_than(older->tick) && a.tick.since(t) <= 32; t = NetTick{t.value - 1})
                if (snapshot_arrived(t)) {
                    moved_from = t;
                    break;
                }
            at.other = older;
            at.ahead = true;
            at.way = std::min<double>(at.way, config.max_resimulation);
            at.span = static_cast<double>(a.tick.since(moved_from));
        }
        return at;
    }

    // A carrier at the end of tick k in world coordinates, for the bodies it carries.
    const Received* carrier_world_pose(const GhostState& g, NetTick k, scene::WorldPosition& out) const {
        const CarrierAt at = carrier_at(g, k, 0);
        if (at.base == nullptr || !detail::image_world_pose(*g.type, at.base->image.data(), out.ecef, out.rotation)) return nullptr;
        schema::Vec3d other_p{};
        schema::Quatd other_r{};
        if (at.other == nullptr || !detail::image_world_pose(*g.type, at.other->image.data(), other_p, other_r)) return at.base;
        const double f = at.way / at.span;
        if (!at.ahead) {
            blend_world_pose(out.ecef, out.rotation, other_p, other_r, f);
            return at.base;
        }
        out.ecef = {out.ecef.x + (out.ecef.x - other_p.x) * f, out.ecef.y + (out.ecef.y - other_p.y) * f, out.ecef.z + (out.ecef.z - other_p.z) * f};
        const schema::Quatd turn = quat_mul(out.rotation, quat_conj(other_r));
        out.rotation = normalize_quatd(quat_mul(quat_with_angle(turn, quat_angle(turn) * f), out.rotation));
        return at.base;
    }

    // The same pose as a Transform relative to the origin, for what is drawn.
    const Received* carrier_pose(const GhostState& g, NetTick k, scene::Transform& out, double past = 0) const {
        if (!g.type->posed()) return nullptr;
        const PosePart part = pose_part(*g.type);
        const CarrierAt at = carrier_at(g, k, past);
        if (at.base == nullptr || !image_pose(*at.base, part, out)) return nullptr;
        scene::Transform other{};
        if (at.other == nullptr || !image_pose(*at.other, part, other)) return at.base;
        if (!at.ahead) {
            blend_pose(out, other, static_cast<float>(at.way) / static_cast<float>(at.span));
            return at.base;
        }
        const auto f = static_cast<float>(at.way / at.span);
        out.position = {out.position.x + (out.position.x - other.position.x) * f, out.position.y + (out.position.y - other.position.y) * f,
                        out.position.z + (out.position.z - other.position.z) * f};
        const schema::Quat turn = quat_mul(out.rotation, quat_conj(other.rotation));
        out.rotation = quat_mul(quat_with_angle(turn, quat_angle(turn) * f), out.rotation);
        return at.base;
    }

    // The entities whose bodies follow a pose change without a sync: the carriers, and with `predicted` the predicted ghosts with a body.
    void collect_movers(bool predicted) {
        movers.clear();
        for (const std::int32_t id : carriers)
            if (const auto it = ghosts.find(id); it != ghosts.end() && world.alive(it->second.entity)) movers.push_back(it->second.entity);
        if (!predicted) return;
        for (const auto& [id, g] : ghosts)
            if (g.predicted && world.alive(g.entity) && (world.has<physics::RigidBody>(g.entity) || world.has<physics::Collider>(g.entity))) movers.push_back(g.entity);
    }

    // A rider at a carrier's drawn pose composed with where it was on it at its interpolated states. The server's tick t carried it by
    // the carrier's pose at the end of t - 1, so that pose is the frame of its state of t.
    bool pose_on(std::int32_t carrier, const Rider& r, scene::Transform& out) const {
        const auto c = ghosts.find(carrier);
        return c != ghosts.end() && c->second.carrier && world.alive(c->second.entity) && ride(c->second, *r.a, r.b, r.f, r.part, out);
    }

    // Each rider in its carrier's frame. A change of frame (boarding, a landing beside the carrier) is a step of the carrier's speed
    // times the interpolation's lag: it goes into the fading offset.
    void draw_riders() {
        for (const Rider& r : riders) {
            GhostState& g = *r.ghost;
            scene::Transform* tr = world.alive(g.entity) ? world.get<scene::Transform>(g.entity) : nullptr;
            if (tr == nullptr) continue;
            scene::Transform now = *tr, before = *tr;
            const std::int32_t frame = r.carrier != 0 && pose_on(r.carrier, r, now) ? r.carrier : 0;
            if (g.frame >= 0 && frame != g.frame && (g.frame == 0 || pose_on(g.frame, r, before)))
                g.handed = fade_over(g, before.position, before.rotation, now.position, now.rotation, config.teleport_distance);
            g.frame = frame;
            if (frame == 0) continue;
            tr->position = now.position;
            tr->rotation = now.rotation;
            place_world(g.entity);
        }
    }
    // A rider's pose at its carrier's Transform, from where it stood on the carrier at its states a and b.
    bool ride(const GhostState& c, const Received& a, const Received* b, float f, PosePart part, scene::Transform& out) const {
        const scene::Transform* drawn = world.get_read<scene::Transform>(c.entity);
        if (drawn == nullptr) return false;
        const auto on_deck = [&](const Received& s, scene::Transform& on) {
            scene::Transform deck{}, rider{};
            if (carrier_pose(c, NetTick{s.tick.value - 1}, deck) == nullptr || !image_pose(s, part, rider)) return false;
            on = seen_from(deck, rider);
            return true;
        };
        scene::Transform on{}, later{};
        if (!on_deck(a, on)) return false;
        if (b != nullptr && f > 0 && on_deck(*b, later)) blend_pose(on, later, f);
        on = placed_on(*drawn, on);
        out.position = on.position;
        out.rotation = on.rotation;
        return true;
    }

    // Each carrier at the end of tick t - 1, the pose the server's tick t carries by (its body stands there until physics.step).
    void pose_carriers(NetTick t) {
        if (carriers.empty()) return;
        const NetTick k{t.value - 1};
        for (const std::int32_t id : carriers) {
            const auto it = ghosts.find(id);
            if (it == ghosts.end() || !world.alive(it->second.entity)) continue;
            GhostState& g = it->second;
            if (g.type->world_position >= 0) {
                scene::WorldPosition wp{};
                const Received* base = carrier_world_pose(g, k, wp);
                if (base == nullptr) continue;
                restore_ghost(*g.type, base->image.data(), world, g.entity, this, g.audience);
                apply_server_enabled(g, base->enabled);
                if (scene::WorldPosition* dst = world.get<scene::WorldPosition>(g.entity)) *dst = wp;
                sync_entity_transform(g.entity);
                continue;
            }
            scene::Transform pose{};
            const Received* base = carrier_pose(g, k, pose);
            if (base == nullptr) continue;
            restore_ghost(*g.type, base->image.data(), world, g.entity, this, g.audience);
            apply_server_enabled(g, base->enabled);
            if (scene::Transform* tr = world.get<scene::Transform>(g.entity)) {
                tr->position = pose.position;
                tr->rotation = pose.rotation;
            }
        }
    }

    void keep_pose(std::int32_t id, ecs::Entity e) { keep_pose(id, e, before_rollback); }
    void keep_pose(std::int32_t id, ecs::Entity e, std::vector<RollbackPose>& into) {
        const scene::WorldPosition* wp = world.get_read<scene::WorldPosition>(e);
        const scene::Transform* tr = world.get_read<scene::Transform>(e);
        if (wp != nullptr || tr != nullptr) into.push_back(RollbackPose{id, wp != nullptr, wp != nullptr ? *wp : scene::WorldPosition{}, tr != nullptr ? *tr : scene::Transform{}});
    }

    // The jump each correction made becomes an offset the presented pose fades out, so the drawn body does not move at the correction.
    void fade_corrections() {
        fade_jumps(before_rollback, static_cast<double>(config.correction_snap), false);
        before_rollback.clear();
    }

    // A body this client no longer predicts goes back to its interpolated pose, the whole lag at its speed: `handed` lets it be drawn.
    void fade_given_up() {
        fade_jumps(given_up, config.teleport_distance > 0 ? static_cast<double>(config.teleport_distance) : std::numeric_limits<double>::infinity(), true);
        given_up.clear();
    }

    void fade_jumps(const std::vector<RollbackPose>& from, double most, bool handed) {
        const scene::SceneOrigin* o = scene::find_scene_origin(world);
        for (const RollbackPose& old : from) {
            const auto it = ghosts.find(old.id);
            if (it == ghosts.end() || !world.alive(it->second.entity)) continue;
            GhostState& g = it->second;
            schema::Vec3 jump{};
            double jump_m = 0;
            schema::Quat old_rot{}, new_rot{};
            bool rot_same = false;
            if (old.has_world) {
                const scene::WorldPosition* wp = world.get_read<scene::WorldPosition>(g.entity);
                if (wp == nullptr) continue;
                const core::Vec3d dw{old.world_pos.ecef.x - wp->ecef.x, old.world_pos.ecef.y - wp->ecef.y, old.world_pos.ecef.z - wp->ecef.z};
                jump = world_delta_to_local(o, dw);
                jump_m = length(dw);
                rot_same = old.world_pos.rotation.x == wp->rotation.x && old.world_pos.rotation.y == wp->rotation.y &&
                           old.world_pos.rotation.z == wp->rotation.z && old.world_pos.rotation.w == wp->rotation.w;
                old_rot = o != nullptr ? scene::to_local_rotation(*o, old.world_pos) : to_quatf(old.world_pos.rotation);
                new_rot = o != nullptr ? scene::to_local_rotation(*o, *wp) : to_quatf(wp->rotation);
            } else {
                const scene::Transform* tr = world.get_read<scene::Transform>(g.entity);
                if (tr == nullptr) continue;
                jump = {old.transform.position.x - tr->position.x, old.transform.position.y - tr->position.y, old.transform.position.z - tr->position.z};
                jump_m = length(jump);
                rot_same = old.transform.rotation.x == tr->rotation.x && old.transform.rotation.y == tr->rotation.y &&
                           old.transform.rotation.z == tr->rotation.z && old.transform.rotation.w == tr->rotation.w;
                old_rot = old.transform.rotation;
                new_rot = tr->rotation;
            }
            if (!handed) stats.correction_max = std::max(stats.correction_max, jump_m);
            if (jump_m == 0 && rot_same) continue;
            const schema::Vec3 p{g.fade_position.x + jump.x, g.fade_position.y + jump.y, g.fade_position.z + jump.z};
            const double p_m = length(p);
            if (config.correction_fade <= 0 || p_m > most) {
                g.fade_position = {};
                g.fade_rotation = {};
                if (g.fading) {
                    g.fading = false;
                    forget_fading(old.id);
                }
                if (!handed) ++stats.correction_snaps;
                continue;
            }
            g.handed = g.handed || handed;
            g.fade_position = p;
            g.fade_rotation = quat_mul(quat_mul(g.fade_rotation, old_rot), quat_conj(new_rot));
            if (!g.fading) {
                g.fading = true;
                forget_fading(old.id);
                fading.push_back(old.id);
            }
        }
    }

    void present_begin(double dt) {
        JAGE_PROFILE_ZONE("net.repl.client.present", "net");
        present_end();
        const std::int64_t t0 = platform::monotonic_ns();
        // a frame of no time (a paused clock) draws what the frame before drew
        dt = std::max(0.0, dt);
        draw_between(dt);
        if (!fading.empty()) draw_fading(dt);
        draw_beside();
        for (const Presented& p : presented) compose_presented(p);
        ++stats.draw_frames;
        stats.draw_ns += static_cast<std::uint64_t>(platform::monotonic_ns() - t0);
    }

    void draw_fading(double dt) {
        const std::int64_t t0 = platform::monotonic_ns();
        const double keep = core::detmath::exp(-dt / std::max(1e-6, static_cast<double>(config.correction_fade)));
        for (std::size_t i = 0; i < fading.size();) {
            const auto it = ghosts.find(fading[i]);
            const bool drawn = it != ghosts.end() && world.alive(it->second.entity) && (it->second.predicted || it->second.handed || world.has<NetExtrapolation>(it->second.entity));
            scene::Transform* tr = drawn ? world.get<scene::Transform>(it->second.entity) : nullptr;
            if (tr == nullptr) {
                if (it != ghosts.end()) {
                    it->second.fading = false;
                    it->second.fade_position = {};
                    it->second.fade_rotation = {};
                }
                fading[i] = fading.back();
                fading.pop_back();
                continue;
            }
            GhostState& g = it->second;
            // the offset shrinks by its time constant, but never faster than the stated speeds
            const schema::Vec3 o = g.fade_position;
            const double len = length(o);
            const double step = std::min(len * (1 - keep), static_cast<double>(config.correction_speed) * dt);
            const double scale = len <= 0 || len - step < 1e-5 ? 0 : (len - step) / len;
            g.fade_position = {static_cast<float>(static_cast<double>(o.x) * scale), static_cast<float>(static_cast<double>(o.y) * scale), static_cast<float>(static_cast<double>(o.z) * scale)};
            stats.presented_step_max = std::max(stats.presented_step_max, len * (1 - scale));
            const auto angle = static_cast<double>(quat_angle(g.fade_rotation));
            const double turn = std::min(angle * (1 - keep), static_cast<double>(config.correction_turn) * 0.017453292519943295 * dt);
            g.fade_rotation = angle - turn < 1e-5 ? schema::Quat{} : quat_with_angle(g.fade_rotation, static_cast<float>(angle - turn));
            const auto drawn_already = std::find_if(presented.begin(), presented.end(), [&](const Presented& q) { return q.entity == g.entity; });
            Presented& p = drawn_already != presented.end() ? *drawn_already : present_over(g.entity, g.id, *tr);
            tr->position = {tr->position.x + g.fade_position.x, tr->position.y + g.fade_position.y, tr->position.z + g.fade_position.z};
            tr->rotation = quat_mul(g.fade_rotation, tr->rotation);
            p.drawn = *tr;
            if (scale == 0 && quat_angle(g.fade_rotation) == 0) {
                g.fading = false;
                fading[i] = fading.back();
                fading.pop_back();
                continue;
            }
            ++i;
        }
        ++stats.fade_frames;
        stats.fade_ns += static_cast<std::uint64_t>(platform::monotonic_ns() - t0);
    }

    // Notes a ghost's simulated pose and matrices before the frame draws it elsewhere.
    Presented& present_over(ecs::Entity e, std::int32_t id, const scene::Transform& simulated) {
        Presented& p = presented.emplace_back();
        p.entity = e;
        p.id = id;
        p.simulated = p.drawn = simulated;
        p.matrices = presented_matrices.size();
        save_matrices(e);
        p.matrices_end = presented_matrices.size();
        return p;
    }
    // Writes nothing for a ghost that stands where the step left it.
    void draw_at(ecs::Entity e, std::int32_t id, const scene::Transform& simulated, const scene::Transform& pose) {
        if (same_pose(simulated, pose)) return;
        present_over(e, id, simulated).drawn = pose;
        *world.get<scene::Transform>(e) = pose;
    }

    [[nodiscard]] bool draws_between() const noexcept { return config.draw_between_steps && config.predict; }

    // The carrier a ghost's motor stands on or is in the air off, 0 for none.
    [[nodiscard]] std::int32_t deck_of(ecs::Entity e) const {
        if (carriers.empty()) return 0;
        const physics::CharacterMotor* m = world.get_read<physics::CharacterMotor>(e);
        const std::uint64_t on = m == nullptr ? 0 : m->ground.id != 0 ? m->ground.id : m->carrier.id;
        if (on == 0) return 0;
        const auto it = id_of_entity.find(on);
        if (it == id_of_entity.end()) return 0;
        const auto c = ghosts.find(it->second);
        return c != ghosts.end() && c->second.carrier && world.alive(c->second.entity) ? it->second : 0;
    }

    // The poses the step about to run starts from, after the reconcile: a correction is no motion.
    void note_poses() {
        if (!draws_between() || !counting() || !current.valid()) return;
        const auto note = [&](ecs::Entity e, DrawnPose& d, bool predicted) {
            const scene::Transform* t = world.alive(e) ? world.get_read<scene::Transform>(e) : nullptr;
            if (t == nullptr) return;
            (predicted ? d.before : d.written) = *t;
            d.step = step_serial;
            d.deck = predicted ? deck_of(e) : 0;
            d.seen = d.by_step = false;
        };
        for (auto& [id, g] : ghosts)
            if (!g.carrier && g.type->posed()) note(g.entity, g.pose, g.predicted);
        for (PredictedSpawn& p : predicted_spawns) note(p.entity, p.pose, true);
        gather_beside();
        std::size_t own = 0;
        for (const Beside& b : beside) {
            if (b.ghost != 0) continue;
            note(b.entity, beside_poses[b.entity.id()], true);
            ++own;
        }
        if (beside_poses.size() > own) std::erase_if(beside_poses, [&](const auto& p) { return p.second.step != step_serial; });
    }

    void gather_beside() {
        beside.clear();
        beside_query->each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i) beside.push_back({v.entities()[i], v.get_read<DrawnBetweenSteps>()[i].ghost.id});
        });
    }

    // After the ghosts and their fades: an entity that names a ghost by that ghost's drawn offset, any other between its own last two steps.
    void draw_beside() {
        if (drawn_part < 0) return;
        gather_beside();
        if (beside.empty()) return;
        drawn_by_entity.clear();
        for (std::size_t i = 0; i < presented.size(); ++i) drawn_by_entity.emplace_back(presented[i].entity.id(), i);
        std::sort(drawn_by_entity.begin(), drawn_by_entity.end());
        for (const Beside& b : beside) {
            const scene::Transform now = *world.get_read<scene::Transform>(b.entity);
            if (b.ghost != 0) {
                const auto g = std::lower_bound(drawn_by_entity.begin(), drawn_by_entity.end(), std::pair{b.ghost, std::size_t{0}});
                if (g == drawn_by_entity.end() || g->first != b.ghost) continue;
                draw_at(b.entity, 0, now, placed_on(presented[g->second].drawn, seen_from(presented[g->second].simulated, now)));
                continue;
            }
            const auto d = beside_poses.find(b.entity.id());
            if (d == beside_poses.end() || stands(d->second, now, step_serial, true, static_cast<double>(config.teleport_distance))) continue;
            draw_at(b.entity, 0, now, between_steps(d->second, b.entity, static_cast<float>(drawn_part)));
        }
    }

    // The origin moves inside a step: what the step began with and the fading offsets go into its new frame.
    void follow_origin() {
        if (!origin_watch.moved()) return;
        // a child's Transform is its parent's to move
        const auto child = [&](ecs::Entity e) { return world.alive(e) && world.has<ecs::Parent>(e); };
        const auto map = [&](ecs::Entity e, DrawnPose& d) {
            for (scene::Transform* t : {&d.before, &d.after, &d.written}) {
                t->position = origin_watch.map(t->position);
                t->rotation = origin_watch.map_rotation(t->rotation);
            }
            // the origin system wrote this pose from doubles: the two differ in their last bits
            const scene::Transform* now = world.alive(e) ? world.get_read<scene::Transform>(e) : nullptr;
            if (now != nullptr && way_between(now->position, d.written.position) < 1e-3 + 1e-6 * length(now->position) && quat_angle(quat_mul(now->rotation, quat_conj(d.written.rotation))) < 1e-4f) d.written = *now;
        };
        const schema::Quat turn = origin_watch.map_rotation(schema::Quat{});
        for (auto& [id, g] : ghosts) {
            if (child(g.entity)) continue;
            map(g.entity, g.pose);
            g.fade_position = origin_watch.map_direction(g.fade_position);
            g.fade_rotation = quat_mul(quat_mul(turn, g.fade_rotation), quat_conj(turn));
        }
        for (PredictedSpawn& p : predicted_spawns)
            if (!child(p.entity)) map(p.entity, p.pose);
    }

    // The pose after the step, read once; a pose written since stands undrawn until the next step.
    [[nodiscard]] static bool stands(DrawnPose& d, const scene::Transform& now, std::uint32_t serial, bool predicted, double reach) noexcept {
        if (d.seen) {
            if (same_pose(now, d.after)) return false;
            d.before = d.after = now;
            d.jumped = false;
            d.deck = 0;
            d.by_step = true;
            return true;
        }
        d.seen = true;
        d.after = now;
        d.by_step = predicted || !same_pose(now, d.written);
        d.jumped = false;
        if (d.step != serial) {
            d.before = now;
            return false;
        }
        // a jump is a way longer than the body's own pace covers, by more than the fixed distance
        const double way = way_between(d.before.position, d.after.position), most = reach + std::max(d.pace, 0.0);
        d.jumped = reach > 0 && way > most;
        d.pace = d.pace < 0 ? way : std::min(way, most);
        return false;
    }

    // Between a body's last two simulated poses, on a carrier in the carrier's frame.
    [[nodiscard]] scene::Transform between_steps(const DrawnPose& d, ecs::Entity e, float f) const {
        if (f >= 1) return d.after;
        const std::int32_t deck = d.deck != 0 && deck_of(e) == d.deck ? d.deck : 0;
        if (deck != 0) {
            const GhostState& c = ghosts.at(deck);
            const scene::Transform* drawn = world.get_read<scene::Transform>(c.entity);
            scene::Transform from{}, to{};
            if (drawn != nullptr && carrier_pose(c, NetTick{current.value - 2}, from) != nullptr && carrier_pose(c, NetTick{current.value - 1}, to) != nullptr) {
                if (same_pose(d.before, d.after) && same_pose(from, to)) return d.after;
                scene::Transform on = seen_from(from, d.before);
                const scene::Transform on_after = seen_from(to, d.after);
                if (d.jumped) on = on_after;
                else if (!same_pose(on, on_after)) blend_pose(on, on_after, f);
                on.scale = d.after.scale;
                return placed_on(*drawn, on);
            }
        }
        if (d.jumped || same_pose(d.before, d.after)) return d.after;
        scene::Transform pose = d.before;
        blend_pose(pose, d.after, f);
        pose.scale = d.after.scale;
        return pose;
    }

    // An interpolated ghost's pose at tick `at` by the step's rule (interpolate_ghosts), its Transform alone.
    void view_pose(const GhostState& g, double at, scene::Transform& pose) {
        const PosePart from = pose_part(*g.type);
        const std::uint32_t part = from.index;
        const Program* program = g.type->programs[part];
        if (program == nullptr || (from.world && !places_world())) return;
        const Received *a = nullptr, *b = nullptr;
        around(g, at, a, b);
        // the next step applies this state's enable bit: the pose before it holds until then
        if (a->enabled != g.server_enabled) return;
        const NetExtrapolation* x = world.get_read<NetExtrapolation>(g.entity);
        const std::uint32_t cap = x != nullptr ? x->max_ticks : 0;
        const auto has = [&](const Received& r) { return (image_mask(r.image.data()) >> part & 1u) != 0; };
        const std::uint8_t* image = nullptr;
        float f = 0;
        if (b == nullptr || b->enabled != a->enabled) {
            const Received& n = g.back(0);
            const double ahead = std::min(at - static_cast<double>(n.tick.value), static_cast<double>(cap));
            if (b == nullptr && cap > 0 && g.count >= 2 && ahead > 0 && pace(g, g.back(1), n, cap) && has(g.back(1)) && has(n)) {
                const double base = static_cast<double>(n.tick.since(g.back(1).tick));
                extrapolate(*program, image_part(g.back(1).image.data(), part), image_part(n.image.data(), part), static_cast<float>((base + ahead) / base), drawn_image);
                image = drawn_image.data();
                a = &n;
            }
            b = nullptr;
        } else {
            const double span = static_cast<double>(b->tick.value) - static_cast<double>(a->tick.value);
            f = span > 0 ? static_cast<float>(std::clamp((at - static_cast<double>(a->tick.value)) / span, 0.0, 1.0)) : 1.0f;
            if (has(*a) && has(*b)) {
                interpolate(*program, image_part(a->image.data(), part), image_part(b->image.data(), part), f, pair_limit(g, *a, *b, cap), drawn_image);
                image = drawn_image.data();
            }
        }
        if (image == nullptr && has(*a)) image = image_part(a->image.data(), part);
        if (image == nullptr) return;
        if (from.world) {
            scene::WorldPosition wp{};
            restore(*program, image, &wp, this, g.audience);
            set_local(wp, pose);
        } else {
            restore(*program, image, &pose, this, g.audience);
        }
        // in the frame its last step drew it in
        if (g.frame > 0) (void)pose_on(g.frame, Rider{g.frame, nullptr, a, b, f, from}, pose);
    }

    // Every ghost at the frame's own time: predicted ones between their last two steps, the others where the view stands.
    void draw_between(double dt) {
        drawn_part = -1;
        if (!draws_between() || !counting() || current.value < 3) return;
        const double ticks = dt * hz(), ease = kDrawnEase * hz();
        const auto newest = static_cast<double>(current.value);
        own_line.advance(frame_count - 1, run.moved < 0 || ticks == 0 ? ticks : run.moved, ease);
        own_line.at = std::clamp(own_line.at, newest - 1, newest);
        if (synced) view_line.advance(interp_estimate(last_frame_ns >= 0 ? last_frame_ns : now_or(clock)), ticks, ease);
        drawn_part = own_line.at - (newest - 1);
        const auto f = static_cast<float>(drawn_part);
        const auto reach = static_cast<double>(config.teleport_distance);
        for (const std::int32_t id : carriers) {
            const auto it = ghosts.find(id);
            const scene::Transform* t = it != ghosts.end() && world.alive(it->second.entity) ? world.get_read<scene::Transform>(it->second.entity) : nullptr;
            scene::Transform at{};
            if (t == nullptr || carrier_pose(it->second, NetTick{current.value - 2}, at, drawn_part) == nullptr) continue;
            at.scale = t->scale;
            draw_at(it->second.entity, id, *t, at);
        }
        for (auto& [id, g] : ghosts) {
            if (g.carrier || !g.type->posed() || !world.alive(g.entity)) continue;
            const scene::Transform* now = world.get_read<scene::Transform>(g.entity);
            if (now == nullptr || stands(g.pose, *now, step_serial, g.predicted, reach)) continue;
            scene::Transform pose = g.pose.after;
            if (g.pose.by_step) pose = between_steps(g.pose, g.entity, f);
            else if (g.count != 0) view_pose(g, view_line.at, pose);
            draw_at(g.entity, id, *now, pose);
        }
        for (PredictedSpawn& p : predicted_spawns) {
            const scene::Transform* now = world.alive(p.entity) ? world.get_read<scene::Transform>(p.entity) : nullptr;
            if (now == nullptr || stands(p.pose, *now, step_serial, true, reach)) continue;
            draw_at(p.entity, 0, *now, between_steps(p.pose, p.entity, f));
        }
        stats.drawn_ghosts = presented.size();
        // the views the frame drew, until the next step: a shot rewinds to where its target was drawn
        NetTime* time = world.get<NetTime>(singleton);
        step_time = *time;
        time_drawn = true;
        time->server_tick_fraction = f;
        publish_view(*time, newest_snapshot.valid() ? std::min(view_line.at, static_cast<double>(newest_snapshot.value)) : 0);
    }

    // The tick a frame interpolates towards and how far from the tick before it: lag compensation's view.
    static void publish_view(NetTime& time, double shown) noexcept {
        const double whole = std::floor(shown), part = shown - whole;
        time.interpolation_tick = NetTick{shown > 1 ? jage::core::saturate_cast<std::uint32_t>(part > 0 ? whole + 1 : whole) : 0u};
        time.interpolation_fraction = shown > 1 ? (part > 0 ? static_cast<float>(part) : 1.0f) : 0.0f;
    }

    // The LocalToWorld of a drawn ghost and its descendants as the step composed them.
    void save_matrices(ecs::Entity root) {
        subtree.clear();
        subtree.push_back(root);
        for (std::size_t i = 0; i < subtree.size(); ++i) {
            if (const scene::LocalToWorld* m = world.get_read<scene::LocalToWorld>(subtree[i])) presented_matrices.emplace_back(subtree[i], *m);
            for (const schema::EntityRef c : ecs::children_of(world, subtree[i])) subtree.push_back(ecs::Entity::from_id(c.id));
        }
    }

    // The subtree's LocalToWorld moved by the offset, so Presentation reads the drawn pose in both before the frame's transform system.
    void compose_presented(const Presented& p) {
        if (p.matrices == p.matrices_end || presented_matrices[p.matrices].first != p.entity) return;
        const scene::Mat4 root = ecs::parent_of(world, p.entity).valid() ? scene::world_matrix(world, p.entity) : scene::local_matrix(p.drawn);
        const scene::Mat4 move = root * presented_matrices[p.matrices].second.value.inverse();
        for (std::size_t i = p.matrices; i < p.matrices_end; ++i)
            if (scene::LocalToWorld* m = world.get<scene::LocalToWorld>(presented_matrices[i].first))
                m->value = i == p.matrices ? root : move * presented_matrices[i].second.value;
    }

    // The simulated poses back before the next step; a pose presentation code wrote over the drawn one stands and ends its fade.
    void present_end() {
        if (std::exchange(time_drawn, false)) *world.get<NetTime>(singleton) = step_time;
        if (presented.empty()) return;
        const std::int64_t t0 = platform::monotonic_ns();
        for (const Presented& p : presented) {
            scene::Transform* now = world.alive(p.entity) ? world.get<scene::Transform>(p.entity) : nullptr;
            if (now == nullptr) continue;
            // each part presentation code left alone goes back to the simulated one; a part it wrote stands and ends the fade
            const bool position = std::memcmp(&now->position, &p.drawn.position, sizeof now->position) == 0;
            const bool rotation = std::memcmp(&now->rotation, &p.drawn.rotation, sizeof now->rotation) == 0;
            const bool scale = std::memcmp(&now->scale, &p.drawn.scale, sizeof now->scale) == 0;
            if (position) now->position = p.simulated.position;
            if (rotation) now->rotation = p.simulated.rotation;
            if (scale) now->scale = p.simulated.scale;
            if (!(position && rotation && scale)) {
                place_world(p.entity);
                if (const auto g = ghosts.find(p.id); g != ghosts.end() && g->second.entity == p.entity) {
                    g->second.fading = false;
                    g->second.fade_position = {};
                    g->second.fade_rotation = {};
                    forget_fading(p.id);
                }
                continue;
            }
            for (std::size_t i = p.matrices; i < p.matrices_end; ++i)
                if (scene::LocalToWorld* m = world.get<scene::LocalToWorld>(presented_matrices[i].first)) *m = presented_matrices[i].second;
        }
        presented.clear();
        presented_matrices.clear();
        stats.draw_ns += static_cast<std::uint64_t>(platform::monotonic_ns() - t0);
    }

    // A pair's teleport threshold: the fixed distance per send interval of its age, at most three times the cap (rule of manual 27, "Extrapolation").
    [[nodiscard]] float pair_threshold(double base, std::uint32_t cap) const noexcept {
        const double interval = send_interval();
        const double most = std::max(1.0, 3.0 * static_cast<double>(cap) / interval);
        return static_cast<float>(static_cast<double>(config.teleport_distance) * std::clamp(base / interval, 1.0, most));
    }
    // A pair's teleport threshold on top of what the body's own pace covers in its time, read from the three pairs before it. A far ghost that
    // may not run on holds between its states and keeps the fixed distance.
    [[nodiscard]] float pair_limit(const GhostState& g, const Received& a, const Received& b, std::uint32_t cap) const noexcept {
        const double span = static_cast<double>(b.tick.since(a.tick)), reach = static_cast<double>(config.teleport_distance);
        const float fixed = cap > 0 ? pair_threshold(span, cap) : config.teleport_distance;
        schema::Vec3d from{}, to{};
        if (fixed <= 0 || (cap == 0 && span > 2 * send_interval())) return fixed;
        if (!image_world_position(*g.type, a.image.data(), from) || !image_world_position(*g.type, b.image.data(), to) || way_between(from, to) <= static_cast<double>(fixed)) return fixed;
        std::uint32_t at = 0;
        while (at < g.count && &g.back(at) != &a) ++at;
        double speed = -1;  // metres a tick
        for (std::uint32_t i = std::min(at + 3, g.count - 1); i > at; --i) {
            const Received &p = g.back(i), &n = g.back(i - 1);
            const double ticks = static_cast<double>(n.tick.since(p.tick));
            if (ticks <= 0 || !image_world_position(*g.type, p.image.data(), from) || !image_world_position(*g.type, n.image.data(), to)) return fixed;
            const double way = way_between(from, to);
            speed = (speed < 0 ? way : std::min(way, (cap > 0 ? static_cast<double>(pair_threshold(ticks, cap)) : reach) + speed * ticks)) / ticks;
        }
        return fixed + static_cast<float>(std::max(speed, 0.0) * span);
    }
    // A pair no older than three times the cap whose positions lie within its limit: the ghost may run on at its pace.
    [[nodiscard]] bool pace(const GhostState& g, const Received& p, const Received& n, std::uint32_t cap) const noexcept {
        const double base = static_cast<double>(n.tick.since(p.tick));
        if (base <= 0 || base > 3.0 * static_cast<double>(cap) || p.enabled != n.enabled) return false;
        schema::Vec3d a{}, b{};
        if (!image_world_position(*g.type, p.image.data(), a) || !image_world_position(*g.type, n.image.data(), b)) return false;
        return way_between(a, b) <= static_cast<double>(pair_limit(g, p, n, cap));
    }

    // A newer state of a ghost that ran on: the pose its old pair gives now against the pose written now goes into the fading offset.
    void resync(GhostState& g, std::uint32_t cap, double at, const std::uint8_t* written) {
        const Received* p = g.at(g.run_from);
        const Received* n = g.at(g.run_to);
        if (p == nullptr || n == nullptr) return;
        const double base = static_cast<double>(n->tick.since(p->tick));
        if (base <= 0) return;
        const double ahead = std::clamp(at - static_cast<double>(n->tick.value), 0.0, static_cast<double>(cap));
        extrapolate_ghost(*g.type, p->image.data(), n->image.data(), static_cast<float>((base + ahead) / base), resync_image);
        schema::Vec3d old_wp{}, new_wp{};
        schema::Quatd old_wr{}, new_wr{};
        if (!detail::image_world_pose(*g.type, resync_image.data(), old_wp, old_wr) || !detail::image_world_pose(*g.type, written, new_wp, new_wr)) return;
        const scene::SceneOrigin* o = g.type->world_position >= 0 ? scene::find_scene_origin(world) : nullptr;
        const core::Vec3d dw{old_wp.x - new_wp.x, old_wp.y - new_wp.y, old_wp.z - new_wp.z};
        const schema::Vec3 jump = world_delta_to_local(o, dw);
        const double jump_m = length(dw);
        const schema::Quat old_rotation = o != nullptr ? scene::to_local_rotation(*o, scene::WorldPosition{old_wp, old_wr}) : to_quatf(old_wr);
        const schema::Quat new_rotation = o != nullptr ? scene::to_local_rotation(*o, scene::WorldPosition{new_wp, new_wr}) : to_quatf(new_wr);
        stats.resync_max = std::max(stats.resync_max, jump_m);
        if (jump_m == 0 && std::memcmp(&old_rotation, &new_rotation, sizeof old_rotation) == 0) return;
        if (!fade_over(g, jump, old_rotation, {}, new_rotation, config.correction_snap)) ++stats.resync_snaps;
    }

    // The step from the old pose to the new one goes into the fading offset; false: it is over `most`, or no fade is set, and shows at once.
    bool fade_over(GhostState& g, const schema::Vec3& old_position, const schema::Quat& old_rotation, const schema::Vec3& new_position, const schema::Quat& new_rotation, float most) {
        const schema::Vec3 sum{g.fade_position.x + old_position.x - new_position.x, g.fade_position.y + old_position.y - new_position.y, g.fade_position.z + old_position.z - new_position.z};
        if (!config.predict || config.correction_fade <= 0 || length(sum) > static_cast<double>(most)) {
            g.fade_position = {};
            g.fade_rotation = {};
            if (g.fading) {
                g.fading = false;
                forget_fading(g.id);
            }
            return false;
        }
        g.fade_position = sum;
        g.fade_rotation = quat_mul(quat_mul(g.fade_rotation, old_rotation), quat_conj(new_rotation));
        if (!g.fading) {
            g.fading = true;
            forget_fading(g.id);
            fading.push_back(g.id);
        }
        return true;
    }

    // The newest entry at or before tick `at`, the oldest without one, and the entry after it.
    static void around(const GhostState& g, double at, const Received*& a, const Received*& b) noexcept {
        for (std::uint32_t i = 0; i < g.count; ++i) {
            const Received& r = g.back(i);
            if (static_cast<double>(r.tick.value) <= at) {
                a = &r;
                break;
            }
            b = &r;
        }
        if (a == nullptr) a = &g.back(g.count - 1);
    }

    void interpolate_ghosts(std::int64_t now) {
        JAGE_PROFILE_ZONE("net.repl.client.interpolate", "net");
        const double at = interp_tick(now);
        std::vector<std::uint8_t>& out = interpolated;
        std::uint64_t ran = 0;
        for (auto& [id, g] : ghosts) {
            if (g.count == 0 || !world.alive(g.entity)) continue;
            if (g.predicted || g.carrier) continue;
            const NetExtrapolation* x = g.type->posed() ? world.get_read<NetExtrapolation>(g.entity) : nullptr;
            const std::uint32_t cap = x != nullptr ? x->max_ticks : 0;
            // a newer state arrived for a ghost that ran on in the step before: its pose changes through the fade
            const bool arrived = g.extrapolated > 0 && g.back(0).tick != g.run_to;
            g.extrapolated = 0;
            const Received *a = nullptr, *b = nullptr;
            around(g, at, a, b);
            if (draws_between())
                if (const scene::Transform* t = g.type->posed() ? world.get_read<scene::Transform>(g.entity) : nullptr) g.pose.before = *t;
            // the enable bit steps when the timeline reaches its state, and a span across a toggle holds the pose before it
            if (b == nullptr || b->enabled != a->enabled) {
                const Received& n = g.back(0);
                const double ahead = std::min(at - static_cast<double>(n.tick.value), static_cast<double>(cap));
                if (b == nullptr && cap > 0 && g.count >= 2 && ahead > 0 && pace(g, g.back(1), n, cap)) {
                    const Received& p = g.back(1);
                    const double base = static_cast<double>(n.tick.since(p.tick));
                    extrapolate_ghost(*g.type, p.image.data(), n.image.data(), static_cast<float>((base + ahead) / base), out);
                    if (arrived) resync(g, cap, at, out.data());
                    restore_ghost(*g.type, out.data(), world, g.entity, this, g.audience);
                    sync_entity_transform(g.entity);
                    apply_server_enabled(g, n.enabled);
                    note_rider(g, &n, nullptr, 0);
                    g.extrapolated = static_cast<float>(ahead);
                    g.run_from = p.tick;
                    g.run_to = n.tick;
                    stats.extrapolated_ticks_max = std::max(stats.extrapolated_ticks_max, ahead);
                    ++ran;
                    continue;
                }
                if (arrived) resync(g, cap, at, a->image.data());
                restore_ghost(*g.type, a->image.data(), world, g.entity, this, g.audience);
                sync_entity_transform(g.entity);
                apply_server_enabled(g, a->enabled);
                note_rider(g, a, nullptr, 0);
                continue;
            }
            apply_server_enabled(g, a->enabled);
            const double span = static_cast<double>(b->tick.value) - static_cast<double>(a->tick.value);
            const float f = span > 0 ? static_cast<float>(std::clamp((at - static_cast<double>(a->tick.value)) / span, 0.0, 1.0)) : 1.0f;
            interpolate_ghost(*g.type, a->image.data(), b->image.data(), f, pair_limit(g, *a, *b, cap), out);
            if (arrived) resync(g, cap, at, out.data());
            restore_ghost(*g.type, out.data(), world, g.entity, this, g.audience);
            sync_entity_transform(g.entity);
            note_rider(g, a, b, f);
        }
        stats.extrapolated += ran;
        if (ran != 0 || extrapolated_last != 0) core::counter("net.repl.client.extrapolated", "net", static_cast<std::int64_t>(ran));
        extrapolated_last = ran;
    }

    // An interpolated character whose motor stands on a carrier this client poses on the predicted timeline, or is in the air off one.
    void note_rider(GhostState& g, const Received* a, const Received* b, float f) {
        std::int32_t carrier = 0;
        const physics::CharacterMotor* m = carriers.empty() || !g.type->posed() ? nullptr : world.get_read<physics::CharacterMotor>(g.entity);
        if (const std::uint64_t on = m == nullptr ? 0 : m->ground.id != 0 ? m->ground.id : m->carrier.id; on != 0)
            if (const auto it = id_of_entity.find(on); it != id_of_entity.end())
                if (const auto c = ghosts.find(it->second); c != ghosts.end() && c->second.carrier) carrier = it->second;
        if (carrier == 0 && g.frame <= 0) {
            g.frame = 0;
            return;
        }
        riders.push_back(Rider{carrier, &g, a, b, f, pose_part(*g.type)});
    }

    // --- the systems --------------------------------------------------------------------------

    // The arrivals this step reads: of two snapshots the newest and what came behind it wait a step while one-tick frames keep having none.
    std::size_t arrivals_to_read() {
        const std::uint32_t left = std::exchange(left_snapshots, 0);
        const bool begins = std::exchange(frame_began, false);
        // one left by a step of this frame is taken in it after all
        if (!begins) polled_snapshots += left;
        if (!synced || reading_close) return arrival_count;
        std::size_t newest = arrival_count;
        std::uint32_t snapshots = 0;
        for (std::size_t a = 0; a < arrival_count; ++a) {
            if (arrivals[a].kind == net::Event::Kind::Disconnected) return arrival_count;
            if (arrivals[a].kind != net::Event::Kind::Message || arrivals[a].channel != kChannelSnapshot) continue;
            newest = a;
            ++snapshots;
        }
        if (begins) even_intake.note(snapshots == left);
        if (snapshots < 2 || !even_intake.on || win_n < kLatticeLeast || frame_ticks >= 1.5 || send_interval() >= 1.5) return arrival_count;
        if (std::fabs((win_v[win_n - 1] - win_v[0]) / (win_n - 1) - 1) > kEvenFrame) return arrival_count;
        left_snapshots = 1;
        // the frame that takes it counts it
        if (polled_snapshots > 0) --polled_snapshots;
        return newest;
    }

    // what take_arrivals kept, in arrival order: the welcome, snapshots, events, the version refusal and the close
    void read_arrivals() {
        const std::size_t reads = arrivals_to_read();
        for (std::size_t a = 0; a < std::min(reads, arrival_count); ++a) {
            const Arrival& e = arrivals[a];
            if (e.kind == net::Event::Kind::Disconnected) {
                voice.clear();
                disconnected = true;
                const NetDisconnectReason reason = closing_here ? close_reason : detail::reason_of(e.reason, false);
                if (!closing_here && reason != NetDisconnectReason::VersionMismatch && world.alive(conn) && world.get<NetConnection>(conn)->state != NetLinkState::Connecting)
                    core::emit(e.reason == net::DisconnectReason::Timeout || e.reason == net::DisconnectReason::ProtocolError ? core::Severity::Warning : core::Severity::Info,
                               "replication", detail::lost_connection_line(conn_id, e.reason, e.game_code, e.by_peer));
                // a lost connection is in no game: IsJoined and every NetInGame query read it at once
                if (world.alive(conn)) {
                    NetConnection& connection = *world.get<NetConnection>(conn);
                    if (connection.state == NetLinkState::Connecting && (reason == NetDisconnectReason::ConnectFailed || reason == NetDisconnectReason::TokenExpired)) {
                        const net::ConnectAttempt& attempt = transport.connect_attempt();
                        const net::ConnectAttempt::Cause cause = attempt.cause();
                        if (cause == net::ConnectAttempt::Cause::LocalSend || cause == net::ConnectAttempt::Cause::Unreachable)
                            core::emit(core::Severity::Warning, "replication", net::connect_attempt_text(attempt));
                        else
                            core::emit(core::Severity::Warning, "replication",
                                       std::string(reason == NetDisconnectReason::TokenExpired ? "the connect token expired before any server of it answered" : "no server of the connect token answered") +
                                           ": a server drops a token it cannot open (another key or key id, another protocol id, expired) unanswered, and its log names which" +
                                           (cause == net::ConnectAttempt::Cause::Silent ? "; " + net::connect_attempt_text(attempt) : std::string()));
                    }
                    connection.state = NetLinkState::Disconnected;
                    connection.game_code = e.game_code;
                    connection.reason = reason;
                    if (world.has<NetInGame>(conn)) world.remove(conn, ecs::type_id<NetInGame>());
                }
                version_status = NetVersionStatus::None;
                if (reason == NetDisconnectReason::VersionMismatch && closing_here && !version_reply) {
                    version_status = NetVersionStatus::Incompatible;
                    // the game closed with VersionMismatch itself: no server compared a version, the player gets the text without details
                    refusal_text = replication::version_refusal_text(*world.get_read<NetProtocolVersion>(singleton), nullptr);
                    core::emit(core::Severity::Info, "replication", "this client closed the connection: version-mismatch, by the game's own decision (no server refused its version)");
                } else if (reason == NetDisconnectReason::VersionMismatch) {
                    const NetProtocolVersion& sent = version_sent ? sent_version : *world.get_read<NetProtocolVersion>(singleton);
                    const NetProtocolVersion* theirs = server_version_known ? &server_version : nullptr;
                    version_status = detail::refusal_status(sent, theirs);
                    const scripting::RunningCode own = scripting::running_code();
                    refusal_text = detail::client_refusal_text(sent, theirs, own);
                    core::emit(core::Severity::Warning, "replication", detail::client_refusal_line(sent, theirs, own));
                } else {
                    refusal_text.clear();
                }
                server_version_known = version_reply = false;
                connection_events.push_back(NetConnectionEvent{conn, conn_id, NetLinkState::Disconnected, reason, e.game_code});
                forget_standing();
                closing_here = false;
                protection->stop();
                welcomed = in_game_sent = version_sent = false;
                conn_id = 0;
                newest_snapshot = NetTick{};
                ack_mask = 0;
                std::vector<std::int32_t> ids;
                for (const auto& [id, g] : ghosts)
                    if (id >= 0) ids.push_back(id);
                for (const std::int32_t id : ids) despawn(id);
                synced = false;
                if (run.on) stop_running_on();
                else if (!stand_ins.empty()) tell_switch(NetSwitchPhase::Failed);
                drawn_view = 0;
                continue;
            }
            if (e.kind != net::Event::Kind::Message || e.data.empty()) continue;
            if (e.channel == kChannelVoice) {
                if (!welcomed || e.data.size() <= 8 || e.data.size() > kVoiceBytes + 8 || voice.size() >= 32) continue;
                auto word = [&](unsigned offset) {
                    std::uint32_t value = 0;
                    for (unsigned i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(e.data[offset + i]) << (8 * i);
                    return value;
                };
                auto& speech = voice.emplace_back();
                speech.speaker = static_cast<std::int32_t>(word(0));
                speech.sequence = word(4);
                speech.size = e.data.size() - 8;
                std::copy(e.data.begin() + 8, e.data.end(), speech.opus.begin());
                continue;
            }
            BitReader r(std::span<const std::uint8_t>(e.data));
            const auto kind = static_cast<Msg>(r.read(8));
            if (kind == Msg::Welcome) {
                conn_id = static_cast<std::int32_t>(r.varint());
                const std::uint64_t told = r.varint();
                server_hz = static_cast<std::uint32_t>(r.varint());
                send_hz = static_cast<std::uint32_t>(r.varint());
                keyframe_ticks = static_cast<std::uint32_t>(std::min<std::uint64_t>(r.varint(), 1024));
                neutral_after = static_cast<std::uint32_t>(std::min<std::uint64_t>(r.varint(), 128));
                const auto ws_raw = static_cast<std::uint8_t>(r.read(8));
                if (!r.ok()) continue;
                if (ws_raw > static_cast<std::uint8_t>(scene::WorldSpace::Geodetic)) {
                    core::emit(core::Severity::Error, "replication", "the server names world space " + std::to_string(ws_raw) + ", which this build does not know");
                    close(NetDisconnectReason::VersionMismatch);
                    continue;
                }
                const auto ws = static_cast<scene::WorldSpace>(ws_raw);
                const scene::SceneOrigin* existing_origin = scene::find_scene_origin(world);
                const scene::WorldSpace existing_space = space_from_server && existing_origin == nullptr ? scene::WorldSpace::Local : scene::world_space(world);
                const bool conflict = (existing_origin != nullptr && existing_origin->space != ws) ||
                                      (existing_origin == nullptr && existing_space != scene::WorldSpace::Local && existing_space != ws);
                if (conflict) {
                    const scene::WorldSpace local_ws = existing_origin != nullptr ? existing_origin->space : existing_space;
                    core::emit(core::Severity::Error, "replication",
                               "world space mismatch: server runs " + std::string(scene::world_space_name(ws)) + ", this client world runs " +
                                   std::string(scene::world_space_name(local_ws)));
                    close(NetDisconnectReason::VersionMismatch);
                    continue;
                }
                server_world_space = ws;
                told_unplaced = false;
                if (ws != scene::WorldSpace::Local || space_from_server) {
                    if (existing_space == scene::WorldSpace::Local) space_from_server = ws != scene::WorldSpace::Local;
                    scene::set_world_space(world, ws);
                }
                welcomed = true;
                welcome_step = told / std::max<std::uint32_t>(1, sim.clock().base_hz) < std::uint64_t{1} << 33 ? told : 0;  // the clock counts nanoseconds in 63 bits
                protection->start();
                promotions.clear();
                promotions_applied = 0;
                reset_promotions = true;
                if (world.alive(conn)) {
                    if (!world.has<NetConnectionId>(conn)) world.add(conn, ecs::type_id<NetConnectionId>());
                    world.get<NetConnectionId>(conn)->value = conn_id;
                    world.get<NetConnection>(conn)->state = NetLinkState::Connected;
                    world.get<NetConnection>(conn)->reason = NetDisconnectReason::None;
                    world.get<NetConnection>(conn)->game_code = 0;
                }
                connection_events.push_back(NetConnectionEvent{conn, conn_id, NetLinkState::Connected, NetDisconnectReason::None, 0});
                NetTickRate* rate = world.get<NetTickRate>(singleton);
                rate->simulation_hz = server_hz;
                rate->send_hz = send_hz;
                // no ghost is drawn yet: the delay starts at its target
                reset_cadence();
                interp_delay = delay_target();
                warn_interval();
                if (server_hz != sim.clock().base_hz)
                    core::emit(core::Severity::Warning, "replication", "the server ticks at " + std::to_string(server_hz) + " Hz, this client's simulation at " + std::to_string(sim.clock().base_hz) + " Hz");
            } else if (kind == Msg::Promotions && e.channel == kChannelReliable && welcomed) {
                constexpr std::size_t bits = 32 + 64;
                const auto count = r.remaining() / bits;
                if (count == 0 || count > kPromotionsPerMessage || r.remaining() % bits != 0 || count > streaming::kMaxStaticPromotions - promotions.size()) {
                    close(NetDisconnectReason::ProtocolError);
                    continue;
                }
                for (std::size_t i = 0; i < count; ++i) promotions.push_back({static_cast<std::uint32_t>(r.read(32)), r.read(64)});
            } else if (kind == Msg::Snapshot && e.channel == kChannelSnapshot) {
                on_snapshot(r, e.data.size(), e.at);
            } else if (kind == Msg::Event) {
                on_event(r);
            } else if (kind == Msg::Version && e.channel == kChannelReliable) {
                // the server's version comes only with its refusal: kept for the player's text, then this side closes at once
                NetProtocolVersion theirs;
                const detail::VersionRead read = detail::read_version(r, theirs);
                if (read != detail::VersionRead::Malformed) {
                    server_version = theirs;
                    server_version_known = true;
                } else {
                    core::emit(core::Severity::Warning, "replication", "the server's version in its refusal is malformed: the parts that differ are not known");
                }
                version_reply = true;
                close(NetDisconnectReason::VersionMismatch);
            }
        }
        // what waits keeps its order and its arrival time
        const std::size_t waits = arrival_count > reads ? arrival_count - reads : 0;
        arrival_bytes = 0;
        for (std::size_t a = 0; a < waits; ++a) {
            std::swap(arrivals[a], arrivals[reads + a]);
            arrival_bytes += arrivals[a].data.size();
        }
        arrival_count = waits;
    }

    // The running lists step aside, so a span a caller holds stays valid; what `read` lists goes to the next receive.
    template <typename Read>
    void carry(Read&& read) {
        std::vector<NetConnectionEvent> running_events;
        std::vector<ReceivedEvent> running_received;
        running_events.swap(connection_events);
        running_received.swap(received);
        reading_close = true;
        read();
        reading_close = false;
        carried.insert(carried.end(), connection_events.begin(), connection_events.end());
        carried_received.insert(carried_received.end(), std::make_move_iterator(received.begin()), std::make_move_iterator(received.end()));
        connection_events.swap(running_events);
        received.swap(running_received);
    }

    // A connect or switch starts: what no step has listed yet came from the server before it.
    void mark_carried() {
        for (ReceivedEvent& e : carried_received) e.earlier_connection = true;
    }

    void read_close() {
        carry([this] {
            while (transport.state() == net::ClientState::Disconnected && world.alive(conn) && world.get_read<NetConnection>(conn)->state != NetLinkState::Disconnected) {
                take_arrivals();
                if (arrival_count == 0) break;
                read_arrivals();
            }
        });
    }

    // The old server's events no step has read at a switch: its snapshots and its close go, they do not.
    void carry_events() {
        carry([this] {
            for (bool more = true; more;) {
                take_arrivals();
                more = arrival_bytes >= config.max_held_bytes;
                for (std::size_t a = 0; a < arrival_count; ++a) {
                    if (arrivals[a].kind != net::Event::Kind::Message || arrivals[a].data.empty()) continue;
                    BitReader r(std::span<const std::uint8_t>(arrivals[a].data));
                    if (static_cast<Msg>(r.read(8)) == Msg::Event) on_event(r);
                }
                arrival_count = 0;
                arrival_bytes = 0;
            }
        });
    }

    // The step of a tick: the nearest one to the last known whose low 32 bits it is.
    [[nodiscard]] std::uint64_t step_of(NetTick t) noexcept {
        const auto off = static_cast<std::int32_t>(t.value - static_cast<std::uint32_t>(server_step));
        const std::int64_t at = static_cast<std::int64_t>(server_step) + off;
        return server_step = at > 0 ? static_cast<std::uint64_t>(at) : t.value;
    }

    void receive() {
        JAGE_PROFILE_ZONE("net.repl.client.receive", "net");
        present_end();
        ++step_serial;
        const std::int64_t now = now_or(clock);
        const bool ticking = counting();
        current = counting() ? next : NetTick{};
        // as many commands as one correction replays: past them the stand-in stands
        if (run.on && !run.stopped && current.since(run.from) > static_cast<std::int32_t>(kept_most())) {
            run.stopped = true;
            for (const auto& [id, g] : ghosts)
                if (id < 0 && world.alive(g.entity) && world.has<Simulated>(g.entity)) world.remove(g.entity, ecs::type_id<Simulated>());
        }
        received.clear();
        received.swap(carried_received);
        connection_events.assign(carried.begin(), carried.end());
        carried.clear();
        if (!defer_expiry) {
            for (const ecs::Entity e : expiring_entities)
                if (world.alive(e)) world.destroy(e);
            expiring_entities.clear();
        }
        for (const auto& [type, image] : carried_entities) {
            const Program* p = full_program(type);
            if (p == nullptr) continue;
            const ecs::TypeId comps[] = {type, ecs::type_id<NetEventSource>()};
            const ecs::Entity e = world.create(comps);
            if (void* v = world.get(e, type)) restore(*p, image.data(), v);
            world.get<NetEventSource>(e)->connection.id = conn.id();
            expiring_entities.push_back(e);
        }
        carried_entities.clear();
        for (std::size_t i = 0; i < event_entities.size();) {
            const bool gone = !world.alive(event_entities[i].first);
            if (gone || (!defer_expiry && newest_snapshot.value - event_entities[i].second >= 2)) {
                if (!gone) world.destroy(event_entities[i].first);
                event_entities[i] = event_entities.back();
                event_entities.pop_back();
                continue;
            }
            ++i;
        }
        if (world.alive(conn) && world.has<NetDisconnectRequest>(conn) && transport.state() == net::ClientState::Connected && !closing_here)
            close(world.get_read<NetDisconnectRequest>(conn)->reason);
        if (!stand_ins.empty() && static_cast<double>(transport_now() - switch_started) / 1e9 > config.stand_in_seconds) end_stand_ins(false);
        else if (!stand_ins.empty() && world.alive(conn) && world.has<NetSwitch>(conn))
            world.get<NetSwitch>(conn)->seconds = static_cast<float>(static_cast<double>(transport_now() - switch_started) / 1e9);
        take_arrivals();
        fresh_snapshot = false;
        read_arrivals();
        if (run.arrived != 0) take_over();
        tell_standing();
        if (welcomed) protection->tick(current.value);
        if (welcomed && (reset_promotions || !promotions.empty())) {
            if (auto* residency = streaming::residency_of(world, residency_lookup)) {
                if (std::exchange(promotions_generation, residency_lookup.generation) != residency_lookup.generation) reset_promotions = true;
                if (reset_promotions) promotions_applied = 0;
                if (reset_promotions || promotions_applied < promotions.size()) {
                    std::string error;
                    if (!residency->follow_promotions(std::span(promotions).subspan(promotions_applied), reset_promotions, error)) {
                        core::emit(core::Severity::Error, "replication", error);
                        close(NetDisconnectReason::ProtocolError);
                    }
                    promotions_applied = promotions.size();
                    reset_promotions = false;
                }
            }
        }
        if (timeline_started) {
            timeline_started = false;
            if (synced && current.valid()) current = next;
        }
        // one step number for every world of a session: this step is the tick it predicts, with the first snapshot the one before; between
        // two servers the old one's count goes on
        if (counting()) sim.follow_step(step_of(ticking ? current : NetTick{next.value - 1}));
        send_version();
        if (welcomed && !in_game_sent && world.alive(conn) && world.has<NetInGame>(conn)) {
            BitWriter w;
            w.write(static_cast<std::uint8_t>(Msg::InGame), 8);
            send_bytes(kChannelReliable, w);
            in_game_sent = true;
        }
        reconcile();
        if (synced) interp_floor = interp_tick(now);
        interpolate_ghosts(now);
        // the bodies a replay moved and the carriers at the end of the tick before this one, for the Predicted group's queries
        if (synced && current.valid()) {
            pose_carriers(current);
            draw_riders();
        }
        if (!given_up.empty()) fade_given_up();
        if (bodies_moved || !carriers.empty()) {
            collect_movers(bodies_moved);
            if (!movers.empty()) physics::pose_bodies(world, movers);
        }
        bodies_moved = false;
        riders.clear();
        note_poses();
        NetTime* time = world.get<NetTime>(singleton);
        time->server_tick = current;
        time->server_tick_fraction = 1;
        const double timeline_tick = synced ? interp_tick(now) : 0;
        const double shown = drawn_view = view_tick(now);
        publish_view(*time, shown);
        time->confirmed_tick = newest_snapshot;
        time->resimulating = 0;
        time->rtt_ms = static_cast<float>(transport.connection_stats().rtt_ms);
        world.get<NetTickRate>(singleton)->interpolation_ticks = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(interp_delay)));
        stats.rtt_ms = transport.connection_stats().rtt_ms;
        stats.interpolation_ticks = interp_delay;
        stats.interpolation_timeline = timeline_tick;
        stats.jitter_ticks = jitter_ticks();
        stats.command_slack = slack;
        stats.lead_ticks = lead + place;
        stats.ghosts = ghosts.size();
    }

    void input() { sample_inputs(); }

    // a message arrives on the frame the transport took it, not on the later step that processes it
    void close(NetDisconnectReason reason) {
        if (transport.state() == net::ClientState::Disconnected) return;
        closing_here = true;
        close_reason = reason == NetDisconnectReason::None || reason == NetDisconnectReason::ClosedByPeer ? NetDisconnectReason::Requested : reason;
        transport.disconnect(detail::wire_reason(close_reason));
    }

    std::span<const std::uint8_t> prepare_version() {
        NetProtocolVersion& v = *world.get<NetProtocolVersion>(singleton);
        sent_version = v = protocol_version(v.game);
        BitWriter w;
        detail::write_version(w, sent_version);
        packet.clear();
        w.copy_to(packet);
        version_sent = true;
        return packet;
    }

    // A standalone ClientReplication can also be attached to a transport its caller connected.
    bool send_version() {
        if (version_sent || transport.state() != net::ClientState::Connected) return false;
        return transport.send(kChannelReliable, prepare_version()) == net::SendResult::Queued;
    }

    void update_transport(std::int64_t at) {
        transport.update(at);
        if (send_version()) transport.update(at);
    }

    void take_arrivals() {
        update_transport(transport_now());
        const std::int64_t at = now_or(clock);
        if (resumed_at == 0) resumed_at = at;
        net::Event& e = polled;
        // held messages count against max_held_bytes: past it the rest stays in the transport, under its own bound
        while (arrival_bytes < config.max_held_bytes && transport.poll(e)) {
            if (arrival_count == arrivals.size()) arrivals.emplace_back();
            Arrival& a = arrivals[arrival_count++];
            a.kind = e.kind;
            a.channel = e.channel;
            a.data.assign(e.data.begin(), e.data.end());
            a.at = at;
            if (e.kind == net::Event::Kind::Message && e.channel == kChannelSnapshot) ++polled_snapshots;
            a.game_code = e.game_code;
            a.by_peer = e.by_peer;
            arrival_bytes += a.data.size();
            a.reason = e.reason;
        }
        stats.held_bytes = arrival_bytes;
        stats.held_bytes_max = std::max<std::uint64_t>(stats.held_bytes_max, arrival_bytes);
    }

    void send() {
        follow_origin();
        send_event_entities();
        if (counting() && current.valid()) {
            if (synced && prediction_held) show_server_states();
            record_prediction(current);
            if (welcomed && synced) {
                sent_tick[current.value % kSentRing] = current.value;
                sent_lead[current.value % kSentRing] = lead + place + run.over;
                ++steps_unsent;
                if (steps_left > 0) --steps_left;
                // a frame's steps go out in one packet after the last, which carries their inputs
                if (steps_left == 0) {
                    send_commands();
                    steps_unsent = 0;
                }
            }
            next = NetTick{current.value + 1};
        } else if (welcomed && newest_snapshot.valid()) {
            send_commands();  // acknowledgements before the clock is synchronised
        }
        if (steps_left == 0) in_frame = false;
        update_transport(transport_now());
        if (synced) core::counter("net.repl.client.lead", "net", static_cast<std::int64_t>(lead * 1000));
    }

    std::uint32_t steps_due(std::int64_t now, std::int64_t reach) {
        const std::uint32_t due = count_steps(now, reach);
        if (due >= 2 && last_due == 0) {
            ++stats.step_pairs;
            core::counter("net.repl.client.step_pairs", "net", 1);
        }
        last_due = due;
        return due;
    }

    // States two at once the window's frames would have taken with the count at client time plus `at`.
    [[nodiscard]] std::uint32_t doubles_at(double at) const noexcept {
        std::uint32_t wait = 0;
        return intake_at(at, wait);
    }
    // The same, and in `wait` the frames the window's snapshots stood between their poll and the step that took them.
    [[nodiscard]] std::uint32_t intake_at(double at, std::uint32_t& wait) const noexcept {
        wait = 0;
        if (win_n < 3) return 0;
        std::uint32_t score = 0, waiting = 0;
        double done = std::floor(win_v[0] + at);
        for (std::uint32_t j = 1; j + 1 < win_n; ++j) {
            waiting += win_snaps[j];
            const double f = std::floor(win_v[j] + at);
            if (f > done) {
                done = f;
                if (waiting >= 2) ++score;
                waiting = 0;
            }
            wait += waiting;
        }
        return score;
    }

    // A placement that would make this frame run two steps after a frame that ran none waits for the next frame.
    [[nodiscard]] bool makes_pair(double count, double to) const noexcept {
        return to > place && last_due == 0 && std::ceil(count + to) - static_cast<double>(next.value) >= 2;
    }

    void move_to(double c, double to) {
        // the server folds its slack a fifth a command: after a lattice step the slack is read again once it has settled
        if (std::fabs(to - place) > 0.2) {
            settle = kLatticeSettle;
            settle_tick = next.value;
        }
        place = to;
        kappa = c + place;
        ++stats.clock_placements;
        core::counter("net.repl.client.clock_placements", "net", 1);
    }

    // Locked, the count is the client's own time plus `kappa`, its boundary mid-gap (manual 27, "The count's frame lattice").
    void lattice(double c, double count) {
        lead_step = 0;
        // frames that skip ticks have no step pairs to cure and no slack to read: for their hold the count is the target's
        if (now_or(clock) < skip_until) {
            if (place != 0 && !makes_pair(count, 0)) move_to(c, 0);
            if (place == 0) {
                locked = false;
                kappa = c;
                quick = kLatticeFrames;
                unlocked_frames = strays_run = 0;
                slack_pending = false;
                return;
            }
        }
        if (locked) place = kappa - c;
        else kappa = c + place;
        const auto frac = [](double x) { return x - std::floor(x); };
        // a frame off the lattice is left out; frames off it in a row mean the lattice moved, and the window starts again from them
        if (locked && win_n > 1) {
            const double mine = frac(win_v[win_n - 1] + kappa);
            double nearest = 1;
            for (std::uint32_t j = 0; j + 1 < win_n; ++j) {
                if (win_stray[j] != 0) continue;
                const double d = std::fabs(mine - frac(win_v[j] + kappa));
                nearest = std::min(nearest, std::min(d, 1 - d));
            }
            if (nearest > kLatticeFit) {
                win_stray[win_n - 1] = 1;
                if (++strays_run >= kLatticeStrays) {
                    for (std::uint32_t j = 0; j < strays_run; ++j) {
                        win_v[j] = win_v[win_n - strays_run + j];
                        win_snaps[j] = win_snaps[win_n - strays_run + j];
                        win_stray[j] = 0;
                    }
                    win_n = strays_run;
                    strays_run = 0;
                    locked = false;
                    quick = kLatticeFrames;
                    unlocked_frames = 0;
                }
            } else {
                strays_run = 0;
            }
        }
        const std::uint32_t need = locked ? 2 : quick > 0 ? kLatticeLeast / 2 : kLatticeLeast;
        if (!locked && quick > 0) --quick;
        std::array<double, kLatticeFrames> x{}, xs{};
        std::uint32_t used = 0;
        double after = 1, before = 1;
        for (std::uint32_t j = 0; j < win_n; ++j) {
            x[j] = frac(win_v[j] + kappa);
            if (win_stray[j] != 0) continue;
            xs[used++] = x[j];
            after = std::min(after, x[j]);
            before = std::min(before, 1 - x[j]);
        }
        const double arc = after + before;
        const bool clear = arc >= (locked ? kLatticeGap / 2 : kLatticeGap) && std::min(after, before) >= arc * kLatticeKeep;
        const double low = std::max(-1.0, 0.5 - lead);
        const std::uint32_t doubles_now = doubles_at(kappa);
        // what asks for a lattice step: a placement out of its range, else the slack error
        int way = 0;
        bool forced = false;
        if (locked && place > 0.5) {
            way = -1;
            forced = true;
        } else if (locked && place < low) {
            way = 1;
            forced = true;
        } else if (locked && slack_pending && std::fabs(slack_error) > kLatticeMargin) {
            way = slack_error > 0 ? 1 : -1;
        }
        if (locked && clear && doubles_now < 2 && way == 0) {
            slack_pending = false;
            return;
        }
        std::sort(xs.begin(), xs.begin() + static_cast<std::ptrdiff_t>(used));
        // the gaps both halves of the window stand at: each as the move of the count that puts the boundary in its middle
        std::array<double, 8> gaps{};
        std::uint32_t gap_count = 0;
        bool own = false, home = false;
        double own_move = 0;
        for (std::uint32_t j = 0; j < used && win_n >= need; ++j) {
            const double a = xs[j], b = j + 1 < used ? xs[j + 1] : xs[0] + 1;
            if (b - a < kLatticeGap) continue;
            const double middle = (a + b) / 2;
            bool stands = true;
            for (std::uint32_t h = 0; h < 2; ++h) {
                double back = 1, fwd = 1;
                for (std::uint32_t k = h == 0 ? 0 : win_n / 2; k < (h == 0 ? win_n / 2 : win_n); ++k) {
                    if (win_stray[k] != 0) continue;
                    back = std::min(back, frac(middle - x[k]));
                    fwd = std::min(fwd, frac(x[k] - middle));
                }
                stands = stands && back - (b - a) / 2 <= kLatticeStill && fwd - (b - a) / 2 <= kLatticeStill;
            }
            if (!stands) continue;
            double shift = j + 1 == used ? middle - 1 : middle;  // the gap that wraps holds the boundary, at 0
            if (shift > 0.5) shift -= 1;
            if (j + 1 == used && locked) {
                own = true;
                own_move = -shift;
            } else if (gap_count < gaps.size()) {
                if (j + 1 == used) {
                    home = true;
                    own_move = -shift;
                }
                gaps[gap_count++] = -shift;
            }
        }
        // a placement by its intake: fewest states two at once, then the fewest frames a snapshot waits for its step, then the nearest
        struct Pick {
            bool found = false;
            double move = 0;
            std::uint32_t doubles = 0, wait = 0;
        };
        const auto better = [](std::uint32_t d, std::uint32_t w, double move, const Pick& b) {
            if (!b.found || d != b.doubles) return !b.found || d < b.doubles;
            if (w + 2 < b.wait) return true;
            return w <= b.wait + 2 && std::fabs(move) < std::fabs(b.move);
        };
        const auto intake_of = [&](double move, std::uint32_t& w) { return intake_at(c + place + move, w); };
        std::uint32_t own_wait = 0;
        if (locked) (void)intake_at(kappa, own_wait);
        Pick best;
        const auto offer = [&](double move) {
            std::uint32_t w = 0;
            const std::uint32_t d = intake_of(move, w);
            if (better(d, w, move, best)) best = Pick{true, move, d, w};
        };
        if (!locked) {
            // a client that sends inputs locks once its slack is read and the lead's loop has come to rest
            if (win_n >= need && gap_count > 0 && (command_groups == 0 || (slack_seen && rest_run >= kLatticeRested))) {
                // another gap than the boundary's own is taken at or behind the count: the slack asks for a step if it needs one
                for (std::uint32_t g = 0; g < gap_count; ++g) offer(gaps[g] > 1.0 / 16 ? gaps[g] - 1 : gaps[g]);
                // the gap the count's boundary stands in keeps every frame's tick unless it takes states two at once and another fewer
                if (home) {
                    std::uint32_t w = 0;
                    const std::uint32_t d = intake_of(own_move, w);
                    if (d < 2 || d <= best.doubles) best = Pick{true, own_move, d, w};
                }
                double to = place + best.move;
                // the placement lands inside its range
                if (to > 0.5 - kLatticeLand) to -= std::ceil(to - (0.5 - kLatticeLand));
                if (to <= low + kLatticeLand - 1e-9) to += std::ceil(low + kLatticeLand - to);
                if (makes_pair(count, to)) return;
                bool later = false;
                for (std::uint32_t j = 0; j < win_n; ++j) later = later || std::floor(win_v[j] + c + to) < std::floor(win_v[j] + c + place);
                locked = true;
                settle = later ? kLatticeSettle : 0;
                settle_tick = next.value;
                quick = unlocked_frames = strays_run = 0;
                moves_wait = 0;
                moves_back = 32;
                slack_pending = false;
                move_to(c, to);
                return;
            }
            // no lattice for a window: the placement goes into the lead with commands, to nothing without
            if (++unlocked_frames == kLatticeFrames && place != 0) {
                if (slack_seen) {
                    lead = std::clamp(lead + place, 0.5, 32.0);
                    place = 0;
                    kappa = c;
                } else if (!makes_pair(count, 0)) {
                    move_to(c, 0);
                } else {
                    --unlocked_frames;
                }
            }
            // two states at once in the window: the first of four placements that takes none, each next move waiting twice as long
            if (moves_wait > 0) --moves_wait;
            if (win_n >= kLatticeLeast && doubles_now >= 2 && unlocked_frames >= kLatticeFrames && moves_wait == 0) {
                for (const double to : {0.0, -0.25, 0.25, -0.5}) {
                    if (to == place || doubles_at(c + to) != 0 || makes_pair(count, to)) continue;
                    move_to(c, to);
                    moves_back = std::min<std::uint32_t>(moves_back * 2, 1u << 16);
                    moves_wait = moves_back;
                    break;
                }
            }
            return;
        }
        if (!own && gap_count == 0) {
            // no gap stands: the lock is given up, the placement as above
            locked = false;
            slack_pending = false;
            unlocked_frames = kLatticeFrames - 1;
            return;
        }
        double move = 0;
        bool moves = false, by_slack = false;
        for (std::uint32_t g = 0; g < gap_count; ++g) offer(gaps[g]);
        if (!own) {
            moves = best.found;
            move = best.move;
        } else if (best.found && doubles_now >= 2 && best.doubles == 0) {
            // another gap takes the states one at a time where this one does not
            moves = true;
            move = best.move;
        } else if (way != 0) {
            // a lattice step among the placements whose intake is no worse, the nearest in its direction
            Pick step;
            const auto reach = [&](double m) {
                if (m * way < 0.1) return;
                std::uint32_t w = 0;
                const std::uint32_t d = intake_of(m, w);
                if (d > std::max<std::uint32_t>(doubles_now, 1) || w > own_wait + 2) return;
                if (!step.found || std::fabs(m) < std::fabs(step.move)) step = Pick{true, m, d, w};
            };
            for (const double k : {-3.0, -2.0, -1.0, 0.0, 1.0, 2.0, 3.0}) {
                for (std::uint32_t g = 0; g < gap_count; ++g) reach(gaps[g] + k);
                if (k != 0) reach(own_move + k);
            }
            if (step.found && (forced || std::fabs(slack_error) > std::fabs(step.move) / 2 + kLatticeMargin)) {
                moves = true;
                move = step.move;
                by_slack = !forced;
            } else if (!clear) {
                moves = true;
                move = own_move;
            }
        } else if (!clear) {
            moves = true;
            move = own_move;
        }
        if (moves && makes_pair(count, place + move)) return;
        slack_pending = false;
        if (moves && by_slack) {
            // the slack's lattice step is a step of the lead: count and target move together, the placement stays
            lead_step = std::clamp(lead + move, 0.5, 32.0) - lead;
            lead += lead_step;
            kappa += lead_step;
            settle = kLatticeSettle;
            settle_tick = next.value;
            ++stats.clock_placements;
            core::counter("net.repl.client.clock_placements", "net", 1);
        } else if (moves && std::fabs(move) > 1e-9) {
            move_to(c, place + move);
        }
    }

    // The server's packets say that its owner stands: the game reads it in a step, from kStandingTold on, and again when it runs.
    void tell_standing() {
        const std::int64_t stood = transport.server_stood_ns();
        if (!world.alive(conn) || (stood < 0 ? !standing_told : !standing_told && stood < kStandingTold)) return;
        if (!standing_told) {
            standing_told = true;
            world.add(conn, ecs::type_id<NetServerStanding>());
            connection_events.push_back(NetConnectionEvent{conn, conn_id, NetLinkState::Standing, NetDisconnectReason::None, 0});
            core::emit(core::Severity::Info, "replication", detail::server_stands_line(conn_id));
        }
        if (stood >= 0) {
            stood_seconds = static_cast<float>(static_cast<double>(stood) / 1e9);
            world.get<NetServerStanding>(conn)->seconds = stood_seconds;
            return;
        }
        core::emit(core::Severity::Info, "replication", detail::server_runs_line(conn_id, stood_seconds));
        connection_events.push_back(NetConnectionEvent{conn, conn_id, NetLinkState::Resumed, NetDisconnectReason::None, 0});
        forget_standing();
    }
    void forget_standing() {
        standing_told = false;
        if (world.alive(conn) && world.has<NetServerStanding>(conn)) world.remove(conn, ecs::type_id<NetServerStanding>());
    }

    // While the server stands this clock stands with it: nothing is predicted for ticks it never takes, and the game goes on from here.
    [[nodiscard]] bool stands_with_server(std::int64_t frame_ns) {
        const std::int64_t stood = synced ? transport.server_stood_ns() : -1;
        if (stood < 0) return false;
        base_ns += frame_ns;
        epoch_ns += frame_ns;
        last_arrival = 0;
        if (standing_told && world.alive(conn)) world.get<NetServerStanding>(conn)->seconds = stood_seconds = static_cast<float>(static_cast<double>(stood) / 1e9);
        return true;
    }

    // Between two servers and until the lead is the usual one again the count runs by the clock: whole and part go on from the frame before.
    std::uint32_t count_on(double passed, std::int64_t reach, std::uint32_t cap) {
        const double before = run.count;
        run.count += passed;
        frame_ticks = passed;
        run.over = 0;
        if (synced && !run.on) {
            const double raw = offset + clock_rtt() / 2;
            if (!held_set || std::fabs(held - raw) > 0.25) {
                held = raw;
                held_set = true;
            }
            const double usual = static_cast<double>(base_tick) + ticks_at(held + lead, base_ns, reach + 1, hz());
            const double over = run.count - usual;
            run.count -= std::clamp(over, -kRunOnSlew * passed, kRunOnSlew * passed);
            run.over = run.count - usual;
            if (std::fabs(run.over) < 1e-6) {
                run.counting = false;
                run.over = 0;
                forget_lattice();
            }
        }
        frame_count = run.count;
        run.moved = run.count - before;
        double behind = std::ceil(run.count) - static_cast<double>(next.value);
        if (!(behind >= 1)) return 0;
        if (behind > cap) {
            const auto skip = core::saturate_cast<std::uint32_t>(behind - cap);
            next = NetTick{next.value + skip};
            stats.skipped_ticks += skip;
            core::counter("net.repl.client.skipped_ticks", "net", skip);
            behind = cap;
        }
        steps_left = core::saturate_cast<std::uint32_t>(behind);
        return steps_left;
    }

    std::uint32_t count_steps(std::int64_t now, std::int64_t reach) {
        const std::uint32_t cap = std::max<std::uint32_t>(1, world.get_read<NetTickRate>(singleton)->max_steps_per_frame);
        const std::int64_t tick_ns = 1'000'000'000 / std::max<std::uint32_t>(1, sim.clock().base_hz);
        const std::int64_t frame_stall_ns = std::min<std::int64_t>(static_cast<std::int64_t>(std::min<std::uint32_t>(cap, 1000)) * tick_ns, 250'000'000);
        const std::int64_t frame_ns = last_frame_ns >= 0 && now > last_frame_ns ? now - last_frame_ns : 0;
        last_frame_ns = now;
        frame_start_ns = now;
        frame_owed = frame_took = 0;
        in_frame = false;
        steps_left = 0;
        auto note_frame = [&](std::uint32_t owed, std::uint32_t took) {
            frame_owed = owed;
            frame_took = took;
            if (took > 0) ++step_frame_seq;
            if (frame_ns > frame_stall_ns && owed > 0) recent_stall = FrameStall{now, frame_ns, owed, took, step_frame_seq};
        };
        const double passed = count_reach != 0 ? std::max(0.0, static_cast<double>(reach - count_reach) * hz() / 1e9) : 0;
        count_reach = reach;
        run.moved = -1;
        if (stands_with_server(frame_ns)) {
            // one step lets the systems read it; between two servers nothing holds the count
            const std::uint32_t due = !standing_told && transport.server_stood_ns() >= kStandingTold ? 1 : 0;
            steps_left = due;
            in_frame = due > 0;
            note_frame(due, due);
            return due;
        }
        if (frame_ns > kOwnStand) resumed_at = 0;
        if (run.counting) {
            const std::uint32_t due = count_on(passed, reach, cap);
            note_frame(due, due);
            return due;
        }
        if (!synced) {
            const auto due = static_cast<std::uint32_t>(local.due(now, reach, sim.clock().base_hz, cap));
            const std::uint32_t owed = std::max(due, static_cast<std::uint32_t>(std::min<std::int64_t>(frame_ns / tick_ns, std::numeric_limits<std::uint32_t>::max())));
            note_frame(owed, due);
            return due;
        }
        // sample noise and the estimate's fall move nothing: the count follows a change of a quarter tick in one step
        const double raw = offset + clock_rtt() / 2;
        if (!held_set || std::fabs(held - raw) > 0.25) {
            held = raw;
            held_set = true;
        }
        double ticks = ticks_at(held + lead, base_ns, reach + 1, hz());
        if (!epoch_set) {
            epoch_ns = reach;
            epoch_set = true;
        }
        const double v = static_cast<double>(reach - epoch_ns) * hz() / 1e9;
        if (win_n > 0) win_snaps[win_n - 1] = static_cast<std::uint8_t>(std::min<std::uint32_t>(255, polled_snapshots));
        // a frame without a step counted what was left already
        polled_snapshots = frame_began ? 0 : left_snapshots;
        frame_began = true;
        if (win_n >= kLatticeFrames) {
            for (std::uint32_t j = 1; j < win_n; ++j) {
                win_v[j - 1] = win_v[j];
                win_snaps[j - 1] = win_snaps[j];
                win_stray[j - 1] = win_stray[j];
            }
            --win_n;
        }
        frame_ticks = win_n > 0 ? v - win_v[win_n - 1] : 1;
        win_v[win_n] = v;
        win_snaps[win_n] = 0;
        win_stray[win_n] = 0;
        ++win_n;
        const double c = static_cast<double>(base_tick) + ticks - v;
        lattice(c, static_cast<double>(base_tick) + ticks);
        stats.clock_placement_ticks = place;
        stats.clock_locked = locked;
        if (!locked) ++stats.clock_unlocked_frames;
        ticks += place + lead_step;
        frame_count = static_cast<double>(base_tick) + ticks;
        stats.clock_margin_ticks = std::fabs(ticks - std::round(ticks));
        const double want = static_cast<double>(base_tick) + std::ceil(ticks) - 1;
        double behind = want - static_cast<double>(next.value) + 1;
        // not at rest: a frame under a tick and a half that owes two steps or more runs one fewer, at most a tick behind
        if ((!locked || strays_run > 0) && behind >= 2 && behind <= cap && frame_ticks < 1.5) behind -= 1;
        if (behind < -64) {
            next.value = core::saturate_cast<std::uint32_t>(std::max(1.0, want));  // far ahead: jump back instead of standing for seconds
            note_frame(1, 1);
            in_frame = true;
            return 1;
        }
        if (!(behind >= 1)) return 0;
        const std::uint32_t owed = core::saturate_cast<std::uint32_t>(behind);
        if (behind > cap) {
            // the oldest owed ticks are skipped and the newest `cap` run up to the target: their inputs can still reach the server
            const auto skip = core::saturate_cast<std::uint32_t>(behind - cap);
            next = NetTick{next.value + skip};
            stats.skipped_ticks += skip;
            core::counter("net.repl.client.skipped_ticks", "net", skip);
        }
        if (behind > cap) {
            // this frame's arrivals come after its count, so the transport's round trip is still the one before the skip
            if (now_or(clock) >= skip_until) skip_rtt = rtt_ticks();
            skip_until = now_or(clock) + tick_ns * static_cast<std::int64_t>(sim.clock().base_hz);
        }
        steps_left = core::saturate_cast<std::uint32_t>(std::min<double>(behind, cap));
        note_frame(owed, steps_left);
        in_frame = steps_left > 0;
        return steps_left;
    }
};

namespace {
void client_receive(ecs::World&, const sim::Tick&, void* user) { static_cast<ClientReplication::Impl*>(user)->receive(); }
void client_input(ecs::World&, const sim::Tick&, void* user) { static_cast<ClientReplication::Impl*>(user)->input(); }
void client_send(ecs::World&, const sim::Tick&, void* user) { static_cast<ClientReplication::Impl*>(user)->send(); }
}  // namespace

ClientReplication::ClientReplication(ecs::World& world, sim::Simulation& simulation, net::Client& transport, ClientConfig config,
                                     std::function<std::int64_t()> clock)
    : impl_((scene::link_builtin_components(), std::make_unique<Impl>(world, simulation, transport, config, std::move(clock)))) {
    impl_->self = this;
    impl_->protection = std::make_unique<Protection>(nullptr, this);
    sim::System r = sim::declared("net.client.receive");
    r.main = &client_receive;
    r.user = impl_.get();
    (void)simulation.add(std::move(r));
    sim::System i = sim::declared("net.client.input");
    i.main = &client_input;
    i.user = impl_.get();
    (void)simulation.add(std::move(i));
    sim::System s = sim::declared("net.client.send");
    s.main = &client_send;
    s.user = impl_.get();
    (void)simulation.add(std::move(s));
    bind_world(world, nullptr, this);
}

Protection& ClientReplication::protection() noexcept { return *impl_->protection; }
ClientReplication::~ClientReplication() { impl_->protection->stop(); unbind_world(impl_->world_id); }

ecs::World& ClientReplication::world() noexcept { return impl_->world; }
sim::Simulation& ClientReplication::simulation() noexcept { return impl_->sim; }
net::Client& ClientReplication::transport() noexcept { return impl_->transport; }
const ClientConfig& ClientReplication::config() const noexcept JAGE_LIFETIMEBOUND { return impl_->config; }
std::span<const std::uint8_t> ClientReplication::prepare_version() { return impl_->prepare_version(); }
void ClientReplication::hold_version() noexcept { impl_->version_sent = false; }
bool ClientReplication::version_sent() const noexcept { return impl_->version_sent; }
void ClientReplication::begin_switch(NetTick from) { impl_->begin_switch(from); }
void ClientReplication::begin_rejoin() { impl_->begin_rejoin(); }
void ClientReplication::set_session(std::uint64_t session) noexcept { impl_->set_session(session); }

ecs::Entity ClientReplication::spawn_predicted(std::uint64_t type) {
    Impl& m = *impl_;
    GhostType* t = m.types.find(type);
    if (t == nullptr || !m.world.alive(t->prefab) || !m.current.valid()) return {};
    const ecs::Entity e = ecs::instantiate_subtree(m.world, t->prefab);
    if (!e.valid()) return {};
    if (m.world.has<NetGhostPrefab>(e)) m.world.remove(e, ecs::type_id<NetGhostPrefab>());
    m.world.set_enabled(e, true);
    const ecs::TypeId marks[] = {ecs::type_id<NetGhost>(), ecs::type_id<NetPredictedSpawn>(), ecs::type_id<NetOwnedLocally>(), ecs::type_id<NetPredicted>(),
                                 ecs::type_id<Simulated>()};
    for (const ecs::TypeId k : marks)
        if (!m.world.has(e, k)) (void)m.world.add(e, k);
    NetGhost* g = m.world.get<NetGhost>(e);
    g->id = 0;
    g->type = type;
    g->spawn_tick = m.current;
    g->mode = NetGhostMode::Predicted;
    m.world.get<NetPredictedSpawn>(e)->tick = m.current;
    m.predicted_spawns.push_back(PredictedSpawn{e, type, m.current});
    return e;
}

bool ClientReplication::register_prefab(ecs::Entity prefab, const GhostConfig& config) {
    ecs::World& w = impl_->world;
    if (!w.alive(prefab) || config.name.empty()) return false;
    if (has_nested_ghost(w, prefab, config.name)) return false;
    check_traversal_prefab(w, prefab, config.name);
    // the top bit marks an ad hoc type on the wire, so a registered name's hash never carries it
    const std::uint64_t hash = core::fnv1a64(config.name) & ~(std::uint64_t{1} << 63);
    if (!w.has<NetGhost>(prefab)) w.add(prefab, ecs::type_id<NetGhost>());
    if (!w.has<NetGhostPrefab>(prefab)) w.add(prefab, ecs::type_id<NetGhostPrefab>());
    w.get<NetGhost>(prefab)->type = hash;
    w.get<NetGhostPrefab>(prefab)->type = hash;
    w.set_enabled(prefab, false);
    mark_prefab_descendants(w, prefab);
    std::vector<ecs::TypeId> all;
    entity_components(w, prefab, all);
    std::vector<std::uint64_t> replicated;
    replicated_components(all, replicated);
    (void)impl_->types.add(hash, config.name, prefab, config, std::move(replicated), false);
    return true;
}

ecs::Entity ClientReplication::ghost_entity(std::int32_t ghost_id) const noexcept {
    return ecs::Entity::from_id(impl_->from_wire(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ghost_id))));
}
GhostInfo ClientReplication::ghost_info(ecs::Entity e) const {
    GhostInfo info;
    for (const auto& [id, g] : impl_->ghosts) {
        if (g.entity != e) continue;
        info.ghost = true;
        info.id = id;
        info.type = g.type != nullptr ? g.type->name : std::string();
        info.mode = g.mode;
        info.owner = g.owner;
        info.predicted = g.predicted;
        info.enabled = impl_->world.enabled(g.entity);
        info.held = g.count;
        info.capacity = g.size();
        if (g.count != 0) {
            info.newest_tick = g.newest().tick;
            info.image_bytes = g.newest().image.size();
        }
        break;
    }
    return info;
}

std::span<const std::uint8_t> ClientReplication::last_commands() const noexcept JAGE_LIFETIMEBOUND { return impl_->last_commands; }

ecs::Entity ClientReplication::connection() const noexcept { return impl_->conn; }
bool ClientReplication::send_voice(std::uint32_t sequence, std::span<const std::uint8_t> opus) {
    if (opus.empty() || opus.size() > kVoiceBytes || !impl_->welcomed || !impl_->world.has<NetInGame>(impl_->conn)) return false;
    std::array<std::uint8_t, kVoiceBytes + 4> out;
    for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(sequence >> (8 * i));
    std::copy(opus.begin(), opus.end(), out.begin() + 4);
    return impl_->transport.send(kChannelVoice, {out.data(), opus.size() + 4}) == net::SendResult::Queued;
}
std::vector<VoicePacket> ClientReplication::take_voice() {
    std::vector<VoicePacket> result;
    result.swap(impl_->voice);
    return result;
}
std::int32_t ClientReplication::connection_id() const noexcept { return impl_->conn_id; }
std::span<const NetConnectionEvent> ClientReplication::connection_events() const noexcept JAGE_LIFETIMEBOUND { return impl_->connection_events; }

NetConnectionInfo ClientReplication::connection_info() const {
    NetConnectionInfo out;
    out.id = impl_->conn_id;
    out.newest_snapshot = impl_->newest_snapshot;
    out.snapshots = impl_->stats.snapshots;
    out.transport = impl_->transport.connection_stats();
    return out;
}

void ClientReplication::close(NetDisconnectReason reason) { impl_->close(reason); }
NetVersionStatus ClientReplication::version_status() const noexcept { return impl_->version_status; }
void ClientReplication::clear_version_refusal() {
    impl_->version_status = NetVersionStatus::None;
    impl_->refusal_text.clear();
}
bool ClientReplication::check_protocol(std::uint64_t local, std::uint64_t target) {
    impl_->version_status = detail::protocol_status(local, target);
    impl_->refusal_text = detail::version_advice(impl_->version_status);
    return impl_->version_status == NetVersionStatus::None;
}
const std::string& ClientReplication::version_refusal_text() const noexcept { return impl_->refusal_text; }
bool ClientReplication::send_event(std::uint64_t type, const void* value, bool reliable) { return impl_->send_event_value(type, value, reliable, true); }
std::span<const ReceivedEvent> ClientReplication::received() const noexcept JAGE_LIFETIMEBOUND { return impl_->received; }
NetTick ClientReplication::predicted_tick() const noexcept { return impl_->synced ? impl_->next : NetTick{}; }
std::uint32_t ClientReplication::steps_due(std::int64_t now_ns, std::int64_t reach_ns) noexcept { return impl_->steps_due(now_ns, reach_ns); }
void ClientReplication::take_arrivals() { impl_->take_arrivals(); }
void ClientReplication::read_close() { impl_->read_close(); }
void ClientReplication::update_transport(std::int64_t now_ns) { impl_->update_transport(now_ns); }
void ClientReplication::discard_arrivals() {
    impl_->arrival_count = 0;
    impl_->arrival_bytes = 0;
    impl_->left_snapshots = 0;
}
void ClientReplication::set_transport_clock(std::function<std::int64_t()> clock) { impl_->transport_clock = std::move(clock); }
bool ClientReplication::synchronised() const noexcept { return impl_->synced; }

InputHistory* ClientReplication::input_history(ecs::Entity e, std::uint64_t type, bool create) JAGE_LIFETIMEBOUND {
    const auto it = impl_->inputs.find(e.id() ^ type);
    if (it != impl_->inputs.end() && it->second.entity.id() == e.id()) return &it->second.history;
    if (!create || schema::find_type(type) == nullptr) return nullptr;
    auto& s = impl_->inputs[e.id() ^ type];
    s = InputSlot{e, InputHistory(type, 128), true};  // a stream the game writes itself is sent like a sampled one
    return &s.history;
}

void ClientReplication::input_value(std::uint64_t type, std::span<const std::uint8_t> image, void* out) const {
    const Program* p = full_program(type);
    const schema::Type* t = schema::find_type(type);
    if (p == nullptr || t == nullptr || out == nullptr || image.size() < t->size || !defaults_copy_as_bytes(type)) return;
    std::memcpy(out, t->defaults, t->size);
    restore(*p, image.data(), out, impl_.get());
}

void ClientReplication::input_image(std::uint64_t type, const void* value, std::vector<std::uint8_t>& out) const {
    out.clear();
    if (const Program* p = full_program(type); p != nullptr && value != nullptr) {
        std::vector<NonFiniteLane> found;
        capture(*p, value, out, impl_.get(), &found);
        if (!found.empty()) impl_->non_finite.tell(ecs::Entity{}, "client", impl_->stats.non_finite_sent, found);
    }
}

const ClientStats& ClientReplication::stats() const noexcept JAGE_LIFETIMEBOUND { return impl_->stats; }
std::span<const std::uint8_t> ClientReplication::layer_states() const noexcept JAGE_LIFETIMEBOUND { return impl_->layer_states; }
NetTick ClientReplication::layer_tick() const noexcept { return impl_->layer_tick; }
void ClientReplication::defer_event_expiry(bool defer) { impl_->defer_expiry = defer; }
void ClientReplication::present_begin(double frame_seconds) { impl_->present_begin(frame_seconds); }
void ClientReplication::present_end() { impl_->present_end(); }
double ClientReplication::drawn_part() const noexcept { return impl_->drawn_part; }

bool ClientReplication::simulated_pose(ecs::Entity e, scene::Transform& out) const {
    for (const Impl::Presented& p : impl_->presented)
        if (p.entity == e) {
            out = p.simulated;
            return true;
        }
    return false;
}

const std::uint8_t* ClientReplication::received_image(std::int32_t ghost, std::uint64_t component) const {
    const auto it = impl_->ghosts.find(ghost);
    if (it == impl_->ghosts.end() || it->second.count == 0 || it->second.type == nullptr) return nullptr;
    const std::vector<std::uint64_t>& components = it->second.type->components;
    const auto at = std::find(components.begin(), components.end(), component);
    const std::vector<std::uint8_t>& image = it->second.newest().image;
    if (at == components.end() || image.empty()) return nullptr;
    const auto index = static_cast<std::uint32_t>(at - components.begin());
    return (image_mask(image.data()) >> index & 1u) != 0 ? image_part(image.data(), index) : nullptr;
}

bool ClientReplication::correction_offset(ecs::Entity e, schema::Vec3& position, schema::Quat& rotation) const {
    for (const std::int32_t id : impl_->fading) {
        const auto it = impl_->ghosts.find(id);
        if (it == impl_->ghosts.end() || it->second.entity != e) continue;
        position = it->second.fade_position;
        rotation = it->second.fade_rotation;
        return true;
    }
    return false;
}

std::vector<GhostTypeStats> ClientReplication::type_stats() const {
    std::vector<GhostTypeStats> out;
    for (const auto& t : impl_->types.all()) out.push_back(detail::type_stats_of(*t));
    return out;
}

std::vector<CorrectionField> ClientReplication::correction_fields() const {
    std::vector<CorrectionField> out;
    for (const auto& t : impl_->types.all())
        for (std::uint32_t slot = 0; slot < t->corrections.size(); ++slot) {
            const detail::CorrectionCount& c = t->corrections[slot];
            if (c.first == 0) continue;
            CorrectionField f;
            f.type = t->name;
            if (!detail::correction_slot_name(*t, slot, f.component, f.field, f.step)) continue;
            f.first = c.first;
            f.near_step = c.near_step;
            f.max_difference = c.max_gap;
            out.push_back(std::move(f));
        }
    std::stable_sort(out.begin(), out.end(), [](const CorrectionField& a, const CorrectionField& b) { return a.first > b.first; });
    return out;
}

void ClientReplication::reset_correction_fields() noexcept {
    for (const auto& t : impl_->types.all())
        for (detail::CorrectionCount& c : t->corrections) c = detail::CorrectionCount{};
}

void ClientReplication::hold_prediction(bool on) { impl_->hold_prediction(on); }
void ClientReplication::set_correction_log(bool on) noexcept { impl_->config.correction_log = on; }
void ClientReplication::set_draw_between_steps(bool on) noexcept {
    // the drawn time stood while it was off: it begins at its estimates again
    if (on && !impl_->config.draw_between_steps) impl_->own_line.set = impl_->view_line.set = false;
    impl_->config.draw_between_steps = on;
}

scene::WorldSpace ClientReplication::world_space() const noexcept {
    return impl_->server_world_space != scene::WorldSpace::Local ? impl_->server_world_space : scene::world_space(impl_->world);
}

namespace {
std::atomic<bool> g_correction_log{false};
}  // namespace

void set_correction_log(bool on) noexcept { g_correction_log.store(on, std::memory_order_relaxed); }
bool correction_log() noexcept { return g_correction_log.load(std::memory_order_relaxed); }

std::string correction_table_text(std::span<const CorrectionField> rows) {
    std::string out;
    std::size_t type = 4, field = 5;
    for (const CorrectionField& r : rows) {
        type = std::max(type, r.type.size());
        field = std::max(field, r.component.size() + 1 + r.field.size());
    }
    char line[128];
    auto pad = [&](std::string_view text, std::size_t width) {
        out += text;
        out.append(width + 2 - std::min(width, text.size()), ' ');
    };
    pad("type", type);
    pad("field", field);
    out += "   first  near the step  largest difference        step\n";
    for (const CorrectionField& r : rows) {
        pad(r.type, type);
        pad(r.component.empty() ? r.field : r.component + "." + r.field, field);
        std::snprintf(line, sizeof line, "%8llu  %13llu  %18.9g  %10.9g\n", static_cast<unsigned long long>(r.first), static_cast<unsigned long long>(r.near_step), r.max_difference, r.step);
        out += line;
    }
    if (rows.empty()) out += "(no correction counted)\n";
    return out;
}

}  // namespace jage::replication

JAGE_SYSTEM("net.client.receive", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN).doc("the client's first system of a step: snapshots, events, the clock, reconciliation with resimulation of the Predicted group, interpolation");
}
JAGE_SYSTEM("net.client.input", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MAX).doc("after the game's Input systems: the owned input components into the input histories as running press totals");
}
JAGE_SYSTEM("net.client.send", "net") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(INT_MAX).doc("the client's last system of a step: events out, the prediction record, the commands with acknowledgements and redundant inputs");
}
