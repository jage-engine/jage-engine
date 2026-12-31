// Lag compensation: per tick the root pose and shape of every ghost by slot, rewound views by tick and fraction, capsule queries.
#include "jage/replication/lag.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/geo.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/interest.hpp"
#include "jage/scene/components.hpp"

namespace jage::replication {

namespace {

// A reach past a thousand kilometres tests every recorded ghost instead of the index.
constexpr double kScanBeyond = 1e6;
using V = schema::Vec3;
using Vd = schema::Vec3d;
using Qd = schema::Quatd;
// the queries in double: a shape's centre summed and the ray solved without float cancellation at kilometres
struct D {
    double x = 0, y = 0, z = 0;
};
D of(V v) noexcept { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
D of(Vd v) noexcept { return {v.x, v.y, v.z}; }
V to_float(D v) noexcept { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
Vd to_vec3d(D v) noexcept { return {v.x, v.y, v.z}; }
schema::Quat to_quat(Qd q) noexcept { return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)}; }
Qd to_quatd(schema::Quat q) noexcept { return {static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w)}; }
D plus(D a, D b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D minus(D a, D b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D scaled(D a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
double dot(D a, D b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
double length(D a) noexcept { return std::sqrt(dot(a, a)); }
float length(V a) noexcept { return static_cast<float>(length(of(a))); }
bool finite(D a) noexcept { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }
Vd lerp_d(Vd a, Vd b, double t) noexcept { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }

D rotate_d(const Qd& q, D v) noexcept {
    const D u{q.x, q.y, q.z};
    const D t = scaled(D{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x}, 2);
    return plus(plus(v, scaled(t, q.w)), D{u.y * t.z - u.z * t.y, u.z * t.x - u.x * t.z, u.x * t.y - u.y * t.x});
}

Qd nlerp_d(const Qd& a, Qd b, double t) noexcept {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = Qd{-b.x, -b.y, -b.z, -b.w};
    Qd q{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n > 0) q = Qd{q.x / n, q.y / n, q.z / n, q.w / n};
    return q;
}

D to_world_offset(const HitCandidate& c, D local_vec, scene::WorldSpace space) noexcept {
    const D r = rotate_d(c.world_rotation, local_vec);
    if (space != scene::WorldSpace::Geodetic) return r;
    const core::geo::LocalFrame here = core::geo::enu_frame_at(c.world_position);
    const core::Vec3d e = core::geo::mul_transposed(core::geo::engine_rotation(here), core::Vec3d{r.x, r.y, r.z});
    return {e.x, e.y, e.z};
}

// A posed capsule in double: a rig capsule in world space, or a sphere when a equals b.
struct Cap {
    D a, b;
    double r = 0;
    std::uint32_t zone = 0;
};
Cap pose(const HitCandidate& c, const HitCapsule& local, scene::WorldSpace space) noexcept {
    const D at = of(c.world_position);
    const double s = static_cast<double>(c.scale);
    return Cap{plus(at, to_world_offset(c, scaled(of(local.a), s), space)), plus(at, to_world_offset(c, scaled(of(local.b), s), space)),
               static_cast<double>(local.radius) * s, local.zone};
}

// The ray's entry into a sphere along a unit direction, with the discriminant r^2 - |m - b d|^2, which subtracts no squares of the
// distance; false when it misses within `max`, also for a NaN discriminant (a non-finite shape).
bool ray_sphere(D o, D d, D c, double r, double max, double& t) noexcept {
    const D m = minus(o, c);
    const double b = dot(m, d), cc = dot(m, m) - r * r;
    if (cc > 0 && b > 0) return false;
    const D p = minus(m, scaled(d, b));
    const double disc = r * r - dot(p, p);
    if (!(disc >= 0)) return false;
    t = std::max(0.0, -b - std::sqrt(disc));
    return t <= max;
}

// The ray's entry into a capsule: the cylinder's side, else the nearer end sphere.
bool ray_capsule(D o, D d, D a, D b, double r, double max, double& t) noexcept {
    const D ab = minus(b, a), ao = minus(o, a);
    const double len2 = dot(ab, ab);
    if (len2 <= 1e-12) return ray_sphere(o, d, a, r, max, t);
    const double abd = dot(ab, d), abo = dot(ab, ao);
    const double qa = len2 - abd * abd, qb = len2 * dot(ao, d) - abo * abd, qc = len2 * (dot(ao, ao) - r * r) - abo * abo;
    if (qc <= 0) {
        // the origin is within the infinite cylinder: inside the capsule when within the segment or an end sphere
        const double s = abo / len2;
        if (s >= 0 && s <= 1) {
            t = 0;
            return true;
        }
    } else if (qa > 1e-12) {
        const double disc = qb * qb - qa * qc;
        if (disc >= 0) {
            const double hit = (-qb - std::sqrt(disc)) / qa;
            const double s = abo + hit * abd;
            if (hit >= 0 && s >= 0 && s <= len2) {
                t = hit;
                return t <= max;
            }
        }
    }
    double ta = 0, tb = 0;
    const bool ha = ray_sphere(o, d, a, r, max, ta), hb = ray_sphere(o, d, b, r, max, tb);
    if (!ha && !hb) return false;
    t = ha && hb ? std::min(ta, tb) : (ha ? ta : tb);
    return true;
}

// The squared distance between two segments and the parameter on the first.
double segments(D p1, D q1, D p2, D q2, double& s) noexcept {
    const D d1 = minus(q1, p1), d2 = minus(q2, p2), r = minus(p1, p2);
    const double a = dot(d1, d1), e = dot(d2, d2), f = dot(d2, r);
    double t = 0;
    s = 0;
    if (a <= 1e-12 && e <= 1e-12) return dot(r, r);
    if (a <= 1e-12) {
        t = std::clamp(f / e, 0.0, 1.0);
    } else {
        const double c = dot(d1, r);
        if (e <= 1e-12) {
            s = std::clamp(-c / a, 0.0, 1.0);
        } else {
            const double b = dot(d1, d2), den = a * e - b * b;
            s = den > 1e-12 ? std::clamp((b * f - c * e) / den, 0.0, 1.0) : 0.0;
            t = (b * s + f) / e;
            if (t < 0) {
                t = 0;
                s = std::clamp(-c / a, 0.0, 1.0);
            } else if (t > 1) {
                t = 1;
                s = std::clamp((b - c) / a, 0.0, 1.0);
            }
        }
    }
    const D gap = minus(plus(p1, scaled(d1, s)), plus(p2, scaled(d2, t)));
    return dot(gap, gap);
}
}  // namespace

LagCompensation::LagCompensation(std::uint32_t ticks) : frames_(ticks < 2 ? 2 : ticks) {
    rig_start_.push_back(0);
    rig_start_.push_back(0);
    rig_bound_.push_back(0);
}

std::uint32_t LagCompensation::add_rig(std::span<const HitCapsule> capsules) {
    float bound = 0;
    for (const HitCapsule& c : capsules) {
        capsules_.push_back(c);
        bound = std::max(bound, std::max(length(c.a), length(c.b)) + c.radius);
    }
    rig_start_.push_back(static_cast<std::uint32_t>(capsules_.size()));
    rig_bound_.push_back(bound);
    return static_cast<std::uint32_t>(rig_bound_.size() - 1);
}

std::span<const HitCapsule> LagCompensation::rig(std::uint32_t id) const noexcept {
    if (id == 0 || id >= rig_bound_.size()) return {};
    return std::span<const HitCapsule>(capsules_).subspan(rig_start_[id], rig_start_[id + 1] - rig_start_[id]);
}

void LagCompensation::begin(NetTick tick, std::uint32_t slots) {
    follow_origin();
    base_ = count_ == 0 ? 0 : frames_[newest_ % frames_.size()].drift;
    Frame& f = frames_[tick.value % frames_.size()];
    f.tick = tick.value;
    f.drift = base_;
    f.bound = 0;
    if (f.bodies.size() < slots) {
        f.bodies.resize(slots);
        f.kept.resize(slots, 0);
    }
    for (std::uint32_t i = 0; i < f.slots; ++i) f.bodies[i].ghost = 0;
    f.slots = slots;
    f.unindexed.clear();
    f.changed.clear();
    if (last_.size() < slots) last_.resize(slots);
    // every query's scratch holds the whole history's ghosts, so no query allocates
    if (candidates_.capacity() < slots) {
        candidates_.reserve(slots);
        overlap_scratch_.reserve(slots);
        slots_.reserve(static_cast<std::size_t>(slots) * 2);
        saved_.reserve(slots);
        posed_.reserve(slots);
        held_.reserve(slots);
        stamp_.resize(slots, 0);
    }
    open_ = &f;
}

void LagCompensation::add(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3& position, const schema::Quat& rotation, float scale,
                          std::uint32_t rig, const NetHitShape& shape, bool indexed) {
    record(slot, e, ghost, Vd{static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)}, to_quatd(rotation), scale, rig, shape, indexed,
           world_ != nullptr && world_->has<ecs::Parent>(e));
}

void LagCompensation::add_world(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3d& position, const schema::Quatd& rotation, float scale,
                                std::uint32_t rig, const NetHitShape& shape, bool indexed) {
    record(slot, e, ghost, position, rotation, scale, rig, shape, indexed, true);
}

void LagCompensation::record(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3d& position, const schema::Quatd& rotation, float scale,
                             std::uint32_t rig, const NetHitShape& shape, bool indexed, bool kept) {
    Frame& f = *open_;
    if (slot >= f.slots) return;
    if (rig >= rig_bound_.size()) rig = 0;
    Body& b = f.bodies[slot];
    b = Body{position, rotation, shape.center, rig != 0 ? scale : shape.radius, rig, ghost, e};
    f.kept[slot] = kept ? 1 : 0;
    f.bound = std::max(f.bound, rig != 0 ? rig_bound_[rig] * scale : length(shape.center) + shape.radius);
    if (!indexed) f.unindexed.push_back(slot);
    const Frame* before = count_ == 0 ? nullptr : frame(f.tick - 1);
    if (before == nullptr || slot >= before->slots || before->bodies[slot].ghost != ghost) f.changed.push_back(slot);
    // the largest step of any ghost since its last record bounds how far a rewound root stands from where the index has it
    Last& last = last_[slot];
    if (last.ghost == ghost) f.drift = std::max(f.drift, base_ + length(minus(of(position), of(last.position))));
    last = Last{ghost, kept, position};
}

void LagCompensation::end() {
    if (open_ == nullptr) return;
    // the ghosts of the tick before that this one lacks (disabled, despawned) move unrecorded: the cull takes them
    if (const Frame* before = count_ == 0 ? nullptr : frame(open_->tick - 1); before != nullptr)
        for (std::uint32_t slot = 0; slot < before->slots; ++slot)
            if (before->bodies[slot].ghost != 0 && (slot >= open_->slots || open_->bodies[slot].ghost == 0)) open_->changed.push_back(slot);
    newest_ = open_->tick;
    count_ = std::min<std::uint32_t>(count_ + 1, static_cast<std::uint32_t>(frames_.size()));
    open_ = nullptr;
}

void LagCompensation::forget() noexcept {
    for (Frame& f : frames_) f.tick = 0;
    newest_ = 0;
    count_ = 0;
    open_ = nullptr;
}

void LagCompensation::use_index(const Interest* index, NetTick tick) noexcept {
    // a move pending is followed first, so the index given now is the frame the history is in
    follow_origin();
    index_stale_ = false;
    index_ = index;
    index_tick_ = tick;
    index_gap_ = 0;
}

const LagCompensation::Frame* LagCompensation::frame(std::uint32_t tick) const noexcept {
    if (count_ == 0 || tick == 0 || tick > newest_ || newest_ - tick >= count_) return nullptr;
    const Frame& f = frames_[tick % frames_.size()];
    return f.tick == tick ? &f : nullptr;
}

NetTick LagCompensation::oldest() const noexcept { return count_ == 0 ? NetTick{} : NetTick{newest_ - count_ + 1}; }
NetTick LagCompensation::newest() const noexcept { return count_ == 0 ? NetTick{} : NetTick{newest_}; }

NetTick LagCompensation::clamp(NetTick tick) const noexcept {
    if (count_ == 0) return tick;
    const std::uint32_t low = count_ > 1 ? newest_ - count_ + 2 : newest_;
    return NetTick{std::clamp(tick.value, low, newest_)};
}

NetTick LagCompensation::view_tick(const ecs::World& w, ecs::Entity shooter, NetTick now) const {
    const NetInterpolationDelay* d = w.get_read<NetInterpolationDelay>(shooter);
    const std::uint32_t delay = d != nullptr ? d->ticks : 0;
    return clamp(NetTick{now.value > delay ? now.value - delay : 1});
}

bool LagCompensation::candidate(const Frame& at, const Frame* before, std::uint32_t slot, float fraction, HitCandidate& out) const noexcept {
    if (slot >= at.slots) return false;
    const Body& b = at.bodies[slot];
    if (b.ghost == 0) return false;
    Vd wp = b.position;
    Qd wr = b.rotation;
    if (fraction < 1 && before != nullptr && slot < before->slots && before->bodies[slot].ghost == b.ghost) {
        const Body& p = before->bodies[slot];
        wp = lerp_d(p.position, b.position, static_cast<double>(fraction));
        wr = nlerp_d(p.rotation, b.rotation, static_cast<double>(fraction));
    }
    out = HitCandidate{b.entity, b.ghost, to_float(of(wp)), to_quat(wr), b.rig != 0 ? b.radius : 1, b.rig, b.rig != 0 ? 0 : b.radius, b.center, wp, wr};
    return true;
}

void LagCompensation::collect(NetTick tick, float fraction, const schema::Vec3d& center, double reach, ecs::Entity ignore) const {
    follow_origin();
    candidates_.clear();
    considered_ = 0;
    const Frame* at = frame(clamp(tick).value);
    if (at == nullptr) return;
    fraction = std::clamp(fraction, 0.0f, 1.0f);
    const Frame* before = fraction < 1 ? frame(at->tick - 1) : nullptr;
    const double need = reach + static_cast<double>(at->bound);
    auto take = [&](std::uint32_t slot) {
        HitCandidate c;
        ++considered_;
        if (!candidate(*at, before, slot, fraction, c) || c.entity == ignore) return;
        const D gap = minus(of(c.world_position), of(center));
        if (reach < 0 || dot(gap, gap) <= need * need) candidates_.push_back(c);
    };
    // an index from before a floating origin's move holds the old frame: a scan until the server gives the next
    const Frame* indexed = index_ != nullptr && !index_stale_ ? frame(index_tick_.value) : nullptr;
    // the index holds the roots of its tick: the rewound ones stand at most the drift between the two ticks from there
    double drift = indexed != nullptr ? std::fabs(at->drift - indexed->drift) : 0;
    if (indexed != nullptr && before != nullptr) drift = std::max(drift, std::fabs(before->drift - indexed->drift));
    const double radius = need + drift + static_cast<double>(index_gap_);
    if (indexed == nullptr || reach < 0 || !(radius < kScanBeyond)) {
        for (std::uint32_t slot = 0; slot < at->slots; ++slot) take(slot);
        return;
    }
    slots_.clear();
    index_->query_area_world(center, radius, slots_);
    if (stamp_.size() < at->slots) stamp_.resize(at->slots, 0);
    if (++generation_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), 0u);
        generation_ = 1;
    }
    for (const std::uint32_t slot : slots_)
        if (slot < at->slots && stamp_[slot] != generation_) {
            stamp_[slot] = generation_;
            take(slot);
        }
    auto once = [&](std::uint32_t slot) {
        if (slot < at->slots && stamp_[slot] != generation_) {
            stamp_[slot] = generation_;
            take(slot);
        }
    };
    for (const Frame* f : {at, indexed})
        for (const std::uint32_t slot : f->unindexed) once(slot);
    // a ghost that came or went between the view and the index's tick has no drift bound: tested by its slot
    const std::uint32_t low = std::min(before != nullptr ? before->tick : at->tick, indexed->tick), high = std::max(at->tick, indexed->tick);
    for (std::uint32_t t = low + 1; t <= high; ++t)
        if (const Frame* f = frame(t); f != nullptr)
            for (const std::uint32_t slot : f->changed) once(slot);
}

std::span<const HitCandidate> LagCompensation::gather(NetTick tick, float fraction, const schema::Vec3& center, float reach, ecs::Entity ignore) const {
    return gather_world(tick, fraction, Vd{static_cast<double>(center.x), static_cast<double>(center.y), static_cast<double>(center.z)}, static_cast<double>(reach), ignore);
}

std::span<const HitCandidate> LagCompensation::gather_world(NetTick tick, float fraction, const schema::Vec3d& center, double reach, ecs::Entity ignore) const {
    JAGE_PROFILE_ZONE("replication.lag.query", "net");
    ++queries_;
    collect(tick, fraction, center, reach < 0 ? 0.0 : reach, ignore);
    return candidates_;
}

HitCapsule LagCompensation::posed(const HitCandidate& c, const HitCapsule& local) noexcept {
    HitCandidate copy = c;
    if (copy.world_position.x == 0 && copy.world_position.y == 0 && copy.world_position.z == 0 && (c.position.x != 0 || c.position.y != 0 || c.position.z != 0)) {
        copy.world_position = {static_cast<double>(c.position.x), static_cast<double>(c.position.y), static_cast<double>(c.position.z)};
        copy.world_rotation = to_quatd(c.rotation);
    }
    const Cap w = pose(copy, local, scene::WorldSpace::Local);
    return HitCapsule{to_float(w.a), to_float(w.b), static_cast<float>(w.r), w.zone};
}

bool LagCompensation::position_world(NetTick tick, ecs::Entity e, schema::Vec3d& out) const {
    follow_origin();
    const Frame* f = frame(clamp(tick).value);
    if (f == nullptr) return false;
    for (std::uint32_t slot = 0; slot < f->slots; ++slot)
        if (f->bodies[slot].ghost != 0 && f->bodies[slot].entity == e) {
            out = f->bodies[slot].position;
            return true;
        }
    return false;
}

bool LagCompensation::position(NetTick tick, ecs::Entity e, schema::Vec3& out) const {
    schema::Vec3d wp{};
    if (!position_world(tick, e, wp)) return false;
    out = to_float(of(wp));
    return true;
}

bool LagCompensation::raycast_world(NetTick tick, float fraction, const schema::Vec3d& origin, const schema::Vec3d& direction, double max_distance, RewindHitWorld& hit,
                                    ecs::Entity ignore) const {
    JAGE_PROFILE_ZONE("replication.lag.query", "net");
    ++queries_;
    const D from = of(origin);
    const double len = length(of(direction));
    // a non-finite origin or direction hits nothing, nor does a NaN range; an infinite one reaches every shape
    if (!(len > 0) || !std::isfinite(len) || !finite(from) || !(max_distance >= 0)) return false;
    const D d = scaled(of(direction), 1 / len);
    collect(tick, fraction, origin, max_distance, ignore);
    bool found = false;
    double best = 0;
    for (const HitCandidate& c : candidates_) {
        // a sphere's radius outside its schema range (negative or NaN) and a rig scale that is no size make no shape
        if (c.rig == 0 ? !(c.radius >= 0) : !(c.scale >= 0)) continue;
        // solved from just before the shape, so a far shot keeps the precision of a near one
        const D centre = c.rig == 0 ? plus(of(c.world_position), world_space_ == scene::WorldSpace::Geodetic ? to_world_offset(c, of(c.center), world_space_) : of(c.center))
                                    : of(c.world_position);
        const double bound = c.rig == 0 ? static_cast<double>(c.radius) : static_cast<double>(rig_bound_[c.rig]) * static_cast<double>(c.scale);
        const double shift = std::max(0.0, dot(minus(centre, from), d) - bound);
        const D o = plus(from, scaled(d, shift));
        const double room = max_distance - shift;
        double t = 0;
        if (!(room >= 0) || !ray_sphere(o, d, centre, bound, room, t) || (found && t + shift >= best)) continue;
        if (c.rig == 0) {
            found = true;
            best = t + shift;
            hit = RewindHitWorld{c.entity, best, to_vec3d(plus(o, scaled(d, t))), 0};
            continue;
        }
        for (const HitCapsule& local : rig(c.rig)) {
            const Cap w = pose(c, local, world_space_);
            if (!(w.r >= 0) || !ray_capsule(o, d, w.a, w.b, w.r, room, t) || (found && t + shift >= best)) continue;
            found = true;
            best = t + shift;
            hit = RewindHitWorld{c.entity, best, to_vec3d(plus(o, scaled(d, t))), w.zone};
        }
    }
    return found;
}

bool LagCompensation::raycast(NetTick tick, float fraction, const schema::Vec3& origin, const schema::Vec3& direction, float max_distance, RewindHit& hit,
                              ecs::Entity ignore) const {
    RewindHitWorld w{};
    if (!raycast_world(tick, fraction, Vd{static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z)},
                       Vd{static_cast<double>(direction.x), static_cast<double>(direction.y), static_cast<double>(direction.z)}, static_cast<double>(max_distance), w, ignore))
        return false;
    hit = RewindHit{w.entity, static_cast<float>(w.distance), to_float(of(w.point)), w.zone};
    return true;
}

