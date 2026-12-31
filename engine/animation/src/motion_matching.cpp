#include "jage/animation/motion_matching.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "jage/core/detmath.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "limb.hpp"

namespace jage::animation {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr float kMinStd = 1e-3f;
constexpr float kFourLn2 = 2.77258872f;
constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'P', 'D', 'B', '1'};

std::uint64_t parse_hex_id(std::string_view hex) noexcept {
    if (hex.empty()) return 0;
    std::uint64_t v = 0;
    for (char c : hex) {
        std::uint64_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<std::uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<std::uint64_t>(c - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    return v;
}

float wrap_deg_180(float deg) noexcept {
    const double r = core::detmath::fmod(static_cast<double>(deg) + 180.0, 360.0);
    return static_cast<float>(r < 0.0 ? r + 180.0 : r - 180.0);
}

Vec3 quat_to_rotvec(Quat q) noexcept {
    q = qnormalize(q);
    if (q.w < 0.0f) q = {-q.x, -q.y, -q.z, -q.w};
    const float sin_half = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (sin_half < 1e-6f) return {2.0f * q.x, 2.0f * q.y, 2.0f * q.z};
    const float angle = 2.0f * static_cast<float>(core::detmath::acos(std::clamp(static_cast<double>(q.w), -1.0, 1.0)));
    const float s = angle / sin_half;
    return {q.x * s, q.y * s, q.z * s};
}

Quat rotvec_to_quat(Vec3 rv) noexcept {
    const float angle = length(rv);
    if (angle < 1e-6f) return qnormalize({0.5f * rv.x, 0.5f * rv.y, 0.5f * rv.z, 1.0f});
    double s = 0, c = 1;
    core::detmath::sincos(0.5 * static_cast<double>(angle), s, c);
    const float k = static_cast<float>(s) / angle;
    return qnormalize({rv.x * k, rv.y * k, rv.z * k, static_cast<float>(c)});
}

int find_bone_for_slot(const Skeleton& sk, const Avatar* av, std::string_view slot, std::initializer_list<std::string_view> fallbacks) {
    if (av != nullptr) {
        const int ab = av->bone_of(slot);
        if (ab >= 0 && static_cast<std::size_t>(ab) < av->skeleton.names.size()) {
            const int idx = sk.find(av->skeleton.names[static_cast<std::size_t>(ab)]);
            if (idx >= 0) return idx;
        }
    }
    for (std::string_view name : fallbacks) {
        const int idx = sk.find(name);
        if (idx >= 0) return idx;
    }
    return -1;
}

// Rotates a vector into canonical +Z forward / +Y up given the rig's rest facing direction.
Quat align_to_canonical_z(const Avatar* av) {
    Vec3 fwd{0, 0, 1};
    if (av != nullptr) {
        const Vec3 f = facing(*av);
        const float l = std::sqrt(f.x * f.x + f.z * f.z);
        if (l > 1e-4f) fwd = {f.x / l, 0.0f, f.z / l};
    }
    const double yaw = core::detmath::atan2(static_cast<double>(fwd.x), static_cast<double>(fwd.z));
    return qaxis_angle({0, 1, 0}, static_cast<float>(-yaw));
}

bool clip_has_foot_markers(const Clip& clip, std::string_view plant, std::string_view lift) noexcept {
    for (const ClipMarker& m : clip.markers) if (m.name == plant || m.name == lift) return true;
    return false;
}

bool clip_marker_planted_at(const Clip& clip, float t, std::string_view plant, std::string_view lift) noexcept {
    const float ct = clip_time(clip, t);
    const ClipMarker* before = nullptr;
    const ClipMarker* last = nullptr;
    for (const ClipMarker& m : clip.markers) {
        if (m.name != plant && m.name != lift) continue;
        if (last == nullptr || m.time >= last->time) last = &m;
        if (m.time <= ct + 1e-5f && (before == nullptr || m.time >= before->time)) before = &m;
    }
    const ClipMarker* chosen = before != nullptr ? before : (clip.settings.loop ? last : nullptr);
    return chosen != nullptr && chosen->name == plant;
}

float yaw_of_quat(Quat q) noexcept {
    const Vec3 fwd = qrotate(q, {0, 0, 1});
    return static_cast<float>(core::detmath::atan2(static_cast<double>(fwd.x), static_cast<double>(fwd.z)));
}

void write_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}
void write_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}
void write_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}
void write_f32(std::vector<std::uint8_t>& out, float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, 4);
    write_u32(out, bits);
}

struct Reader {
    std::span<const std::uint8_t> data;
    std::size_t pos = 0;
    bool ok(std::size_t n) const noexcept { return pos <= data.size() && n <= data.size() - pos; }
    bool u8(std::uint8_t& v) noexcept { if (!ok(1)) return false; v = data[pos++]; return true; }
    bool u16(std::uint16_t& v) noexcept {
        if (!ok(2)) return false;
        v = static_cast<std::uint16_t>(data[pos] | (static_cast<std::uint16_t>(data[pos + 1]) << 8));
        pos += 2;
        return true;
    }
    bool u32(std::uint32_t& v) noexcept {
        if (!ok(4)) return false;
        v = static_cast<std::uint32_t>(data[pos]) | (static_cast<std::uint32_t>(data[pos + 1]) << 8)
            | (static_cast<std::uint32_t>(data[pos + 2]) << 16) | (static_cast<std::uint32_t>(data[pos + 3]) << 24);
        pos += 4;
        return true;
    }
    bool u64(std::uint64_t& v) noexcept {
        std::uint32_t lo = 0, hi = 0;
        if (!u32(lo) || !u32(hi)) return false;
        v = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
        return true;
    }
    bool f32(float& v) noexcept {
        std::uint32_t bits = 0;
        if (!u32(bits)) return false;
        std::memcpy(&v, &bits, 4);
        return true;
    }
};

// Past the end of a take the path goes straight on at its last speed: a stand stays one, a run runs on.
RootDelta travel_ahead(const Clip& clip, float from, float to) {
    RootDelta d = root_motion(clip, from, to);
    if (clip.settings.loop || !(to > clip.duration)) return d;
    const float over = std::min(0.1f, clip.duration);
    const RootDelta last = root_motion(clip, clip.duration - over, clip.duration);
    const Vec3 on = qrotate(qconj(last.rotation), mul(last.position, (to - clip.duration) / over));
    d.position = add(d.position, qrotate(d.rotation, on));
    return d;
}

struct BestFrame {
    float cost = std::numeric_limits<float>::infinity();
    std::int32_t frame = -1;
    void offer(float c, std::int32_t f) noexcept {
        if (c < cost || (c == cost && (frame < 0 || f < frame))) cost = c, frame = f;
    }
};

// Identical k = 0..26 weighted squared distance used by both AABB and brute-force search.
float frame_distance_sq(const std::array<float, kFeatureDim>& q, const std::array<float, kFeatureDim>& f, float pose_w, float traj_w) noexcept {
    float acc = 0.0f;
    for (std::uint32_t k = 0; k < kPoseFeatureDim; ++k) {
        const float d = f[k] - q[k];
        acc += pose_w * (d * d);
    }
    for (std::uint32_t k = kPoseFeatureDim; k < kFeatureDim; ++k) {
        const float d = f[k] - q[k];
        acc += traj_w * (d * d);
    }
    return acc;
}

// What a search looks at: every take, the loops whose path costs at most `path_limit`, or the takes that end.
enum class PoseSearchFrom { All, Loops, Ending };

float path_cost(const std::array<float, kFeatureDim>& query, const PoseDatabase& db, std::int32_t frame, const PoseSearchParams& params) noexcept {
    const PoseDbFrame& fr = db.frames[static_cast<std::size_t>(frame)];
    return frame_distance_sq(query, fr.features, 0, std::max(0.0f, params.trajectory_weight)) + db.clip_infos[fr.clip_index].cost_bias;
}

// Whether the frame's path sets out the way the asked one does, within 45 degrees, and stands where that stands.
bool same_way(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const std::array<float, kFeatureDim>& frame) noexcept {
    const auto raw = [&](const std::array<float, kFeatureDim>& f, std::uint32_t c) { return f[c] / (db.sqrt_weight[c] * db.inv_std[c]) + db.mean[c]; };
    constexpr std::uint32_t x = kPoseFeatureDim, z = x + 1;
    if (!(db.sqrt_weight[x] > 0)) return true;
    const float ax = raw(query, x), az = raw(query, z), bx = raw(frame, x), bz = raw(frame, z);
    const float a = std::sqrt(ax * ax + az * az), b = std::sqrt(bx * bx + bz * bz), along = ax * bx + az * bz;
    return a < 0.002f ? b < 0.05f : b > 0.1f * a && along >= 0.70710678f * a * b;
}

// Whether a row of a kind that begins with an event would be entered in its middle.
bool too_late(const PoseDatabase& db, const PoseSearchParams& params, std::int32_t f) noexcept {
    const PoseDbFrame& frame = db.frames[static_cast<std::size_t>(f)];
    const PoseDbClipInfo& ci = db.clip_infos[frame.clip_index];
    return params.from_start && (ci.tag_mask & params.kind_tags) != 0 && f > static_cast<std::int32_t>(ci.first_frame) && db.frames[static_cast<std::size_t>(f) - 1].selectable != 0;
}

