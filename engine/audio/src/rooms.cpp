// Rooms and portals: membership, the portal tree, a source's path through openings, room returns (manual 30, "Rooms and portals").
#include <algorithm>
#include <bit>
#include <cinttypes>
#include <cmath>
#include <cstdio>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::audio {
namespace {

constexpr float kSilenceDb = -80;
constexpr float kOffHz = 22000;
constexpr float kPortalReach = 0.05f;  // metres an opening reaches past its depth on each side, into rooms that end at the wall's faces
constexpr float kPi = 3.14159265358979f;

Vec3 add(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(Vec3 a) noexcept { return std::sqrt(dot(a, a)); }
float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

std::uint64_t bits(float f) noexcept { return std::bit_cast<std::uint32_t>(f); }
float db_gain(float db) noexcept { return !(db > kSilenceDb) ? 0.0f : std::pow(10.0f, db / 20.0f); }

// Closest points of the segments p1-q1 and p2-q2 (Ericson, Real-Time Collision Detection 5.1.9).
void closest_segments(Vec3 p1, Vec3 q1, Vec3 p2, Vec3 q2, Vec3& c1, Vec3& c2) noexcept {
    const Vec3 d1 = sub(q1, p1), d2 = sub(q2, p2), r = sub(p1, p2);
    const float a = dot(d1, d1), e = dot(d2, d2), f = dot(d2, r);
    constexpr float eps = 1e-12f;
    float s = 0, t = 0;
    if (a <= eps && e <= eps) { c1 = p1; c2 = p2; return; }
    if (a <= eps) {
        t = std::clamp(f / e, 0.0f, 1.0f);
    } else {
        const float c = dot(d1, r);
        if (e <= eps) {
            s = std::clamp(-c / a, 0.0f, 1.0f);
        } else {
            const float b = dot(d1, d2), denom = a * e - b * b;
            s = denom > eps ? std::clamp((b * f - c * e) / denom, 0.0f, 1.0f) : 0.0f;
            t = (b * s + f) / e;
            if (t < 0) { t = 0; s = std::clamp(-c / a, 0.0f, 1.0f); }
            else if (t > 1) { t = 1; s = std::clamp((b - c) / a, 0.0f, 1.0f); }
        }
    }
    c1 = add(p1, mul(d1, s));
    c2 = add(p2, mul(d2, t));
}

float curve_at(std::span<const CurvePoint> curve, float x) noexcept {
    if (curve.empty()) return std::clamp(x, 0.0f, 1.0f);
    if (x <= curve.front().distance) return curve.front().gain;
    for (std::size_t i = 1; i < curve.size(); ++i)
        if (x <= curve[i].distance) {
            const float span = curve[i].distance - curve[i - 1].distance;
            const float t = span <= 0 ? 1.0f : (x - curve[i - 1].distance) / span;
            return curve[i - 1].gain + (curve[i].gain - curve[i - 1].gain) * t;
        }
    return curve.back().gain;
}

std::string hex_id(std::uint64_t id) {
    char b[24];
    std::snprintf(b, sizeof b, "%016" PRIx64, id);
    return b;
}

// The crossings of one chain between a source and the listener: two passes from the source's side, its length and angles.
struct ChainWalk {
    std::array<Vec3, kMaxPortalDepth> points{};
    float length = 0, angle = 0, portal_gain = 1, portal_lowpass = 0;
};
void walk_chain(const EnvironmentState& env, const PortalChain& chain, Vec3 source, Vec3 listener, ChainWalk& out) noexcept {
    const std::uint32_t n = std::min<std::uint32_t>(chain.count, kMaxPortalDepth);
    for (std::uint32_t i = 0; i < n; ++i) out.points[i] = env.portals[chain.portals[i]].centre;
    for (int pass = 0; pass < 2; ++pass)
        for (std::uint32_t k = n; k-- > 0;) {
            const Vec3 prev = k + 1 == n ? source : out.points[k + 1];
            const Vec3 next = k == 0 ? listener : out.points[k - 1];
            out.points[k] = portal_crossing(env.portals[chain.portals[k]], prev, next);
        }
    out.length = 0;
    out.angle = 0;
    out.portal_gain = 1;
    out.portal_lowpass = 0;
    for (std::uint32_t k = n; k-- > 0;) {
        const Vec3 prev = k + 1 == n ? source : out.points[k + 1];
        const Vec3 next = k == 0 ? listener : out.points[k - 1];
        const Vec3 in = sub(out.points[k], prev), way = sub(next, out.points[k]);
        const float li = length(in), lo = length(way);
        out.length += li;
        if (li > 1e-6f && lo > 1e-6f) out.angle += std::acos(std::clamp(dot(in, way) / (li * lo), -1.0f, 1.0f)) * (180.0f / kPi);
        const PortalInfo& p = env.portals[chain.portals[k]];
        out.portal_gain *= p.gain;
        if (p.lowpass_hz > 0) out.portal_lowpass = out.portal_lowpass > 0 ? std::min(out.portal_lowpass, p.lowpass_hz) : p.lowpass_hz;
    }
    out.length += n > 0 ? length(sub(listener, out.points[0])) : length(sub(listener, source));
}

float subtended(const PortalInfo& p, Vec3 at, Vec3 listener) noexcept {
    const float r = std::sqrt(p.half_x * p.half_x + p.half_y * p.half_y);
    const float d = std::max(1e-3f, length(sub(at, listener)));
    return std::min(360.0f, 2 * std::atan(r / d) * (180.0f / kPi));
}

}  // namespace

Vec3 portal_crossing(const PortalInfo& p, Vec3 a, Vec3 b) noexcept {
    const float da = dot(sub(a, p.centre), p.normal), db = dot(sub(b, p.centre), p.normal);
    if ((da <= 0 && db >= 0) || (da >= 0 && db <= 0)) {
        const float denom = da - db;
        const float t = std::fabs(denom) > 1e-12f ? da / denom : 0.5f;
        const Vec3 x = add(a, mul(sub(b, a), t));
        const Vec3 r = sub(x, p.centre);
        if (std::fabs(dot(r, p.axis_x)) <= p.half_x && std::fabs(dot(r, p.axis_y)) <= p.half_y) return x;
    }
    // the border's four edges in a fixed order (left, right, top, bottom), the first of equal distances wins
    const Vec3 ex = mul(p.axis_x, p.half_x), ey = mul(p.axis_y, p.half_y);
    const Vec3 c00 = sub(sub(p.centre, ex), ey), c10 = sub(add(p.centre, ex), ey), c01 = add(sub(p.centre, ex), ey), c11 = add(add(p.centre, ex), ey);
    const Vec3 edges[4][2] = {{c00, c01}, {c10, c11}, {c01, c11}, {c00, c10}};
    float best = 3.4e38f;
    Vec3 out = p.centre;
    for (const auto& e : edges) {
        Vec3 on_segment{}, on_edge{};
        closest_segments(a, b, e[0], e[1], on_segment, on_edge);
        const Vec3 d = sub(on_segment, on_edge);
        const float d2 = dot(d, d);
        if (d2 < best) { best = d2; out = on_edge; }
    }
    return out;
}

namespace {
// The top two rooms holding the point; false when none does.
bool rooms_at(const EnvironmentState& env, Vec3 point, std::uint32_t& room, std::uint32_t& second, float& weight, ZoneDepthFn depth, void* depth_user) {
    room = 0;
    second = 0;
    weight = 1;
    // fold order is priority then entity; the top two rooms with weight above 0
    int top = -1, next = -1;
    float top_w = 0;
    const auto above = [&](int a, int b) {
        const ZoneState& x = env.room_zones[static_cast<std::size_t>(a)];
        const ZoneState& y = env.room_zones[static_cast<std::size_t>(b)];
        return x.priority != y.priority ? x.priority > y.priority : x.entity > y.entity;
    };
    for (std::size_t i = 0; i < env.room_zones.size(); ++i) {
        float w = 0;
        if (!zone_weight(env.room_zones[i], point, w, depth, depth_user) || !(w > 0)) continue;
        const int k = static_cast<int>(i);
        if (top < 0 || above(k, top)) { next = top; top = k; top_w = w; }
        else if (next < 0 || above(k, next)) next = k;
    }
    if (top < 0) return false;
    room = static_cast<std::uint32_t>(top) + 1;
    weight = std::min(1.0f, top_w);
    second = next >= 0 ? static_cast<std::uint32_t>(next) + 1 : 0;
    return true;
}
}  // namespace

bool resolve_room(const EnvironmentState& env, Vec3 point, std::uint32_t& room, std::uint32_t& second, float& weight, ZoneDepthFn depth, void* depth_user) {
    if (rooms_at(env, point, room, second, weight, depth, depth_user)) return false;
    // in no room: a point in an opening is in its two sides, more in the nearer one
    for (const PortalInfo& p : env.portals) {
        if (p.front == p.back) continue;
        const Vec3 r = sub(point, p.centre);
        const float n = dot(r, p.normal), reach = p.half_depth + kPortalReach;
        if (!(std::fabs(n) <= reach && std::fabs(dot(r, p.axis_x)) <= p.half_x && std::fabs(dot(r, p.axis_y)) <= p.half_y)) continue;
        room = n >= 0 ? p.front : p.back;
        second = n >= 0 ? p.back : p.front;
        weight = 0.5f + 0.5f * std::fabs(n) / reach;
        return true;
    }
    return false;
}

void share_listener_rooms(EnvironmentState& env) {
    for (std::size_t r = 0; r < env.rooms.size(); ++r) {
        RoomInfo& room = env.rooms[r];
        for (const ZoneWeight& zw : env.listener.zones) if (zw.entity == room.entity) room.listener_share = std::clamp(zw.reverb, 0.0f, 1.0f);
        const std::uint32_t node = static_cast<std::uint32_t>(r) + 1;
        if (env.listener_in_opening && (node == env.listener_room || node == env.listener_second_room))
            room.listener_share = node == env.listener_room ? env.listener_weight : 1 - env.listener_weight;
    }
}

void resolve_path(const EnvironmentState& env, Vec3 source, PathResult& out, const PathParams& params, ZoneDepthFn depth, void* depth_user) {
    out = PathResult{};
    (void)resolve_room(env, source, out.room, out.second_room, out.weight, depth, depth_user);
    out.listener_room = env.listener_room;
    out.straight = length(sub(source, env.listener_at));
    out.pan = source;
    out.spread = params.spread;
    const auto rolloff = [&](float d) { return distance_gain(params.rolloff, d, params.min_distance, params.max_distance, params.curve); };
    if (out.room == env.listener_room || env.chains.empty()) {
        out.length = out.straight;
        out.gain = rolloff(out.length);
        return;
    }
    out.same_room = false;
    const RoomChains* chains = out.room < env.chains.size() ? &env.chains[out.room] : nullptr;
    if (chains == nullptr || chains->count == 0) {
        // no chain within portal_depth: its room's walls, or the listener's when it stands outside
        out.through_walls = true;
        const std::uint32_t wall = out.room != 0 ? out.room : env.listener_room;
        out.length = out.straight;
        if (wall != 0 && wall - 1 < env.rooms.size()) {
            out.portal_gain = db_gain(env.rooms[wall - 1].wall_transmission_db);
            out.portal_lowpass_hz = env.rooms[wall - 1].wall_lowpass_hz;
        } else {
            out.portal_gain = 0;
        }
        out.gain = rolloff(out.length) * out.portal_gain;
        return;
    }
    int best = -1;
    float best_gain = -1;
    ChainWalk walk[2];
    for (std::uint32_t c = 0; c < chains->count && c < 2; ++c) {
        walk_chain(env, chains->chain[c], source, env.listener_at, walk[c]);
        const float g = rolloff(walk[c].length) * walk[c].portal_gain;
        if (best < 0 || g > best_gain ||
            (g == best_gain && env.portals[chains->chain[c].portals[0]].entity < env.portals[chains->chain[static_cast<std::size_t>(best)].portals[0]].entity)) {
            best = static_cast<int>(c);
            best_gain = g;
        }
    }
    const PortalChain& chain = chains->chain[static_cast<std::size_t>(best)];
    const ChainWalk& w = walk[best];
    out.portals = std::min<std::uint32_t>(chain.count, kMaxPortalDepth);
    for (std::uint32_t k = 0; k < out.portals; ++k) {
        out.portal_entity[k] = env.portals[chain.portals[k]].entity;
        out.points[k] = w.points[k];
    }
    out.length = w.length;
    out.angle = w.angle;
    out.diffraction = std::min(1.0f, w.angle / 180.0f);
    out.clarity_loss = std::clamp(curve_at(env.diffraction, out.diffraction), 0.0f, 1.0f);
    out.portal_gain = w.portal_gain;
    out.portal_lowpass_hz = w.portal_lowpass;
    out.gain = best_gain;
    out.pan = w.points[0];
    out.spread = std::max(params.spread, subtended(env.portals[chain.portals[0]], w.points[0], env.listener_at));
}

// ---------- the director ----------

void Engine::path_to(Vec3 source, PathResult& out, const PathParams& params) const {
    const Impl& m = *impl_;
    resolve_path(m.env, source, out, params, m.zone_depth, m.zone_depth_user);
}

void Engine::set_diffraction(std::span<const CurvePoint> curve) {
    Impl& m = *impl_;
    m.env.diffraction.assign(curve.begin(), curve.end());
    std::sort(m.env.diffraction.begin(), m.env.diffraction.end(), [](const CurvePoint& a, const CurvePoint& b) { return a.distance < b.distance; });
    if (m.env.diffraction.empty()) m.env.diffraction = {{0, 0}, {1, 1}};
    ++m.tree_serial;  // every path's clarity is looked at again
}

void Engine::Impl::portal_issue(std::uint64_t entity, std::string_view what) {
    const std::uint64_t key = core::hash_combine(entity, core::fnv1a64(what));
    if (std::find(zone_warned.begin(), zone_warned.end(), key) != zone_warned.end()) return;
    zone_warned.push_back(key);
    std::string line = "AudioPortal " + hex_id(entity) + ": " + std::string(what);
    core::emit(core::Severity::Warning, "audio", line);
    env.issues.push_back(std::move(line));
}

namespace {
struct Label { std::uint32_t node = 0; float cost = 0; std::uint32_t depth = 0; std::int32_t parent = -1; std::uint16_t portal = 0xFFFF; };
struct TreeScratch { std::vector<Label> labels; std::vector<std::uint32_t> heap; std::vector<std::uint8_t> taken; };
TreeScratch& tree_scratch() {
    thread_local TreeScratch t;  // kept per thread: a steady build allocates nothing
    return t;
}
}  // namespace

RoomsHash resolve_rooms(std::span<const ZoneState> zones, std::span<const PortalState> portals, Vec3 listener, EnvironmentState& env, ZoneDepthFn depth, void* depth_user,
                        EnvironmentIssueFn issue, void* issue_user, std::vector<PortalSides>* sides) {
    RoomsHash h;
    const auto say = [&](std::uint64_t entity, bool portal, std::string_view what) { if (issue != nullptr) issue(issue_user, entity, portal, what); };
    env.room_zones.clear();
    env.rooms.clear();
    h.rooms = 0x9e3779b97f4a7c15ULL;
    std::uint64_t geometry = 0x2545f4914f6cdd1dULL;  // where the rooms stand: a portal's sides are found again when it changes
    bool collider_rooms = false;                       // a Collider room's body can change under its entity: no sides kept
    for (std::uint32_t i = 0; i < zones.size(); ++i) {
        const ZoneState& z = zones[i];
        if (!z.room) continue;
        if ((z.behaviours & kZoneReverb) == 0) { say(z.entity, false, "its AudioRoom needs the zone's Reverb behaviour; the room is ignored"); continue; }
        env.room_zones.push_back(z);
        RoomInfo r;
        r.entity = z.entity;
        r.zone = i;
        r.wall_transmission_db = finite_or(z.wall_transmission_db, kSilenceDb);
        r.wall_lowpass_hz = std::max(0.0f, finite_or(z.wall_lowpass_hz, 0));
        r.arrival_send = std::clamp(finite_or(z.arrival_send, 1), 0.0f, 1.0f);
        env.rooms.push_back(r);
        h.rooms = core::hash_combine(h.rooms, z.entity);
        collider_rooms = collider_rooms || z.shape == AudioShape::Collider;
        geometry = core::hash_combine(geometry, z.entity);
        for (const float f : z.world) geometry = core::hash_combine(geometry, bits(f));
        for (const float f : {z.size.x, z.size.y, z.size.z, z.radius, z.blend}) geometry = core::hash_combine(geometry, bits(f));
        geometry = core::hash_combine(geometry, (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z.priority)) << 8) | static_cast<std::uint64_t>(z.shape) << 4 | static_cast<std::uint64_t>(z.falloff));
    }
    if (sides != nullptr) sides->resize(portals.size());
    env.listener_at = listener;
    env.portals.clear();
    h.edges = 0x51ed270b27aa1e2dULL;
    h.openings = 0;
    for (std::size_t pi = 0; pi < portals.size(); ++pi) {
        const PortalState& ps = portals[pi];
        PortalInfo p;
        p.entity = ps.entity;
        const float* m = ps.world;
        const Vec3 ax{m[0], m[1], m[2]}, ay{m[4], m[5], m[6]}, az{m[8], m[9], m[10]};
        const float lx = length(ax), ly = length(ay), lz = length(az);
        if (!(lx > 1e-8f && ly > 1e-8f && lz > 1e-8f)) { say(ps.entity, true, "its scale is flat; the portal is ignored"); continue; }
        p.centre = {m[12], m[13], m[14]};
        p.axis_x = mul(ax, 1 / lx);
        p.axis_y = mul(ay, 1 / ly);
        p.normal = mul(az, 1 / lz);
        p.half_x = std::fabs(finite_or(ps.size.x, 1)) * 0.5f * lx;
        p.half_y = std::fabs(finite_or(ps.size.y, 2)) * 0.5f * ly;
        const float open = std::clamp(finite_or(ps.open, 1), 0.0f, 1.0f);
        const float closed_db = finite_or(ps.closed_db, -24), open_db = finite_or(ps.open_db, 0);
        p.gain = db_gain(closed_db + (open_db - closed_db) * open);
        const float closed_lp = finite_or(ps.closed_lowpass_hz, 0);
        if (open < 1 && closed_lp > 0 && closed_lp < kOffHz) {
            const float lp = std::exp(std::log(closed_lp) + (std::log(kOffHz) - std::log(closed_lp)) * open);
            p.lowpass_hz = lp >= 20000 ? 0.0f : lp;
        }
        p.min_distance = std::max(0.0f, finite_or(ps.min_distance, 1));
        p.max_distance = std::max(p.min_distance, finite_or(ps.max_distance, 25));
        p.half_depth = std::max(0.0f, finite_or(ps.depth, 0.3f)) * 0.5f * lz;
        const auto side = [&](std::uint64_t authored, Vec3 probe) -> std::uint32_t {
            if (authored != 0) {
                for (std::size_t r = 0; r < env.rooms.size(); ++r) if (env.rooms[r].entity == authored) return static_cast<std::uint32_t>(r) + 1;
                say(ps.entity, true, "its room " + hex_id(authored) + " is no AudioRoom; the room at its probe point counts");
            }
            std::uint32_t room = 0, second = 0;
            float w = 1;
            (void)rooms_at(env, probe, room, second, w, depth, depth_user);
            return room;
        };
        std::uint64_t key = core::hash_combine(geometry, core::hash_combine(ps.front_room, ps.back_room));
        for (const float f : ps.world) key = core::hash_combine(key, bits(f));
        key = core::hash_combine(key, bits(p.half_depth));
        PortalSides* kept = sides != nullptr && !collider_rooms ? &(*sides)[pi] : nullptr;
        if (kept != nullptr && kept->entity == ps.entity && kept->key == key) {
            p.front = kept->front;
            p.back = kept->back;
        } else {
            const Vec3 reach = mul(p.normal, p.half_depth + kPortalReach);
            p.front = side(ps.front_room, add(p.centre, reach));
            p.back = side(ps.back_room, sub(p.centre, reach));
            if (kept != nullptr) *kept = PortalSides{ps.entity, key, p.front, p.back};
        }
        if (p.front == p.back) say(ps.entity, true, p.front == 0 ? "no room on either side; the portal is ignored" : "the same room on both sides; the portal is ignored");
        p.edge = p.front != p.back && p.gain > 0;
        h.edges = core::hash_combine(h.edges, core::hash_combine(p.entity, (static_cast<std::uint64_t>(p.front) << 33) | (static_cast<std::uint64_t>(p.back) << 1) | (p.edge ? 1u : 0u)));
        h.openings = core::hash_combine(h.openings, p.entity);
        for (const float f : ps.world) h.openings = core::hash_combine(h.openings, bits(f));
        for (const float f : {p.half_x, p.half_y, p.half_depth}) h.openings = core::hash_combine(h.openings, bits(f));
        env.portals.push_back(p);
    }
    std::sort(env.portals.begin(), env.portals.end(), [](const PortalInfo& a, const PortalInfo& b) { return a.entity < b.entity; });
    env.listener_in_opening = resolve_room(env, listener, env.listener_room, env.listener_second_room, env.listener_weight, depth, depth_user);
    return h;
}