void LagCompensation::overlap_world(NetTick tick, float fraction, const schema::Vec3d& a, const schema::Vec3d& b, double radius, std::vector<RewindHitWorld>& out,
                                    ecs::Entity ignore) const {
    JAGE_PROFILE_ZONE("replication.lag.query", "net");
    ++queries_;
    const D da = of(a), db = of(b);
    // a negative or NaN query radius reaches nothing, as a non-finite spoke does
    if (!(radius >= 0) || !finite(da) || !finite(db)) return;
    const double r0 = radius;
    const D mid = scaled(plus(da, db), 0.5);
    collect(tick, fraction, to_vec3d(mid), length(minus(db, da)) * 0.5 + r0, ignore);
    const std::size_t first = out.size();
    const bool point = dot(minus(db, da), minus(db, da)) <= 1e-12;
    for (const HitCandidate& c : candidates_) {
        double best = -1, s = 0;
        RewindHitWorld h{c.entity, 0, {}, 0};
        auto touch = [&](D p, D q, double r, std::uint32_t zone) {
            if (!(r >= 0)) return;
            const double d2 = segments(da, db, p, q, s);
            const double reach = r0 + r;
            if (!(d2 <= reach * reach)) return;
            if (point) {
                const D pq = minus(q, p);
                const double len2 = dot(pq, pq);
                const D foot = plus(p, scaled(pq, len2 > 1e-12 ? std::clamp(dot(minus(da, p), pq) / len2, 0.0, 1.0) : 0.0));
                const D out_dir = minus(da, foot);
                const double dist = length(out_dir);
                const double gap = std::max(0.0, dist - r);
                if (best >= 0 && gap >= best) return;
                best = gap;
                h.distance = gap;
                h.point = to_vec3d(dist > 0 ? plus(foot, scaled(out_dir, std::min(r, dist) / dist)) : foot);
                h.zone = zone;
                return;
            }
            const D on = plus(da, scaled(minus(db, da), s));
            const double along = length(minus(on, da));
            if (best >= 0 && along >= best) return;
            best = along;
            h.distance = along;
            h.point = to_vec3d(on);
            h.zone = zone;
        };
        if (c.rig == 0) {
            const D p = plus(of(c.world_position), world_space_ == scene::WorldSpace::Geodetic ? to_world_offset(c, of(c.center), world_space_) : of(c.center));
            touch(p, p, static_cast<double>(c.radius), 0);
        } else if (c.scale >= 0) {
            for (const HitCapsule& local : rig(c.rig)) {
                const Cap w = pose(c, local, world_space_);
                touch(w.a, w.b, w.r, w.zone);
            }
        }
        if (best >= 0) out.push_back(h);
    }
    std::sort(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), [](const RewindHitWorld& x, const RewindHitWorld& y) {
        return x.distance != y.distance ? x.distance < y.distance : x.entity.id() < y.entity.id();
    });
}