// A take that ran out: the best of the takes that end, unless a loop's path fits as well within the bias.
template <class Find>
BestFrame follow_up(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params, const Find& find) {
    const BestFrame ending = find(PoseSearchFrom::Ending, std::numeric_limits<float>::infinity());
    const float limit = ending.frame < 0 ? std::numeric_limits<float>::infinity() : path_cost(query, db, ending.frame, params) + std::max(0.0f, params.continuing_bias);
    const BestFrame loop = find(PoseSearchFrom::Loops, limit);
    return loop.frame >= 0 ? loop : ending;
}

// Degrees the root turns between two frames of a take.
float turned(const PoseDatabase& db, std::int32_t from, std::int32_t to) {
    const PoseDbFrame& a = db.frames[static_cast<std::size_t>(from)];
    return root_turn(db.clips[a.clip_index], a.time, db.frames[static_cast<std::size_t>(to)].time);
}

struct Entries {
    std::int32_t first = 0, last = -1;  // the frames a take may be entered at
};
Entries entries_of(const PoseDatabase& db, const PoseDbClipInfo& ci) {
    Entries e{static_cast<std::int32_t>(ci.first_frame), static_cast<std::int32_t>(ci.first_frame + ci.frame_count) - 1};
    while (e.first <= e.last && db.frames[static_cast<std::size_t>(e.first)].selectable == 0) ++e.first;
    while (e.last > e.first && db.frames[static_cast<std::size_t>(e.last)].selectable == 0) --e.last;
    return e;
}

// Whether the root turns by the asked degrees between two frames of a take, within 45, round either side where that may be. Where no root is bound the path judges it, in the last search alone.
bool turns_as_asked(const PoseDatabase& db, const PoseSearchParams& params, std::int32_t from, std::int32_t to, bool either_side) {
    const std::size_t clip = db.frames[static_cast<std::size_t>(from)].clip_index;
    if (clip >= db.clips.size() || db.clips[clip].motion.empty()) return params.nearer;
    const float over = turned(db, from, to) - params.asked_turn, off = std::abs(either_side ? std::remainder(over, 360.0f) : over);
    return off <= 45 || (params.nearer && off <= std::abs(params.asked_turn) - 44.5f);
}

// The take that plays, the frames around it that play on, and what its row asks of a search.
struct Playing {
    std::int32_t clip = -1, first = 0, last = -1;
    float bias = 0;
    std::uint32_t tags = 0;  // the ones it goes on by
    bool alone = false;  // no other frame of it is looked at
    bool loop = false;

    Playing(const PoseDatabase& db, const PoseSearchParams& params) : bias(std::max(0.0f, params.continuing_bias)), tags(params.tag_mask | (params.kinds_only && params.run_out ? 0 : params.playing_tags)) {
        if (params.current_clip < 0 || static_cast<std::size_t>(params.current_clip) >= db.clip_infos.size() || params.current_frame < 0) return;
        const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(params.current_clip)];
        clip = params.current_clip;
        first = std::max(static_cast<std::int32_t>(ci.first_frame), params.current_frame - 2);
        last = std::min(static_cast<std::int32_t>(ci.first_frame + ci.frame_count) - 1, params.current_frame + 2);
        loop = ci.loop;
        // a turn whose rest is not the asked one does not go on, and one on the spot goes on to its end
        const bool turns = params.asked_turn != 0 && (ci.tag_mask & tags & params.kind_tags) != 0;
        if (turns && (params.from_start ? params.run_out : !turns_as_asked(db, params, params.current_frame, std::max(params.current_frame, entries_of(db, ci).last), params.either_side || !params.nearer))) first = 0, last = -1;
        if (params.run_out) return;
        if (ci.continuing_bias >= 0) bias = ci.continuing_bias;
        alone = ci.no_reselection;
    }
    [[nodiscard]] bool goes_on(std::int32_t frame) const noexcept { return frame >= first && frame <= last; }
    // A loop that keeps to itself also plays through the frames it is not entered at.
    [[nodiscard]] bool through(std::int32_t frame) const noexcept { return alone && loop && goes_on(frame); }
};

// The last frame of a take from which a row of the asked kind still turns as asked, -1: none does.
std::int32_t turns_until(const PoseDatabase& db, const PoseSearchParams& params, std::int32_t clip) {
    const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(clip)];
    if (params.asked_turn == 0 || (ci.tag_mask & params.tag_mask & params.kind_tags) == 0) return std::numeric_limits<std::int32_t>::max();
    if (params.from_start) return -1;  // row_that_turns found none
    const Entries e = entries_of(db, ci);
    const auto fits = [&](std::int32_t f) { return turns_as_asked(db, params, f, e.last, params.either_side || !(params.kinds_only || params.nearer)); };
    if (e.first > e.last || !fits(e.first)) return -1;
    std::int32_t good = e.first, bad = e.last + 1;
    while (bad - good > 1) (fits(good + (bad - good) / 2) ? good : bad) = good + (bad - good) / 2;
    return good;
}

// What a search saw of each row, for explain_pose_search.
struct Seen {
    struct Row { BestFrame open, on, out, out_on; RowRefusal why = RowRefusal::None, why_on = RowRefusal::None; };
    std::vector<Row> rows;
    bool by_turn = false;

    void begin(std::size_t clips) { rows.assign(clips, Row{}), by_turn = false; }
    void take(std::size_t clip, bool goes_on, float cost, std::int32_t frame) { (goes_on ? rows[clip].on : rows[clip].open).offer(cost, frame); }
    void refuse(std::size_t clip, bool goes_on, RowRefusal why, float cost, std::int32_t frame) {
        BestFrame& best = goes_on ? rows[clip].out_on : rows[clip].out;
        best.offer(cost, frame);
        if (best.frame == frame) (goes_on ? rows[clip].why_on : rows[clip].why) = why;
    }
};

// Of the asked kinds the row whose root turns nearest to the asked degrees, and nearer than no turn at all, at the first frame it may be entered.
BestFrame row_that_turns(const PoseDatabase& db, const PoseSearchParams& params, const Playing& playing, Seen* seen = nullptr) {
    BestFrame best;
    for (std::size_t c = 0; c < db.clip_infos.size() && c < db.clips.size() && params.asked_turn != 0 && params.from_start; ++c) {
        const PoseDbClipInfo& ci = db.clip_infos[c];
        if (ci.loop || (ci.tag_mask & params.kind_tags) == 0 || !params.takes(ci.tag_mask, params.tag_mask) || db.clips[c].motion.empty()) continue;
        const Entries e = entries_of(db, ci);
        const float over = e.first <= e.last ? std::abs(turned(db, e.first, e.last) - params.asked_turn) : std::abs(params.asked_turn);
        if (over < std::abs(params.asked_turn)) best.offer(over, e.first);
        if (const bool goes_on = !params.run_out && static_cast<std::int32_t>(c) == playing.clip; seen != nullptr && over < std::abs(params.asked_turn)) seen->take(c, goes_on, over, goes_on ? params.current_frame : e.first);
    }
    if (seen != nullptr) seen->by_turn = best.frame >= 0;
    // the row that plays goes on to its end before it is entered again
    if (best.frame >= 0 && !params.run_out && static_cast<std::int32_t>(db.frames[static_cast<std::size_t>(best.frame)].clip_index) == playing.clip) best.frame = params.current_frame;
    return best;
}

// No row of the asked kind goes the path's way: one that goes round the other side may, then the rows of no kind are searched, not one that goes another way, and those that turn by another angle but nearer than none.
PoseSearchParams next_best(const PoseDatabase& db, PoseSearchParams params, std::array<float, kFeatureDim>& query) noexcept {
    if (std::abs(params.asked_turn) > 150 && !params.from_start && !params.either_side) {
        params.either_side = true;
        // the asked path turns round that side too
        const float share = 1 - 360 / std::abs(params.asked_turn);
        for (std::uint32_t c = kPoseFeatureDim + 2; c + 1 < kFeatureDim; c += 4) {
            if (!(db.sqrt_weight[c] > 0 && db.sqrt_weight[c + 1] > 0)) continue;
            const auto raw = [&](std::uint32_t i) { return static_cast<double>(query[i] / (db.sqrt_weight[i] * db.inv_std[i]) + db.mean[i]); };
            double sine = 0, cosine = 1;
            core::detmath::sincos(core::detmath::atan2(raw(c), raw(c + 1)) * static_cast<double>(share), sine, cosine);
            query[c] = db.sqrt_weight[c] * (static_cast<float>(sine) - db.mean[c]) * db.inv_std[c];
            query[c + 1] = db.sqrt_weight[c + 1] * (static_cast<float>(cosine) - db.mean[c + 1]) * db.inv_std[c + 1];
        }
        return params;
    }
    if (params.asked_turn == 0 || params.from_start) params.tag_mask &= ~params.kind_tags;
    if (params.asked_turn != 0 && params.from_start && params.run_out) params.playing_tags &= ~params.kind_tags;
    params.kinds_only = params.either_side = false;
    params.nearer = !params.from_start;
    if (params.from_start) params.asked_turn = 0;
    return params;
}

void write_result(const PoseDatabase& db, const BestFrame& best, PoseSearchResult& res) {
    if (best.frame < 0) return;
    const PoseDbFrame& win = db.frames[static_cast<std::size_t>(best.frame)];
    res.frame_index = best.frame;
    res.clip_index = static_cast<std::int32_t>(win.clip_index);
    res.time = win.time;
    res.cost = best.cost;
}