void build_portal_tree(EnvironmentState& env, std::uint32_t portal_depth) {
    const std::uint32_t nodes = static_cast<std::uint32_t>(env.rooms.size()) + 1;
    const std::uint32_t depth = std::clamp<std::uint32_t>(portal_depth, 1, kMaxPortalDepth);
    env.portal_depth = depth;
    env.chains.assign(nodes, RoomChains{});
    ++env.tree_builds;
    if (env.rooms.empty() && env.portals.empty()) return;
    TreeScratch& t = tree_scratch();
    std::vector<Label>& labels = t.labels;
    std::vector<std::uint32_t>& heap = t.heap;
    labels.clear();
    heap.clear();
    labels.push_back(Label{env.listener_room, 0, 0, -1, 0xFFFF});
    heap.push_back(0);
    const auto later = [&](std::uint32_t a, std::uint32_t b) {
        const Label& x = labels[a];
        const Label& y = labels[b];
        if (x.cost != y.cost) return x.cost > y.cost;
        if (x.depth != y.depth) return x.depth > y.depth;
        return a > b;
    };
    t.taken.assign(nodes, 0);
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), later);
        const std::uint32_t li = heap.back();
        heap.pop_back();
        const Label at = labels[li];
        if (t.taken[at.node] >= 2) continue;
        ++t.taken[at.node];
        if (at.depth > 0) {
            RoomChains& rc = env.chains[at.node];
            PortalChain& c = rc.chain[rc.count++];
            c.count = at.depth;
            c.cost = at.cost;
            std::int32_t k = static_cast<std::int32_t>(li);
            for (std::uint32_t d = at.depth; d-- > 0 && k >= 0;) {
                c.portals[d] = labels[static_cast<std::size_t>(k)].portal;
                k = labels[static_cast<std::size_t>(k)].parent;
            }
        }
        if (at.depth >= depth) continue;
        const Vec3 from = at.depth == 0 ? env.listener_at : env.portals[at.portal].centre;
        for (std::uint32_t p = 0; p < env.portals.size(); ++p) {
            const PortalInfo& pi = env.portals[p];
            if (!pi.edge || (pi.front != at.node && pi.back != at.node)) continue;
            const std::uint32_t to = pi.front == at.node ? pi.back : pi.front;
            if (t.taken[to] >= 2 || to == env.listener_room) continue;
            // a chain visits a node and a portal once
            bool seen = false;
            for (std::int32_t k = static_cast<std::int32_t>(li); k >= 0 && !seen; k = labels[static_cast<std::size_t>(k)].parent) {
                const Label& x = labels[static_cast<std::size_t>(k)];
                seen = x.node == to || x.portal == p;
            }
            if (seen) continue;
            labels.push_back(Label{to, at.cost + length(sub(pi.centre, from)), at.depth + 1, static_cast<std::int32_t>(li), static_cast<std::uint16_t>(p)});
            heap.push_back(static_cast<std::uint32_t>(labels.size() - 1));
            std::push_heap(heap.begin(), heap.end(), later);
        }
    }
}