void LagCompensation::overlap(NetTick tick, float fraction, const schema::Vec3& a, const schema::Vec3& b, float radius, std::vector<RewindHit>& out,
                              ecs::Entity ignore) const {
    overlap_scratch_.clear();
    overlap_world(tick, fraction, Vd{static_cast<double>(a.x), static_cast<double>(a.y), static_cast<double>(a.z)},
                  Vd{static_cast<double>(b.x), static_cast<double>(b.y), static_cast<double>(b.z)}, static_cast<double>(radius), overlap_scratch_, ignore);
    for (const RewindHitWorld& w : overlap_scratch_) out.push_back(RewindHit{w.entity, static_cast<float>(w.distance), to_float(of(w.point)), w.zone});
}

void LagCompensation::watch_origin(ecs::World& w) {
    if (world_ == &w && origin_ != nullptr) return;
    world_ = &w;
    origin_ = std::make_unique<scene::OriginWatch>(w);
}

void LagCompensation::follow_origin() const {
    if (origin_ == nullptr || !origin_->moved()) return;
    for (Frame& f : frames_) {
        if (frame(f.tick) != &f) continue;
        for (std::uint32_t slot = 0; slot < f.slots; ++slot) {
            Body& b = f.bodies[slot];
            if (b.ghost == 0 || f.kept[slot] != 0) continue;
            const core::Vec3d p = origin_->map(b.position);
            b.position = {p.x, p.y, p.z};
            b.rotation = to_quatd(origin_->map_rotation(to_quat(b.rotation)));
        }
    }
    for (Last& l : last_)
        if (l.ghost != 0 && !l.kept) {
            const core::Vec3d p = origin_->map(l.position);
            l.position = {p.x, p.y, p.z};
        }
    index_stale_ = true;
}