float block_lower_bound(const std::array<float, kFeatureDim>& q, const PoseDbBlock& b, float pose_w, float traj_w) noexcept {
    float lb = 0.0f;
    for (std::uint32_t k = 0; k < kPoseFeatureDim; ++k) {
        const float d = q[k] < b.min_f[k] ? (b.min_f[k] - q[k]) : (q[k] > b.max_f[k] ? (q[k] - b.max_f[k]) : 0.0f);
        lb += pose_w * (d * d);
    }
    for (std::uint32_t k = kPoseFeatureDim; k < kFeatureDim; ++k) {
        const float d = q[k] < b.min_f[k] ? (b.min_f[k] - q[k]) : (q[k] > b.max_f[k] ? (q[k] - b.max_f[k]) : 0.0f);
        lb += traj_w * (d * d);
    }
    return lb;
}

}  // namespace

core::json::Value pose_database_to_json(const PoseDbDocument& doc) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Array horizons;
    for (float h : doc.horizons) horizons.emplace_back(static_cast<double>(h));
    Object weights;
    weights.emplace_back("foot_pos", Value(static_cast<double>(doc.weights.foot_pos)));
    weights.emplace_back("foot_vel", Value(static_cast<double>(doc.weights.foot_vel)));
    weights.emplace_back("hips_vel", Value(static_cast<double>(doc.weights.hips_vel)));
    weights.emplace_back("traj_pos", Value(static_cast<double>(doc.weights.traj_pos)));
    weights.emplace_back("traj_facing", Value(static_cast<double>(doc.weights.traj_facing)));
    Array clips;
    for (const PoseDbClipEntry& c : doc.clips) {
        Object o;
        o.emplace_back("clip", Value(c.clip));
        o.emplace_back("tag_mask", Value(static_cast<std::int64_t>(c.tag_mask)));
        o.emplace_back("loop", Value(c.loop));
        o.emplace_back("cost_bias", Value(static_cast<double>(c.cost_bias)));
        if (c.exclude_start > 0.0f) o.emplace_back("exclude_start", Value(static_cast<double>(c.exclude_start)));
        if (c.exclude_end > 0.0f) o.emplace_back("exclude_end", Value(static_cast<double>(c.exclude_end)));
        if (c.no_reselection) o.emplace_back("no_reselection", Value(true));
        if (c.continuing_bias >= 0.0f) o.emplace_back("continuing_bias", Value(static_cast<double>(c.continuing_bias)));
        clips.emplace_back(std::move(o));
    }
    Object root;
    root.emplace_back("format", Value("jage-pose-db"));
    root.emplace_back("version", Value(static_cast<std::int64_t>(1)));
    root.emplace_back("name", Value(doc.name));
    root.emplace_back("avatar", Value(doc.avatar));
    root.emplace_back("sample_rate", Value(static_cast<double>(doc.sample_rate)));
    root.emplace_back("horizons", Value(std::move(horizons)));
    root.emplace_back("weights", Value(std::move(weights)));
    root.emplace_back("foot_contact_speed", Value(static_cast<double>(doc.foot_contact_speed)));
    if (!doc.tags.empty()) {
        Array tags;
        for (const std::string& tag : doc.tags) tags.emplace_back(tag);
        root.emplace_back("tags", Value(std::move(tags)));
    }
    root.emplace_back("clips", Value(std::move(clips)));
    return Value(std::move(root));
}

bool pose_database_from_json(const core::json::Value& v, PoseDbDocument& out, std::string& error) {
    using core::json::Type;
    if (v.type() != Type::Object) { error = "pose database root must be an object"; return false; }
    const auto* fmt = v.find("format");
    if (fmt == nullptr || fmt->type() != Type::String || fmt->as_string() != "jage-pose-db") {
        error = "pose database format must be jage-pose-db";
        return false;
    }
    if (core::newer_format(v, "jage-pose-db", error)) return false;
    out = PoseDbDocument{};
    if (const auto* n = v.find("name"); n != nullptr && n->type() == Type::String) out.name = n->as_string();
    if (const auto* av = v.find("avatar"); av != nullptr && av->type() == Type::String) out.avatar = av->as_string();
    if (const auto* sr = v.find("sample_rate"); sr != nullptr && sr->is_number()) out.sample_rate = static_cast<float>(sr->as_double());
    if (out.sample_rate <= 0.0f) { error = "pose database sample_rate must be positive"; return false; }
    if (const auto* hs = v.find("horizons"); hs != nullptr && hs->type() == Type::Array) {
        const auto& arr = hs->as_array();
        if (arr.size() != 3) { error = "pose database horizons must contain 3 entries"; return false; }
        for (std::size_t i = 0; i < 3; ++i) {
            if (!arr[i].is_number() || arr[i].as_double() <= 0.0) { error = "pose database horizons must be positive numbers"; return false; }
            out.horizons[i] = static_cast<float>(arr[i].as_double());
        }
    }
    if (const auto* ws = v.find("weights"); ws != nullptr && ws->type() == Type::Object) {
        auto read_w = [&](const char* k, float& dst) {
            if (const auto* fv = ws->find(k); fv != nullptr && fv->is_number()) dst = std::max(0.0f, static_cast<float>(fv->as_double()));
        };
        read_w("foot_pos", out.weights.foot_pos);
        read_w("foot_vel", out.weights.foot_vel);
        read_w("hips_vel", out.weights.hips_vel);
        read_w("traj_pos", out.weights.traj_pos);
        read_w("traj_facing", out.weights.traj_facing);
    }
    if (const auto* fcs = v.find("foot_contact_speed"); fcs != nullptr && fcs->is_number()) {
        out.foot_contact_speed = std::max(0.0f, static_cast<float>(fcs->as_double()));
    }
    if (const auto* names = v.find("tags"); names != nullptr) {
        if (names->type() != Type::Array || names->as_array().size() > 32) { error = "pose database tags must be a list of up to 32 names"; return false; }
        for (const core::json::Value& name : names->as_array()) {
            if (name.type() != Type::String) { error = "pose database tags must be a list of up to 32 names"; return false; }
            out.tags.push_back(name.as_string());
        }
    }
    if (const auto* cs = v.find("clips"); cs != nullptr && cs->type() == Type::Array) {
        if (cs->as_array().size() > kPoseDbMaxClips) { error = "pose database exceeds 65535 clip limit"; return false; }
        for (const core::json::Value& row : cs->as_array()) {
            if (row.type() != Type::Object) { error = "pose database clip entry must be an object"; return false; }
            PoseDbClipEntry e;
            const auto* cid = row.find("clip");
            if (cid == nullptr || cid->type() != Type::String || cid->as_string().empty()) { error = "pose database clip entry missing clip id"; return false; }
            e.clip = cid->as_string();
            if (const auto* tm = row.find("tag_mask"); tm != nullptr && tm->is_number()) e.tag_mask = static_cast<std::uint32_t>(tm->as_int());
            if (const auto* lp = row.find("loop"); lp != nullptr && lp->type() == Type::Bool) e.loop = lp->as_bool();
            if (const auto* cb = row.find("cost_bias"); cb != nullptr && cb->is_number()) e.cost_bias = static_cast<float>(cb->as_double());
            if (const auto* es = row.find("exclude_start"); es != nullptr && es->is_number()) e.exclude_start = std::max(0.0f, static_cast<float>(es->as_double()));
            if (const auto* ee = row.find("exclude_end"); ee != nullptr && ee->is_number()) e.exclude_end = std::max(0.0f, static_cast<float>(ee->as_double()));
            if (const auto* nr = row.find("no_reselection"); nr != nullptr && nr->type() == Type::Bool) e.no_reselection = nr->as_bool();
            if (const auto* own = row.find("continuing_bias"); own != nullptr && own->is_number()) e.continuing_bias = static_cast<float>(own->as_double());
            out.clips.push_back(std::move(e));
        }
    }
    return true;
}