void Engine::Impl::build_tree() {
    build_portal_tree(env, desc.portal_depth);
    ++tree_serial;
}

void Engine::Impl::tick_rooms() {
    JAGE_PROFILE_ZONE("audio.rooms", "audio");
    const RoomsHash h = resolve_rooms(zone_states, portal_states, listener.position, env, zone_depth, zone_depth_user, [](void* user, std::uint64_t entity, bool portal, std::string_view what) {
        Impl& m = *static_cast<Impl*>(user);
        if (portal) m.portal_issue(entity, what);
        else m.zone_issue(entity, what);
    }, this, &portal_sides);
    if (h.rooms != room_set_hash) { room_set_hash = h.rooms; ++room_serial; }
    openings_hash = h.openings;
    const float threshold = std::max(0.0f, finite_or(desc.move_threshold, 0.25f));
    const bool moved = length(sub(listener.position, tree_listener_at)) > threshold;
    if (!tree_valid || moved || env.listener_room != tree_listener_room || h.edges != portal_edge_hash || tree_room_serial != room_serial) {
        tree_valid = true;
        tree_listener_at = listener.position;
        tree_listener_room = env.listener_room;
        portal_edge_hash = h.edges;
        tree_room_serial = room_serial;
        build_tree();
    }
    // each room's share at the listener and its best chain's return: the portals' gains, the last portal's distance, the first's pan
    share_listener_rooms(env);
    room_returns.assign(env.rooms.size(), RoomReturn{});
    for (std::size_t r = 0; r < env.rooms.size(); ++r) {
        RoomInfo& room = env.rooms[r];
        const std::uint32_t node = static_cast<std::uint32_t>(r) + 1;
        if (node == env.listener_room || node >= env.chains.size()) continue;
        const RoomChains& rc = env.chains[node];
        for (std::uint32_t c = 0; c < rc.count && c < 2; ++c) {
            const PortalChain& chain = rc.chain[c];
            const PortalInfo& last = env.portals[chain.portals[chain.count - 1]];
            ChainWalk w;
            walk_chain(env, chain, last.centre, env.listener_at, w);
            const float g = w.portal_gain * distance_gain(Rolloff::Logarithmic, w.length, last.min_distance, last.max_distance);
            if (!(g > room_returns[r].gain)) continue;
            room_returns[r].gain = g;
            room_returns[r].pan = w.points[0];
            room_returns[r].spread = subtended(env.portals[chain.portals[0]], w.points[0], env.listener_at);
        }
        room.return_gain = room_returns[r].gain;
    }
    for (RoomInfo& room : env.rooms)
        for (const RoomDemand& d : room_demand) if (d.entity == room.entity) room.demand = d.value;
}