std::size_t LagCompensation::bytes() const noexcept {
    std::size_t n = capsules_.capacity() * sizeof(HitCapsule) + rig_start_.capacity() * 4 + rig_bound_.capacity() * 4;
    for (const Frame& f : frames_) n += f.bodies.capacity() * sizeof(Body) + f.kept.capacity() + f.unindexed.capacity() * 4;
    return n;
}

LagCompensation::Scope::Scope(LagCompensation& lag, ecs::World& w, NetTick tick, float fraction, const schema::Vec3& center, float reach) : lag_(lag), world_(w) {
    ++lag.queries_;
    lag.saved_.clear();
    lag.posed_.clear();
    lag.held_.clear();
    lag.collect(tick, fraction, Vd{static_cast<double>(center.x), static_cast<double>(center.y), static_cast<double>(center.z)}, static_cast<double>(reach), ecs::Entity{});
    for (const HitCandidate& c : lag.candidates_) {
        auto* live = w.get<scene::Transform>(c.entity);
        auto* wp = w.get<scene::WorldPosition>(c.entity);
        if (live == nullptr && wp == nullptr) continue;
        Saved sv;
        sv.entity = c.entity;
        if (live != nullptr) { sv.position = live->position; sv.rotation = live->rotation; }
        if (wp != nullptr) { sv.has_world = true; sv.world_position = wp->ecef; sv.world_rotation = wp->rotation; }
        lag.saved_.push_back(sv);
        lag.posed_.push_back(c.entity);
        if (wp == nullptr) {
            live->position = c.position;
            live->rotation = c.rotation;
        } else if (!w.has<ecs::Parent>(c.entity)) {  // a parented one is carried by its parent's rewound pose
            (void)scene::place_root(w, c.entity, {c.world_position, c.world_rotation});
        }
    }
    // physics queries in the scope read the bodies: they stand where the view had them
    physics::hold_bodies(w, lag.posed_, lag.held_);
    physics::pose_bodies(w, lag.posed_);
}

LagCompensation::Scope::~Scope() {
    for (const Saved& s : lag_.saved_) {
        if (s.has_world)
            if (auto* wp = world_.get<scene::WorldPosition>(s.entity)) {
                wp->ecef = s.world_position;
                wp->rotation = s.world_rotation;
            }
        if (auto* live = world_.get<scene::Transform>(s.entity)) {
            live->position = s.position;
            live->rotation = s.rotation;
        }
    }
    physics::restore_bodies(world_, lag_.held_);
    lag_.saved_.clear();
    lag_.posed_.clear();
    lag_.held_.clear();
}

}  // namespace jage::replication