bool build_pose_database(const PoseDbDocument& doc, const Skeleton& skeleton, const Avatar* avatar,
                         std::span<const Clip* const> clips, PoseDatabase& out, std::vector<std::string>& warnings, std::string& error) {
    warnings.clear();
    if (skeleton.size() == 0) { error = "pose database skeleton is empty"; return false; }
    if (doc.sample_rate <= 0.0f) { error = "pose database sample_rate must be positive"; return false; }
    if (doc.clips.size() > kPoseDbMaxClips || clips.size() > kPoseDbMaxClips) { error = "pose database exceeds 65535 clips"; return false; }
    if (doc.clips.size() != clips.size()) { error = "pose database clip count mismatch"; return false; }
    if (doc.clips.empty()) { error = "pose database has no clips"; return false; }
    for (float h : doc.horizons) if (h <= 0.0f) { error = "pose database horizons must be positive"; return false; }

    int hips_bone = find_bone_for_slot(skeleton, avatar, "Hips", {"Hips", "hips", "pelvis", "Bip01_Pelvis"});
    int lfoot_bone = find_bone_for_slot(skeleton, avatar, "LeftFoot", {"LeftFoot", "foot_l", "Bip01_L_Foot", "left_foot"});
    int rfoot_bone = find_bone_for_slot(skeleton, avatar, "RightFoot", {"RightFoot", "foot_r", "Bip01_R_Foot", "right_foot"});
    if (avatar == nullptr && (hips_bone < 0 || lfoot_bone < 0 || rfoot_bone < 0)) {
        if (const Profile* prof = builtin_profile("humanoid")) {
            const Avatar auto_av = auto_map(skeleton, *prof);
            if (hips_bone < 0) hips_bone = find_bone_for_slot(skeleton, &auto_av, "Hips", {});
            if (lfoot_bone < 0) lfoot_bone = find_bone_for_slot(skeleton, &auto_av, "LeftFoot", {});
            if (rfoot_bone < 0) rfoot_bone = find_bone_for_slot(skeleton, &auto_av, "RightFoot", {});
        }
    }
    if (hips_bone < 0 || lfoot_bone < 0 || rfoot_bone < 0) {
        error = "pose database skeleton lacks required Hips, LeftFoot or RightFoot bone";
        return false;
    }

    const Quat canonical = align_to_canonical_z(avatar);
    const double dt = 1.0 / static_cast<double>(doc.sample_rate);
    const float inv_2dt = 0.5f * doc.sample_rate;

    out = PoseDatabase{};
    out.name = doc.name;
    out.tags = doc.tags;
    out.avatar_id = parse_hex_id(doc.avatar);
    out.sample_rate = doc.sample_rate;
    out.horizons = doc.horizons;
    out.skeleton = skeleton;
    if (avatar != nullptr) { out.avatar = *avatar; out.has_avatar = true; }
    out.clip_infos.reserve(doc.clips.size());
    out.clips.reserve(doc.clips.size());

    std::vector<std::array<float, kFeatureDim>> raw_features;
    Pose local, model;

    for (std::size_t ci = 0; ci < doc.clips.size(); ++ci) {
        const PoseDbClipEntry& entry = doc.clips[ci];
        if (clips[ci] == nullptr) { error = "missing clip at index " + std::to_string(ci); return false; }
        Clip owned = *clips[ci];
        if (owned.duration <= 0.0f) { error = "clip " + owned.name + " has non-positive duration"; return false; }
        owned.settings.loop = entry.loop;
        const ClipBinding binding = bind_clip(owned, skeleton);
        const int n_frames = std::max(1, core::saturate_cast<int>(std::floor(static_cast<double>(owned.duration) * static_cast<double>(doc.sample_rate) + 1e-6)) + 1);
        const std::uint32_t first = static_cast<std::uint32_t>(out.frames.size());

        std::vector<Vec3> lf_pos(static_cast<std::size_t>(n_frames));
        std::vector<Vec3> rf_pos(static_cast<std::size_t>(n_frames));
        std::vector<Vec3> hp_pos(static_cast<std::size_t>(n_frames));
        std::vector<Vec3> root_pos(static_cast<std::size_t>(n_frames));
        std::vector<float> root_yaw(static_cast<std::size_t>(n_frames));

        const bool has_motion = !owned.motion.empty();
        if (!has_motion) warnings.push_back("clip " + owned.name + ": empty motion table, trajectory offsets set to zero");

        auto sample_root_at = [&](float t) -> RootDelta {
            if (!has_motion) return RootDelta{};
            return root_motion(owned, 0.0f, t);
        };

        struct Joints { Vec3 lf, rf, hp; };
        const auto joints_at = [&](float t) -> Joints {
            local = skeleton.rest;
            sample(owned, binding, t, local);
            strip_root(owned, binding, t, local);
            skeleton.to_model(local, model);
            return {qrotate(canonical, model[static_cast<std::size_t>(lfoot_bone)].t), qrotate(canonical, model[static_cast<std::size_t>(rfoot_bone)].t),
                    qrotate(canonical, model[static_cast<std::size_t>(hips_bone)].t)};
        };
        for (int f = 0; f < n_frames; ++f) {
            const float t = std::min(owned.duration, static_cast<float>(static_cast<double>(f) * dt));
            const Joints now = joints_at(t);
            lf_pos[static_cast<std::size_t>(f)] = now.lf;
            rf_pos[static_cast<std::size_t>(f)] = now.rf;
            hp_pos[static_cast<std::size_t>(f)] = now.hp;
            const RootDelta rd = sample_root_at(t);
            root_pos[static_cast<std::size_t>(f)] = qrotate(canonical, rd.position);
            root_yaw[static_cast<std::size_t>(f)] = yaw_of_quat(qmul(canonical, rd.rotation));
        }

        const bool has_l_markers = clip_has_foot_markers(owned, "plant.L", "lift.L");
        const bool has_r_markers = clip_has_foot_markers(owned, "plant.R", "lift.R");

        for (int f = 0; f < n_frames; ++f) {
            const float t = std::min(owned.duration, static_cast<float>(static_cast<double>(f) * dt));
            const int f_prev = std::max(0, f - 1), f_next = std::min(n_frames - 1, f + 1);
            const float inv_span = entry.loop ? inv_2dt : (f_next != f_prev) ? (doc.sample_rate / static_cast<float>(f_next - f_prev)) : 0.0f;

            // Include root travel delta across [f_prev, f_next] in world-relative foot and hips velocities.
            float t_prev = std::min(owned.duration, static_cast<float>(static_cast<double>(f_prev) * dt));
            float t_next = std::min(owned.duration, static_cast<float>(static_cast<double>(f_next) * dt));
            Joints before{lf_pos[static_cast<std::size_t>(f_prev)], rf_pos[static_cast<std::size_t>(f_prev)], hp_pos[static_cast<std::size_t>(f_prev)]};
            Joints after{lf_pos[static_cast<std::size_t>(f_next)], rf_pos[static_cast<std::size_t>(f_next)], hp_pos[static_cast<std::size_t>(f_next)]};
            // a loop goes on across its end; `sample` and `root_motion` wrap the time
            if (entry.loop && f == 0) t_prev = t - static_cast<float>(dt), before = joints_at(t_prev);
            if (entry.loop && f + 1 == n_frames) t_next = t + static_cast<float>(dt), after = joints_at(t_next);
            const RootDelta step_root = has_motion ? root_motion(owned, t_prev, t_next) : RootDelta{};
            const Vec3 root_disp = qrotate(canonical, step_root.position);
            const Vec3 lf_vel = mul(add(sub(after.lf, before.lf), root_disp), inv_span);
            const Vec3 rf_vel = mul(add(sub(after.rf, before.rf), root_disp), inv_span);
            const Vec3 hp_vel = mul(add(sub(after.hp, before.hp), root_disp), inv_span);

            std::array<float, kFeatureDim> feat{};
            feat[0] = lf_pos[static_cast<std::size_t>(f)].x; feat[1] = lf_pos[static_cast<std::size_t>(f)].y; feat[2] = lf_pos[static_cast<std::size_t>(f)].z;
            feat[3] = lf_vel.x; feat[4] = lf_vel.y; feat[5] = lf_vel.z;
            feat[6] = rf_pos[static_cast<std::size_t>(f)].x; feat[7] = rf_pos[static_cast<std::size_t>(f)].y; feat[8] = rf_pos[static_cast<std::size_t>(f)].z;
            feat[9] = rf_vel.x; feat[10] = rf_vel.y; feat[11] = rf_vel.z;
            feat[12] = hp_vel.x; feat[13] = hp_vel.y; feat[14] = hp_vel.z;

            for (std::size_t h = 0; h < 3; ++h) {
                const float t_fut = t + doc.horizons[h];
                const RootDelta delta = has_motion ? travel_ahead(owned, t, t_fut) : RootDelta{};
                const Vec3 dpos = qrotate(canonical, delta.position);
                const float dyaw = yaw_of_quat(qmul(canonical, qmul(delta.rotation, qconj(canonical))));
                double sy = 0, cy = 1;
                core::detmath::sincos(static_cast<double>(dyaw), sy, cy);
                const std::size_t base = kPoseFeatureDim + h * 4;
                feat[base + 0] = dpos.x;
                feat[base + 1] = dpos.z;
                feat[base + 2] = static_cast<float>(sy);
                feat[base + 3] = static_cast<float>(cy);
            }

            const bool l_planted = has_l_markers ? clip_marker_planted_at(owned, t, "plant.L", "lift.L") : (length(lf_vel) <= doc.foot_contact_speed);
            const bool r_planted = has_r_markers ? clip_marker_planted_at(owned, t, "plant.R", "lift.R") : (length(rf_vel) <= doc.foot_contact_speed);
            const bool sel = (t >= entry.exclude_start - 1e-5f) && (t <= owned.duration - entry.exclude_end + 1e-5f);

            PoseDbFrame fr;
            fr.clip_index = static_cast<std::uint16_t>(ci);
            fr.foot_contacts = static_cast<std::uint8_t>((l_planted ? 1u : 0u) | (r_planted ? 2u : 0u));
            fr.selectable = sel ? 1u : 0u;
            fr.time = t;
            out.frames.push_back(fr);
            raw_features.push_back(feat);
        }

        PoseDbClipInfo info;
        info.asset_id = parse_hex_id(entry.clip);
        info.duration = owned.duration;
        info.sample_rate = owned.sample_rate;
        info.tag_mask = entry.tag_mask;
        info.first_frame = first;
        info.frame_count = static_cast<std::uint32_t>(n_frames);
        info.cost_bias = entry.cost_bias;
        info.continuing_bias = entry.continuing_bias;
        info.no_reselection = entry.no_reselection;
        info.loop = entry.loop;
        out.clip_infos.push_back(info);
        out.clips.push_back(std::move(owned));
    }

    // Per-channel mean, std-dev and sqrt(weight) normalization across all frames.
    const double inv_n = 1.0 / static_cast<double>(raw_features.size());
    std::array<double, kFeatureDim> mean_d{};
    for (const auto& rf : raw_features) for (std::uint32_t k = 0; k < kFeatureDim; ++k) mean_d[k] += static_cast<double>(rf[k]);
    for (std::uint32_t k = 0; k < kFeatureDim; ++k) mean_d[k] *= inv_n;

    std::array<double, kFeatureDim> var_d{};
    for (const auto& rf : raw_features) {
        for (std::uint32_t k = 0; k < kFeatureDim; ++k) {
            const double d = static_cast<double>(rf[k]) - mean_d[k];
            var_d[k] += d * d;
        }
    }
    const std::array<float, kFeatureDim> raw_w = {
        doc.weights.foot_pos, doc.weights.foot_pos, doc.weights.foot_pos,
        doc.weights.foot_vel, doc.weights.foot_vel, doc.weights.foot_vel,
        doc.weights.foot_pos, doc.weights.foot_pos, doc.weights.foot_pos,
        doc.weights.foot_vel, doc.weights.foot_vel, doc.weights.foot_vel,
        doc.weights.hips_vel, doc.weights.hips_vel, doc.weights.hips_vel,
        doc.weights.traj_pos, doc.weights.traj_pos, doc.weights.traj_facing, doc.weights.traj_facing,
        doc.weights.traj_pos, doc.weights.traj_pos, doc.weights.traj_facing, doc.weights.traj_facing,
        doc.weights.traj_pos, doc.weights.traj_pos, doc.weights.traj_facing, doc.weights.traj_facing,
    };
    for (std::uint32_t k = 0; k < kFeatureDim; ++k) {
        out.mean[k] = static_cast<float>(mean_d[k]);
        const float sd = std::max(kMinStd, static_cast<float>(std::sqrt(var_d[k] * inv_n)));
        out.inv_std[k] = 1.0f / sd;
        out.sqrt_weight[k] = std::sqrt(std::max(0.0f, raw_w[k]));
    }
    for (std::size_t i = 0; i < out.frames.size(); ++i) {
        for (std::uint32_t k = 0; k < kFeatureDim; ++k) {
            out.frames[i].features[k] = out.sqrt_weight[k] * (raw_features[i][k] - out.mean[k]) * out.inv_std[k];
        }
    }

    // Build tight AABB acceleration blocks (up to 64 frames per block, never straddling clip boundaries).
    for (const PoseDbClipInfo& ci : out.clip_infos) {
        const std::size_t clip_end = static_cast<std::size_t>(ci.first_frame + ci.frame_count);
        for (std::size_t start = static_cast<std::size_t>(ci.first_frame); start < clip_end; start += kPoseDbBlockSize) {
            const std::size_t count = std::min<std::size_t>(kPoseDbBlockSize, clip_end - start);
            PoseDbBlock b;
            b.first_frame = static_cast<std::uint32_t>(start);
            b.frame_count = static_cast<std::uint32_t>(count);
            b.min_cost_bias = std::numeric_limits<float>::infinity();
            for (std::uint32_t k = 0; k < kFeatureDim; ++k) {
                b.min_f[k] = std::numeric_limits<float>::infinity();
                b.max_f[k] = -std::numeric_limits<float>::infinity();
            }
            for (std::size_t i = start; i < start + count; ++i) {
                const PoseDbFrame& fr = out.frames[i];
                if (fr.selectable == 0) continue;
                b.has_selectable = true;
                b.tag_mask_union |= ci.tag_mask;
                b.min_cost_bias = std::min(b.min_cost_bias, ci.cost_bias);
                for (std::uint32_t k = 0; k < kFeatureDim; ++k) {
                    b.min_f[k] = std::min(b.min_f[k], fr.features[k]);
                    b.max_f[k] = std::max(b.max_f[k], fr.features[k]);
                }
            }
            if (!b.has_selectable) {
                b.min_cost_bias = 0.0f;
                b.min_f.fill(0.0f);
                b.max_f.fill(0.0f);
            }
            out.blocks.push_back(b);
        }
    }
    return true;
}