// A 3D voice's rooms at its position; a change of its top room makes its path stale.
void Engine::Impl::voice_membership(Voice& v) {
    std::uint32_t room = 0, second = 0;
    float weight = 1;
    (void)resolve_room(env, v.position, room, second, weight, zone_depth, zone_depth_user);
    if (room != v.path.room) v.path_serial = 0;
    v.path.room = room;
    v.path.second_room = second;
    v.path.weight = weight;
    v.member_at = v.position;
    v.member_serial = room_serial;
    v.member_openings = openings_hash;
}

// A 3D voice's rooms and path from where it stands now.
void Engine::Impl::voice_path(Voice& v) {
    PathParams params;
    params.rolloff = v.params.rolloff;
    params.min_distance = v.params.min_distance;
    params.max_distance = v.params.max_distance;
    params.curve = v.params.curve;
    params.spread = v.params.spread;
    resolve_path(env, v.position, v.path, params, zone_depth, zone_depth_user);
    v.member_at = v.position;
    v.member_serial = room_serial;
    v.member_openings = openings_hash;
    v.path_at = v.position;
    v.path_time = time;
    v.path_serial = tree_serial;
    v.path_valid = true;
}

void Engine::Impl::tick_paths() {
    env.path_updates = 0;
    env.paths_waiting = 0;
    if (env.room_zones.empty() || !has_listener) return;
    stale_paths.clear();
    for (std::uint32_t i = 0; i < pool.size(); ++i) {
        Voice& v = pool[i];
        if (!v.active || v.music || !v.path_valid || v.params.spatial != SpatialMode::ThreeD || v.path_serial == tree_serial) continue;
        if (v.path.room == env.listener_room) {
            // in the listener's room the path is the straight line: nothing to walk
            v.path.same_room = true;
            v.path.portals = 0;
            v.path.through_walls = false;
            v.path_serial = tree_serial;
            v.path_at = v.position;
            continue;
        }
        stale_paths.push_back(i);
    }
    std::sort(stale_paths.begin(), stale_paths.end(), [&](std::uint32_t a, std::uint32_t b) { return pool[a].path_time != pool[b].path_time ? pool[a].path_time < pool[b].path_time : a < b; });
    const std::size_t budget = std::min<std::size_t>(stale_paths.size(), desc.path_updates_per_frame);
    for (std::size_t k = 0; k < budget; ++k) voice_path(pool[stale_paths[k]]);
    env.path_updates = static_cast<std::uint32_t>(budget);
    env.paths_waiting = static_cast<std::uint32_t>(stale_paths.size() - budget);
    env.path_updates_total += budget;
}