std::vector<std::uint8_t> serialize_pose_database(const PoseDatabase& db) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), kMagic, kMagic + 8);
    write_u32(out, kPoseDbEncoderVersion);
    write_u64(out, db.avatar_id);
    write_f32(out, db.sample_rate);
    for (float h : db.horizons) write_f32(out, h);
    write_u32(out, static_cast<std::uint32_t>(db.clip_infos.size()));
    write_u32(out, static_cast<std::uint32_t>(db.frames.size()));
    write_u32(out, static_cast<std::uint32_t>(db.blocks.size()));
    for (float v : db.mean) write_f32(out, v);
    for (float v : db.inv_std) write_f32(out, v);
    for (float v : db.sqrt_weight) write_f32(out, v);
    for (const PoseDbClipInfo& c : db.clip_infos) {
        write_u64(out, c.asset_id);
        write_f32(out, c.duration);
        write_f32(out, c.sample_rate);
        write_u32(out, c.tag_mask);
        write_u32(out, c.first_frame);
        write_u32(out, c.frame_count);
        write_f32(out, c.cost_bias);
        write_f32(out, c.continuing_bias);
        out.push_back(static_cast<std::uint8_t>((c.loop ? 1u : 0u) | (c.no_reselection ? 2u : 0u)));
    }
    for (const PoseDbFrame& fr : db.frames) {
        for (float v : fr.features) write_f32(out, v);
        write_u16(out, fr.clip_index);
        out.push_back(fr.foot_contacts);
        out.push_back(fr.selectable);
        write_f32(out, fr.time);
    }
    for (const PoseDbBlock& b : db.blocks) {
        for (float v : b.min_f) write_f32(out, v);
        for (float v : b.max_f) write_f32(out, v);
        write_u32(out, b.tag_mask_union);
        write_f32(out, b.min_cost_bias);
        write_u32(out, b.first_frame);
        write_u32(out, b.frame_count);
        out.push_back(b.has_selectable ? 1u : 0u);
    }
    return out;
}

bool deserialize_pose_database(std::span<const std::uint8_t> bytes, PoseDatabase& out, std::string& error) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), kMagic, 8) != 0) {
        error = "invalid pose database magic";
        return false;
    }
    Reader r{bytes, 8};
    std::uint32_t ver = 0, n_clips = 0, n_frames = 0, n_blocks = 0;
    out = PoseDatabase{};
    if (!r.u32(ver) || ver != kPoseDbEncoderVersion) { error = "unsupported pose database version"; return false; }
    if (!r.u64(out.avatar_id) || !r.f32(out.sample_rate)) { error = "truncated pose database header"; return false; }
    for (float& h : out.horizons) if (!r.f32(h)) { error = "truncated pose database horizons"; return false; }
    if (!r.u32(n_clips) || !r.u32(n_frames) || !r.u32(n_blocks)) { error = "truncated pose database counts"; return false; }
    if (n_clips > kPoseDbMaxClips) { error = "pose database clip count out of bounds"; return false; }
    for (float& v : out.mean) if (!r.f32(v)) { error = "truncated pose database mean"; return false; }
    for (float& v : out.inv_std) if (!r.f32(v)) { error = "truncated pose database inv_std"; return false; }
    for (float& v : out.sqrt_weight) if (!r.f32(v)) { error = "truncated pose database sqrt_weight"; return false; }
    out.clip_infos.resize(n_clips);
    for (PoseDbClipInfo& c : out.clip_infos) {
        std::uint8_t lp = 0;
        if (!r.u64(c.asset_id) || !r.f32(c.duration) || !r.f32(c.sample_rate) || !r.u32(c.tag_mask)
            || !r.u32(c.first_frame) || !r.u32(c.frame_count) || !r.f32(c.cost_bias) || !r.f32(c.continuing_bias) || !r.u8(lp)) {
            error = "truncated pose database clip info";
            return false;
        }
        c.loop = (lp & 1u) != 0;
        c.no_reselection = (lp & 2u) != 0;
    }
    out.frames.resize(n_frames);
    for (PoseDbFrame& fr : out.frames) {
        for (float& v : fr.features) if (!r.f32(v)) { error = "truncated pose database frame features"; return false; }
        if (!r.u16(fr.clip_index) || !r.u8(fr.foot_contacts) || !r.u8(fr.selectable) || !r.f32(fr.time)) {
            error = "truncated pose database frame metadata";
            return false;
        }
        if (fr.clip_index >= n_clips) { error = "pose database frame clip index out of bounds"; return false; }
    }
    out.blocks.resize(n_blocks);
    for (PoseDbBlock& b : out.blocks) {
        std::uint8_t hs = 0;
        for (float& v : b.min_f) if (!r.f32(v)) { error = "truncated pose database block min"; return false; }
        for (float& v : b.max_f) if (!r.f32(v)) { error = "truncated pose database block max"; return false; }
        if (!r.u32(b.tag_mask_union) || !r.f32(b.min_cost_bias) || !r.u32(b.first_frame) || !r.u32(b.frame_count) || !r.u8(hs)) {
            error = "truncated pose database block metadata";
            return false;
        }
        b.has_selectable = hs != 0;
    }
    return true;
}

void build_pose_query(const PoseDatabase& db, std::int32_t current_frame, std::span<const TrajectoryPoint> trajectory,
                      std::array<float, kFeatureDim>& out_query) {
    out_query.fill(0.0f);
    if (current_frame >= 0 && static_cast<std::size_t>(current_frame) < db.frames.size()) {
        const auto& f = db.frames[static_cast<std::size_t>(current_frame)].features;
        for (std::uint32_t k = 0; k < kPoseFeatureDim; ++k) out_query[k] = f[k];
    }

    // Sort a stack-local copy of up to 4 trajectory points with implicit (0, (0,0), 0) origin anchor.
    std::array<TrajectoryPoint, 5> pts{};
    std::size_t count = 1;
    pts[0] = TrajectoryPoint{0.0f, {0.0f, 0.0f}, 0.0f};
    const std::size_t take = std::min<std::size_t>(4, trajectory.size());
    for (std::size_t i = 0; i < take; ++i) {
        if (trajectory[i].time > 0.0f) pts[count++] = trajectory[i];
    }
    std::sort(pts.begin() + 1, pts.begin() + static_cast<std::ptrdiff_t>(count),
              [](const TrajectoryPoint& a, const TrajectoryPoint& b) { return a.time < b.time; });

    for (std::size_t h = 0; h < 3; ++h) {
        const float target_t = db.horizons[h];
        float px = 0.0f, pz = 0.0f, yaw_deg = 0.0f;
        if (count > 1) {
            if (target_t >= pts[count - 1].time) {
                px = pts[count - 1].position.x;
                pz = pts[count - 1].position.y;
                yaw_deg = pts[count - 1].facing_deg;
            } else {
                std::size_t seg = 0;
                while (seg + 1 < count && pts[seg + 1].time < target_t) ++seg;
                const TrajectoryPoint& a = pts[seg];
                const TrajectoryPoint& b = pts[seg + 1];
                const float span = b.time - a.time;
                const float u = span > 1e-6f ? std::clamp((target_t - a.time) / span, 0.0f, 1.0f) : 0.0f;
                px = a.position.x + (b.position.x - a.position.x) * u;
                pz = a.position.y + (b.position.y - a.position.y) * u;
                yaw_deg = a.facing_deg + wrap_deg_180(b.facing_deg - a.facing_deg) * u;
            }
        }
        double sy = 0, cy = 1;
        core::detmath::sincos(static_cast<double>(yaw_deg) * kDegToRad, sy, cy);
        const std::size_t base = kPoseFeatureDim + h * 4;
        const float raw[4] = {px, pz, static_cast<float>(sy), static_cast<float>(cy)};
        for (std::size_t c = 0; c < 4; ++c) {
            const std::size_t k = base + c;
            out_query[k] = db.sqrt_weight[k] * (raw[c] - db.mean[k]) * db.inv_std[k];
        }
    }
}

// Searches until one finds a row, each against the path as it was asked but for the one round the other side.
template <class Search>
static PoseSearchResult search_in_turn(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, PoseSearchParams params, const Search& search) {
    PoseSearchResult res = search(db, query, params);
    while (res.frame_index < 0 && params.kinds_only) {
        auto path = query;
        params = next_best(db, params, path);
        res = search(db, path, params);
    }
    return res;
}

static PoseSearchResult search_once(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params) {
    PoseSearchResult res;
    if (db.frames.empty() || db.clip_infos.empty() || params.tag_mask == 0) return res;
    const Playing playing(db, params);
    if (const BestFrame turns = row_that_turns(db, params, playing); turns.frame >= 0) {
        write_result(db, turns, res);
        return res;
    }
    const float pose_w = params.current_frame >= 0 ? std::max(0.0f, params.pose_weight) : 0.0f;
    const float traj_w = std::max(0.0f, params.trajectory_weight);

    const auto find = [&](PoseSearchFrom from, float path_limit) {
        BestFrame best;
        const auto looked_at = [&](const PoseDbClipInfo& ci, std::uint32_t tags) {
            return params.takes(ci.tag_mask, tags) && (from == PoseSearchFrom::All || ci.loop == (from == PoseSearchFrom::Loops));
        };
        const auto offer = [&](std::int32_t f, const PoseDbFrame& fr, const PoseDbClipInfo& ci, float bias) {
            if (!playing.goes_on(f) && ((params.kinds_only && !same_way(db, query, fr.features)) || too_late(db, params, f))) return;
            if ((fr.selectable == 0 && !playing.through(f)) || (from == PoseSearchFrom::Loops && path_cost(query, db, f, params) > path_limit)) return;
            best.offer(frame_distance_sq(query, fr.features, pose_w, traj_w) + ci.cost_bias - bias, f);
        };

        // Step A: evaluate the continuing window first to seed the best cost cleanly before AABB pruning.
        if (playing.clip >= 0) {
            const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(playing.clip)];
            if (looked_at(ci, playing.tags))
                for (std::int32_t f = playing.first; f <= playing.last; ++f) offer(f, db.frames[static_cast<std::size_t>(f)], ci, playing.bias);
        }

        // Step B: AABB-accelerated block scan with sound min_cost_bias lower bound; a block lies within one take.
        std::int32_t asked = -1, until = 0;
        for (const PoseDbBlock& b : db.blocks) {
            const std::int32_t clip = db.frames[b.first_frame].clip_index;
            const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(clip)];
            if (clip != asked) asked = clip, until = turns_until(db, params, clip);
            if (!b.has_selectable || (b.tag_mask_union & params.tag_mask) == 0 || !looked_at(ci, params.tag_mask) || static_cast<std::int32_t>(b.first_frame) > until || (playing.alone && clip == playing.clip)) {
                ++res.blocks_pruned;
                continue;
            }
            if (std::isfinite(best.cost)) {
                const float lb = block_lower_bound(query, b, pose_w, traj_w);
                if (lb > best.cost - b.min_cost_bias + 1e-5f) {
                    ++res.blocks_pruned;
                    continue;
                }
            }
            ++res.blocks_scanned;
            const std::int32_t end = static_cast<std::int32_t>(b.first_frame + b.frame_count);
            for (std::int32_t f = static_cast<std::int32_t>(b.first_frame); f < end && f <= until; ++f)
                if (!playing.goes_on(f)) offer(f, db.frames[static_cast<std::size_t>(f)], ci, 0);
        }
        return best;
    };
    write_result(db, params.run_out ? follow_up(db, query, params, find) : find(PoseSearchFrom::All, 0), res);
    return res;
}

PoseSearchResult search_pose_database(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params) { return search_in_turn(db, query, params, search_once); }

static PoseSearchResult search_every_frame(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params, Seen* seen) {
    PoseSearchResult res;
    if (db.frames.empty() || db.clip_infos.empty() || params.tag_mask == 0) return res;
    if (seen != nullptr) seen->begin(db.clip_infos.size());
    const Playing playing(db, params);
    if (const BestFrame turns = row_that_turns(db, params, playing, seen); turns.frame >= 0) {
        write_result(db, turns, res);
        return res;
    }
    const float pose_w = params.current_frame >= 0 ? std::max(0.0f, params.pose_weight) : 0.0f;
    const float traj_w = std::max(0.0f, params.trajectory_weight);
    const auto find = [&](PoseSearchFrom from, float path_limit) {
        BestFrame best;
        std::int32_t asked = -1, until = 0;
        for (std::size_t i = 0; i < db.frames.size(); ++i) {
            const PoseDbFrame& fr = db.frames[i];
            const PoseDbClipInfo& ci = db.clip_infos[fr.clip_index];
            const std::int32_t fi = static_cast<std::int32_t>(i);
            const bool goes_on = playing.goes_on(fi);
            const auto cost = [&] { return frame_distance_sq(query, fr.features, pose_w, traj_w) + ci.cost_bias - (goes_on ? playing.bias : 0.0f); };
            const auto refuse = [&](RowRefusal why) { if (seen != nullptr) seen->refuse(fr.clip_index, goes_on, why, cost(), fi); };
            if (!params.takes(ci.tag_mask, goes_on ? playing.tags : params.tag_mask)) { refuse((ci.tag_mask & params.kind_tags) != 0 || params.kinds_only ? RowRefusal::Kind : RowRefusal::Tags); continue; }
            if (fr.selectable == 0 && !playing.through(fi)) { refuse(RowRefusal::NotEntered); continue; }
            if (!goes_on && params.kinds_only && !same_way(db, query, fr.features)) { refuse(RowRefusal::OtherWay); continue; }
            if (!goes_on && too_late(db, params, fi)) { refuse(RowRefusal::TooLate); continue; }
            if (playing.alone && static_cast<std::int32_t>(fr.clip_index) == playing.clip && !goes_on) { refuse(RowRefusal::PlaysOn); continue; }
            if (static_cast<std::int32_t>(fr.clip_index) != asked) asked = static_cast<std::int32_t>(fr.clip_index), until = turns_until(db, params, asked);
            if (!goes_on && fi > until) { refuse(RowRefusal::OtherTurn); continue; }
            if (from != PoseSearchFrom::All && ci.loop != (from == PoseSearchFrom::Loops)) continue;
            if (from == PoseSearchFrom::Loops && path_cost(query, db, fi, params) > path_limit) { refuse(RowRefusal::PathTooFar); continue; }
            const float c = cost();
            best.offer(c, fi);
            if (seen != nullptr) seen->take(fr.clip_index, goes_on, c, fi);
        }
        return best;
    };
    write_result(db, params.run_out ? follow_up(db, query, params, find) : find(PoseSearchFrom::All, 0), res);
    return res;
}
static PoseSearchResult search_once_brute(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params) { return search_every_frame(db, query, params, nullptr); }