bool Engine::Impl::in_away_room(Vec3 point) const {
    if (env.room_zones.empty()) return false;
    std::uint32_t room = 0, second = 0;
    float weight = 1;
    (void)resolve_room(env, point, room, second, weight, zone_depth, zone_depth_user);
    return room != 0 && room != env.listener_room;
}

bool Engine::Impl::room_slot(std::size_t slot) const noexcept { return slot < reverb_slots.size() && reverb_slots[slot].room; }

std::uint32_t Engine::Impl::voice_sends(const Voice& v, float base, float spatial_gain, std::array<Send, kVoiceSends>& out) const {
    std::array<float, kMaxReverbSlots> by_slot{};
    const float chain = v.bus < buses.size() ? buses[v.bus].send_chain : 1.0f;
    const float rs = std::max(0.0f, v.params.reverb_send);
    const bool rooms = v.path_valid && !env.room_zones.empty() && v.params.spatial == SpatialMode::ThreeD;
    const bool through = rooms && v.path.room != env.listener_room && !v.path.same_room;
    // the listener's reverbs: a room's slot carries the listener's share in its return, any other in the send
    for (std::uint32_t k = 0; k < listener_send_count; ++k) {
        const std::size_t slot = listener_sends[k].slot;
        if (slot >= kMaxReverbSlots) continue;
        float w = room_slot(slot) ? 1.0f : listener_sends[k].weight;
        if (through && room_slot(slot))
            for (const RoomInfo& r : env.rooms) if (r.slot == static_cast<int>(slot)) w *= r.arrival_send;
        by_slot[slot] = std::max(by_slot[slot], rs * base * spatial_gain * chain * w);
    }
    // the rooms it stands in, excited where it stands: no distance, no clarity, no portal
    if (rooms) {
        const std::uint32_t nodes[2] = {v.path.room, v.path.second_room};
        const float weights[2] = {v.path.weight, 1 - v.path.weight};
        for (int k = 0; k < 2; ++k) {
            if (nodes[k] == 0 || nodes[k] - 1 >= env.rooms.size() || !(weights[k] > 0)) continue;
            const int slot = env.rooms[nodes[k] - 1].slot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= kMaxReverbSlots) continue;
            float send = rs * v.variation_volume * v.volume_scale * chain * weights[k];
            if (v.window_gain != 1) send *= v.window_gain;
            by_slot[static_cast<std::size_t>(slot)] = std::max(by_slot[static_cast<std::size_t>(slot)], send);
        }
    }
    std::uint32_t n = 0;
    for (std::size_t s = 0; s < by_slot.size(); ++s) {
        if (!(by_slot[s] > 0)) continue;
        const Send add{static_cast<std::uint8_t>(s), by_slot[s]};
        std::uint32_t at = n;
        while (at > 0 && out[at - 1].weight < add.weight) --at;
        if (at >= kVoiceSends) continue;
        for (std::uint32_t k = std::min<std::uint32_t>(n, kVoiceSends - 1); k > at; --k) out[k] = out[k - 1];
        out[at] = add;
        n = std::min<std::uint32_t>(n + 1, kVoiceSends);
    }
    return n;
}