bool goes_the_way(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, std::int32_t frame) noexcept {
    return frame >= 0 && static_cast<std::size_t>(frame) < db.frames.size() && same_way(db, query, db.frames[static_cast<std::size_t>(frame)].features);
}

PoseSearchResult search_pose_database_brute(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params) { return search_in_turn(db, query, params, search_once_brute); }

SearchReport explain_pose_search(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params) {
    SearchReport out;
    Seen seen;
    std::array<float, kFeatureDim> path = query;  // as the last of the searches in turn asked for it
    int turns = 0;
    out.result = search_in_turn(db, query, params, [&](const PoseDatabase& d, const std::array<float, kFeatureDim>& q, const PoseSearchParams& p) {
        path = q;
        ++turns;
        return search_every_frame(d, q, p, &seen);
    });
    out.by_turn = seen.by_turn;
    out.other_kind = turns > 1;
    const float pose_w = params.current_frame >= 0 ? std::max(0.0f, params.pose_weight) : 0.0f, traj_w = std::max(0.0f, params.trajectory_weight);
    const auto add_row = [&](const BestFrame& best, bool goes_on, RowRefusal why) {
        const auto& features = db.frames[static_cast<std::size_t>(best.frame)].features;
        RankedRow row{static_cast<std::int32_t>(db.frames[static_cast<std::size_t>(best.frame)].clip_index), best.frame, best.cost, frame_distance_sq(path, features, pose_w, 0), frame_distance_sq(path, features, 0, traj_w), 0, why, goes_on};
        if (!seen.by_turn) row.bias = row.cost - row.pose - row.path;
        out.rows.push_back(row);
    };
    for (std::size_t c = 0; c < seen.rows.size(); ++c) {
        const Seen::Row& r = seen.rows[c];
        if (r.on.frame >= 0) add_row(r.on, true, RowRefusal::None);
        else if (r.out_on.frame >= 0) add_row(r.out_on, true, r.why_on);
        if (r.open.frame >= 0) add_row(r.open, false, RowRefusal::None);
        else if (r.out.frame >= 0 && static_cast<std::int32_t>(c) != params.current_clip) add_row(r.out, false, r.why);
    }
    // the chosen row stands first: a take that ran out gives way to a loop that may cost more
    std::stable_sort(out.rows.begin(), out.rows.end(), [&](const RankedRow& a, const RankedRow& b) {
        const bool wins = a.frame == out.result.frame_index && a.refused == RowRefusal::None;
        if (wins != (b.frame == out.result.frame_index && b.refused == RowRefusal::None)) return wins;
        if ((a.refused == RowRefusal::None) != (b.refused == RowRefusal::None)) return a.refused == RowRefusal::None;
        return a.cost != b.cost ? a.cost < b.cost : a.frame < b.frame;
    });
    return out;
}

std::array<TrajectoryPoint, 3> path_of_frame(const PoseDatabase& db, std::int32_t frame) noexcept {
    std::array<TrajectoryPoint, 3> out{};
    if (frame < 0 || static_cast<std::size_t>(frame) >= db.frames.size()) return out;
    const auto& f = db.frames[static_cast<std::size_t>(frame)].features;
    const auto raw = [&](std::uint32_t c) { return db.sqrt_weight[c] > 0 ? f[c] / (db.sqrt_weight[c] * db.inv_std[c]) + db.mean[c] : db.mean[c]; };
    for (std::uint32_t h = 0; h < 3; ++h) {
        const std::uint32_t base = kPoseFeatureDim + h * 4;
        out[h] = {db.horizons[h], {raw(base), raw(base + 1)}, static_cast<float>(core::detmath::atan2(static_cast<double>(raw(base + 2)), static_cast<double>(raw(base + 3))) / kDegToRad)};
    }
    return out;
}

Quat from_path_space(const Avatar* avatar) { return qconj(align_to_canonical_z(avatar)); }

std::int32_t database_frame_at(const PoseDatabase& db, std::int32_t clip_index, float clip_seconds) noexcept {
    if (clip_index < 0 || static_cast<std::size_t>(clip_index) >= db.clip_infos.size()) return -1;
    const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(clip_index)];
    if (ci.frame_count == 0) return -1;
    float t = clip_seconds;
    if (ci.loop && ci.duration > 0.0f) {
        t = static_cast<float>(core::detmath::fmod(static_cast<double>(t), static_cast<double>(ci.duration)));
        if (t < 0.0f) t += ci.duration;
    } else {
        t = std::clamp(t, 0.0f, ci.duration);
    }
    const int offset = std::clamp(core::saturate_cast<int>(std::floor(static_cast<double>(t) * static_cast<double>(db.sample_rate) + 0.5)),
                                  0, static_cast<int>(ci.frame_count) - 1);
    return static_cast<std::int32_t>(ci.first_frame) + offset;
}

void step_before_start(Pose& pose, const Pose& second, const Pose& third, float steps) noexcept {
    const float two = 0.5f * steps * (steps + 1), one = -steps - two;
    const auto back = [&](Vec3 first_step, Vec3 second_step) { return add(mul(first_step, one), mul(second_step, two)); };
    for (std::size_t i = 0; i < pose.size() && i < second.size() && i < third.size(); ++i) {
        Bone& b = pose[i];
        const Bone &n = second[i], &m = third[i];
        b.t = add(b.t, back(sub(n.t, b.t), sub(m.t, n.t)));
        b.s = add(b.s, back(sub(n.s, b.s), sub(m.s, n.s)));
        b.r = qnormalize(qmul(rotvec_to_quat(back(quat_to_rotvec(qmul(n.r, qconj(b.r))), quat_to_rotvec(qmul(m.r, qconj(n.r))))), b.r));
    }
}

namespace {

// A leg in the figure's space.
struct Leg {
    Bone above, hip, knee, foot;
    Vec3 ball{};
    // where the knee lies beside the line from hip to foot
    Vec3 bend() const noexcept {
        const Vec3 line = normalize(sub(foot.t, hip.t)), off = sub(knee.t, hip.t);
        return sub(off, mul(line, dot(off, line)));
    }
};

bool leg_of(const Inertializer::Feet* feet, std::size_t side, const Pose& pose, Leg& leg) {
    if (feet == nullptr || feet->rig == nullptr || feet->foot[side] < 0) return false;
    const Skeleton& rig = *feet->rig;
    if (rig.parents.size() != pose.size()) return false;
    const auto up = [&rig](int bone) { return bone < 0 ? -1 : rig.parents[static_cast<std::size_t>(bone)]; };
    const auto own = [&pose](int bone) -> const Bone& { return pose[static_cast<std::size_t>(bone)]; };
    const int foot = feet->foot[side], knee = up(foot), hip = up(knee), ball = feet->ball[side];
    if (hip < 0) return false;
    leg.above = up(hip) < 0 ? Bone{} : detail::segment(rig, pose, -1, up(hip));
    leg.hip = compose(leg.above, own(hip));
    leg.knee = compose(leg.hip, own(knee));
    leg.foot = compose(leg.knee, own(foot));
    leg.ball = ball < 0 ? leg.foot.t : compose(leg.foot, detail::segment(rig, pose, foot, ball)).t;
    return true;
}

// What a leg keeps from the cut it is drawn at. Its front is the figure's at rest, left crossed with up, a twentieth of the leg long.
Inertializer::Stood stands(const Inertializer::Feet& feet, std::size_t side, const Leg& leg) {
    Inertializer::Stood s{leg.foot.t.y, leg.ball.y, qrotate(qconj(leg.hip.r), leg.bend()), {}};
    Leg rest, other;
    if (!leg_of(&feet, side, feet.rig->rest, rest)) return s;
    Vec3 left{1, 0, 0};
    if (leg_of(&feet, 1 - side, feet.rig->rest, other)) left = mul(sub(rest.hip.t, other.hip.t), side == 0 ? 1.0f : -1.0f);
    const float wide = std::sqrt(left.x * left.x + left.z * left.z);
    const Vec3 ahead = wide > 1e-6f ? Vec3{-left.z / wide, 0, left.x / wide} : Vec3{0, 0, 1}, line = normalize(sub(rest.foot.t, rest.hip.t));
    const float size = 0.05f * (length(sub(leg.knee.t, leg.hip.t)) + length(sub(leg.foot.t, leg.knee.t)));
    s.front = qrotate(qconj(rest.hip.r), mul(sub(ahead, mul(line, dot(ahead, line))), size));
    return s;
}

// Keeps the foot of `pose` over the lower of its height at the cut and in `source`, and its knee no farther back than both, by hip and
// knee; the foot keeps its turn.
void keep_foot_up(const Inertializer::Feet& feet, std::size_t side, const Leg& source, const Inertializer::Stood& stood, Pose& pose) {
    Leg leg;
    if (!leg_of(&feet, side, pose, leg)) return;
    const float raise = std::max({0.0f, std::min(source.foot.t.y, stood.ankle) - leg.foot.t.y, std::min(source.ball.y, stood.ball) - leg.ball.y});
    const float thigh = length(sub(leg.knee.t, leg.hip.t)), shin = length(sub(leg.foot.t, leg.knee.t));
    if (thigh < 1e-6f || shin < 1e-6f) return;
    const Vec3 line = normalize(sub(leg.foot.t, leg.hip.t)), bend = leg.bend();
    const auto carried = [&](Vec3 v) { v = qrotate(leg.hip.r, v); return sub(v, mul(line, dot(v, line))); };
    const Vec3 taken = carried(qrotate(qconj(source.hip.r), source.bend())), kept = carried(stood.bend);
    // the front is the figure's, unless a take bends the knee far to the other side
    const Vec3 way_front = add(dot(taken, taken) > dot(kept, kept) ? taken : kept, carried(stood.front));
    const float clear = length(way_front);
    const Vec3 front = clear > 1e-6f ? mul(way_front, 1.0f / clear) : Vec3{};
    const float ahead = dot(bend, front), behind = std::min({0.0f, dot(taken, front), dot(kept, front)}), tiny = 1e-5f * (thigh + shin);
    const bool wrong = ahead < behind - tiny;
    if (raise < tiny && !wrong) return;
    const Vec3 way = sub(add(leg.foot.t, {0, raise, 0}), leg.hip.t), along = normalize(way);
    float reach = std::clamp(length(way), std::abs(thigh - shin) + 1e-4f, thigh + shin);
    // Squares with a sign: what a leg gets shorter goes into the square of its knee's way, so a knee that starts behind passes straight.
    const auto square = [](float v) { return v * std::abs(v); };
    const auto share = [&](float r) { return std::clamp((thigh * thigh + r * r - shin * shin) / (2 * thigh * r), -1.0f, 1.0f); };
    const auto knee_square = [&](float r) { return thigh * thigh * (1 - share(r) * share(r)); };
    const float drawn = wrong ? 2 * square(behind) - square(ahead) : square(ahead), bent = knee_square(reach);
    const float sagittal = drawn + bent - dot(bend, bend);
    const Vec3 aside = sub(bend, mul(front, ahead));
    if (behind < 0 && ahead < 0) {
        const auto chord = [&](float knee) { return std::sqrt(std::max(0.0f, thigh * thigh - knee)) + std::sqrt(std::max(0.0f, shin * shin - knee)); };
        reach = std::clamp(reach + chord(dot(aside, aside) + std::abs(sagittal)) - chord(bent), std::abs(thigh - shin) + 1e-4f, thigh + shin);
    }
    const float to_front = drawn < 0 ? std::copysign(std::sqrt(std::abs(sagittal)), sagittal) : std::sqrt(std::max(0.0f, sagittal));
    const Vec3 beside = add(aside, mul(front, to_front));
    const Vec3 turned = qrotate(qfrom_to(line, along), length(beside) > 1e-6f ? beside : front);
    const Vec3 out = sub(turned, mul(along, dot(turned, along)));
    if (length(out) < 1e-7f) return;
    const float part = share(reach);
    const Vec3 knee_at = add(leg.hip.t, add(mul(along, thigh * part), mul(normalize(out), thigh * std::sqrt(1 - part * part))));
    const Vec3 foot_at = add(leg.hip.t, mul(along, reach));
    const Quat hip = qmul(qfrom_to(sub(leg.knee.t, leg.hip.t), sub(knee_at, leg.hip.t)), leg.hip.r);
    const Quat knee = qmul(qfrom_to(sub(leg.foot.t, leg.knee.t), sub(foot_at, knee_at)), leg.knee.r);
    const auto foot_bone = static_cast<std::size_t>(feet.foot[side]);
    const auto knee_bone = static_cast<std::size_t>(feet.rig->parents[foot_bone]), hip_bone = static_cast<std::size_t>(feet.rig->parents[knee_bone]);
    pose[hip_bone].r = qnormalize(qmul(qconj(leg.above.r), hip));
    pose[knee_bone].r = qnormalize(qmul(qconj(hip), knee));
    pose[foot_bone].r = qnormalize(qmul(qconj(knee), leg.foot.r));
}

}  // namespace

void Inertializer::reset() noexcept {
    springs.clear();
    prev_pose.clear();
    prev_vt.clear();
    prev_vr.clear();
    prev_vs.clear();
    initialized = false;
    active = false;
}

void Inertializer::carry_on(float dt, Pose& out) noexcept {
    out = prev_pose;
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i].t = add(out[i].t, mul(prev_vt[i], dt));
        out[i].r = qnormalize(qmul(rotvec_to_quat(mul(prev_vr[i], dt)), out[i].r));
        out[i].s = add(out[i].s, mul(prev_vs[i], dt));
    }
    for (BoneSpring& s : springs) s = BoneSpring{};
}

void Inertializer::step(Pose& pose, float dt, float half_life, const Cut* cut, const Feet* feet) noexcept {
    const std::size_t n = pose.size();
    if (n == 0) return;
    if (!initialized || prev_pose.size() != n || dt <= 0.0f || dt > 0.25f) {
        springs.assign(n, BoneSpring{});
        prev_pose = pose;
        prev_vt.assign(n, Vec3{});
        prev_vr.assign(n, Vec3{});
        prev_vs.assign(n, Vec3{});
        initialized = true;
        active = false;
        return;
    }

    if (active) {
        const float hl = std::clamp(half_life, 0.02f, 1.0f);
        const float y = kFourLn2 / hl;
        const float ey = static_cast<float>(core::detmath::exp(-static_cast<double>(y) * static_cast<double>(dt)));
        float max_energy = 0.0f;
        auto decay_vec = [y, ey, dt, &max_energy](Vec3& x, Vec3& v) noexcept {
            const Vec3 j1 = add(v, mul(x, y));
            x = mul(add(x, mul(j1, dt)), ey);
            v = mul(sub(v, mul(j1, y * dt)), ey);
            max_energy = std::max(max_energy, dot(x, x) + dot(v, v) * 0.01f);
        };
        for (std::size_t i = 0; i < n; ++i) {
            decay_vec(springs[i].xt, springs[i].vt);
            decay_vec(springs[i].xr, springs[i].vr);
            decay_vec(springs[i].xs, springs[i].vs);
        }
        if (max_energy < 1e-10f) {
            springs.assign(n, BoneSpring{});
            active = false;
        }
    }
    if (cut != nullptr && cut->from.size() == n && cut->from_begin.size() == n && cut->from_end.size() == n && cut->to_begin.size() == n && cut->to_end.size() == n && cut->seconds > 1e-6f && cut->from_seconds > 1e-6f) {
        const float rate = 1.0f / cut->seconds, from_rate = 1.0f / cut->from_seconds;
        const auto turned = [](Quat to, Quat from) noexcept { return quat_to_rotvec(qmul(to, qconj(from))); };
        springs.resize(n);
        // the drawn legs of the old source: what a cut in flight raised is part of what fades from here on
        held.clear();
        for (std::size_t side = 0; side < 2; ++side) {
            Leg source, leg;
            if (!leg_of(feet, side, cut->from, source)) continue;
            if (held.empty()) {
                held = cut->from;
                for (std::size_t i = 0; i < n; ++i) {
                    held[i].t = add(held[i].t, springs[i].xt);
                    held[i].r = qnormalize(qmul(rotvec_to_quat(springs[i].xr), held[i].r));
                    held[i].s = add(held[i].s, springs[i].xs);
                }
            }
            if (active) keep_foot_up(*feet, side, source, stood[side], held);
            if (leg_of(feet, side, held, leg)) stood[side] = stands(*feet, side, leg);
        }
        for (std::size_t i = 0; i < n; ++i) {
            BoneSpring& s = springs[i];
            const Bone &from = cut->from[i], &a = cut->from_begin[i], &b = cut->from_end[i], &c = cut->to_begin[i], &d = cut->to_end[i];
            s.xt = add(s.xt, sub(from.t, pose[i].t));
            s.vt = add(s.vt, sub(mul(sub(b.t, a.t), from_rate), mul(sub(d.t, c.t), rate)));
            s.xr = turned(held.empty() ? qmul(rotvec_to_quat(s.xr), from.r) : held[i].r, pose[i].r);
            s.vr = add(s.vr, sub(mul(turned(b.r, a.r), from_rate), mul(turned(d.r, c.r), rate)));
            s.xs = add(s.xs, sub(from.s, pose[i].s));
            s.vs = add(s.vs, sub(mul(sub(b.s, a.s), from_rate), mul(sub(d.s, c.s), rate)));
        }
        active = true;
    }
    if (active) {
        Leg sources[2];
        const bool legs[2] = {leg_of(feet, 0, pose, sources[0]), leg_of(feet, 1, pose, sources[1])};
        for (std::size_t i = 0; i < n; ++i) {
            pose[i].t = add(pose[i].t, springs[i].xt);
            pose[i].r = qnormalize(qmul(rotvec_to_quat(springs[i].xr), pose[i].r));
            pose[i].s = add(pose[i].s, springs[i].xs);
        }
        for (std::size_t side = 0; side < 2; ++side) if (legs[side]) keep_foot_up(*feet, side, sources[side], stood[side], pose);
    }

    const float inv_dt = 1.0f / dt;
    for (std::size_t i = 0; i < n; ++i) {
        prev_vt[i] = mul(sub(pose[i].t, prev_pose[i].t), inv_dt);
        prev_vr[i] = mul(quat_to_rotvec(qmul(pose[i].r, qconj(prev_pose[i].r))), inv_dt);
        prev_vs[i] = mul(sub(pose[i].s, prev_pose[i].s), inv_dt);
    }
    prev_pose = pose;
}

}  // namespace jage::animation