void Engine::Impl::map_kept(Vec3 (*map)(void* user, Vec3 point), void* user) {
    tree_listener_at = map(user, tree_listener_at);
    for (Voice& v : pool) {
        if (!v.active) continue;
        v.member_at = map(user, v.member_at);
        v.path_at = map(user, v.path_at);
        v.path.pan = map(user, v.path.pan);
        for (std::uint32_t k = 0; k < v.path.portals && k < kMaxPortalDepth; ++k) v.path.points[k] = map(user, v.path.points[k]);
    }
}

core::json::Value path_value(const EnvironmentState& env, const PathResult& p) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const auto room_name = [&](std::uint32_t node) -> Value {
        if (node == 0 || node - 1 >= env.rooms.size()) return Value(std::string("outside"));
        return Value(hex_id(env.rooms[node - 1].entity));
    };
    const auto point = [](Vec3 v) {
        Array a;
        a.emplace_back(static_cast<double>(v.x));
        a.emplace_back(static_cast<double>(v.y));
        a.emplace_back(static_cast<double>(v.z));
        return Value(std::move(a));
    };
    Object o;
    o.emplace_back("room", room_name(p.room));
    o.emplace_back("room_weight", static_cast<double>(p.weight));
    if (p.weight < 1) o.emplace_back("second_room", room_name(p.second_room));
    o.emplace_back("listener_room", room_name(p.listener_room));
    o.emplace_back("same_room", p.same_room);
    o.emplace_back("through_walls", p.through_walls);
    Array portals;
    for (std::uint32_t k = 0; k < p.portals && k < kMaxPortalDepth; ++k) {
        Object x;
        x.emplace_back("entity", hex_id(p.portal_entity[k]));
        x.emplace_back("crossing", point(p.points[k]));
        portals.emplace_back(std::move(x));
    }
    o.emplace_back("portals", std::move(portals));
    o.emplace_back("length", static_cast<double>(p.length));
    o.emplace_back("straight", static_cast<double>(p.straight));
    o.emplace_back("angle", static_cast<double>(p.angle));
    o.emplace_back("diffraction", static_cast<double>(p.diffraction));
    o.emplace_back("clarity_loss", static_cast<double>(p.clarity_loss));
    o.emplace_back("portal_gain", static_cast<double>(p.portal_gain));
    o.emplace_back("lowpass_hz", static_cast<double>(p.portal_lowpass_hz));
    o.emplace_back("gain", static_cast<double>(p.gain));
    o.emplace_back("pan", point(p.pan));
    o.emplace_back("spread", static_cast<double>(p.spread));
    return Value(std::move(o));
}

core::json::Value rooms_value(const EnvironmentState& env) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const auto node_name = [&](std::uint32_t node) -> std::string { return node == 0 || node - 1 >= env.rooms.size() ? std::string("outside") : hex_id(env.rooms[node - 1].entity); };
    Array rooms;
    for (const RoomInfo& r : env.rooms) {
        Object o;
        o.emplace_back("entity", hex_id(r.entity));
        o.emplace_back("slot", static_cast<std::int64_t>(r.slot));
        o.emplace_back("listener_share", static_cast<double>(r.listener_share));
        o.emplace_back("return_gain", static_cast<double>(r.return_gain));
        o.emplace_back("demand", static_cast<double>(r.demand));
        o.emplace_back("wall_transmission_db", static_cast<double>(r.wall_transmission_db));
        rooms.emplace_back(std::move(o));
    }
    Array portals;
    for (const PortalInfo& p : env.portals) {
        Object o;
        o.emplace_back("entity", hex_id(p.entity));
        o.emplace_back("front", node_name(p.front));
        o.emplace_back("back", node_name(p.back));
        o.emplace_back("gain", static_cast<double>(p.gain));
        o.emplace_back("lowpass_hz", static_cast<double>(p.lowpass_hz));
        o.emplace_back("edge", p.edge);
        portals.emplace_back(std::move(o));
    }
    Array tree;
    for (std::size_t n = 0; n < env.chains.size(); ++n)
        for (std::uint32_t c = 0; c < env.chains[n].count && c < 2; ++c) {
            const PortalChain& chain = env.chains[n].chain[c];
            Object o;
            o.emplace_back("room", node_name(static_cast<std::uint32_t>(n)));
            Array ps;
            for (std::uint32_t k = 0; k < chain.count; ++k) ps.emplace_back(hex_id(env.portals[chain.portals[k]].entity));
            o.emplace_back("portals", std::move(ps));
            o.emplace_back("cost", static_cast<double>(chain.cost));
            tree.emplace_back(std::move(o));
        }
    Object out;
    out.emplace_back("listener_room", node_name(env.listener_room));
    out.emplace_back("rooms", std::move(rooms));
    out.emplace_back("portals", std::move(portals));
    out.emplace_back("tree", std::move(tree));
    out.emplace_back("portal_depth", static_cast<std::int64_t>(env.portal_depth));
    out.emplace_back("tree_builds", static_cast<std::int64_t>(env.tree_builds));
    out.emplace_back("path_updates", static_cast<std::int64_t>(env.path_updates));
    out.emplace_back("paths_waiting", static_cast<std::int64_t>(env.paths_waiting));
    return Value(std::move(out));
}

}  // namespace jage::audio
