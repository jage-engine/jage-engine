// CSG in world snapshots (manual 34, "Snapshots"): the bodies' logs, runs and events and the combines that had a result.
#include "jage/csg/snapshot.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "runtime.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

namespace jage::csg {

void write_collider(ecs::SectionWriter& out, const ColliderShapes& c) {
    out.put(c.mode);
    out.array(c.vertices);
    out.array(c.indices);
    out.count(c.hulls.size());
    for (const std::vector<Vec3>& h : c.hulls) out.array(h);
}

bool read_collider(ecs::SectionReader& in, ColliderShapes& c) {
    std::uint32_t hulls = 0;
    if (!in.choice(c.mode, CsgColliderMode::Convex) || !in.array(c.vertices) || !in.array(c.indices) || !in.count(hulls, sizeof(std::uint32_t))) return false;
    if (std::any_of(c.indices.begin(), c.indices.end(), [&](std::uint32_t i) { return i >= c.vertices.size(); })) return false;
    const auto finite_points = [](const std::vector<Vec3>& points) { return std::all_of(points.begin(), points.end(), [](const Vec3& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }); };
    if (!finite_points(c.vertices)) return false;
    c.hulls.resize(hulls);
    for (std::vector<Vec3>& h : c.hulls) if (!in.array(h) || !finite_points(h)) return false;
    c.version = detail::content_of(c);
    return true;
}

namespace detail {
namespace {

bool reads(std::uint32_t version) { return version >= 1 && version <= kSnapshotSectionVersion; }

constexpr std::size_t kOperationBytes = 1 + 1 + 12 + 4 + 8 + 48;

void put_shape(ecs::SectionWriter& o, const CsgShape& s) { o.put(s.kind); o.put(s.size); o.put(s.segments); o.put(s.mesh.id); }
bool get_shape(ecs::SectionReader& in, CsgShape& s) { return in.choice(s.kind, CsgShapeKind::Mesh) && in.get(s.size) && in.get(s.segments) && in.get(s.mesh.id) && finite(s); }

void put_operation(ecs::SectionWriter& o, const CsgOperation& p) {
    o.put(p.op);
    put_shape(o, p.shape);
    o.put(p.pose.x); o.put(p.pose.y); o.put(p.pose.z); o.put(p.pose.origin);
}
bool get_operation(ecs::SectionReader& in, CsgOperation& p) {
    return in.choice(p.op, CsgOp::Intersect) && get_shape(in, p.shape) && in.get(p.pose.x) && in.get(p.pose.y) && in.get(p.pose.z) && in.get(p.pose.origin) && finite(p.pose);
}

struct Parsed {
    std::vector<BodyRecord> bodies;
    std::vector<BodyEvent> events;
    std::vector<CombineRecord> combines;
};

bool parse_body(ecs::SectionReader& in, std::uint32_t version, BodyRecord& r) {
    std::uint32_t n = 0;
    if (!in.get(r.entity) || !in.flag(r.has_source) || !in.flag(r.emptied) || !get_shape(in, r.source)) return false;
    if (version >= 2 && !in.choice(r.source_layout, CsgUvLayout::Legacy)) return false;
    if (!in.choice(r.mode, CsgColliderMode::Keep) || !in.get(r.smoothing_angle) || !std::isfinite(r.smoothing_angle)) return false;
    if (!in.count(n, kOperationBytes)) return false;
    r.log.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!get_operation(in, r.log[i])) return false;
        r.log[i].body = schema::EntityRef{r.entity};
        r.log[i].sequence = i + 1;
    }
    if (!in.count(n, 4 + 1 + 1 + 4 + 8 + 4 + 128)) return false;
    r.runs.resize(n);
    std::uint64_t applied = 0;
    for (Run& run : r.runs) {
        if (!in.get(run.operations) || !in.choice(run.cut.projection, Projection::Triplanar) || !in.choice(run.cut.space, Space::World) || !in.get(run.cut.scale) || !in.get(run.cut.offset) ||
            !in.get(run.cut.material) || (version >= 2 && !in.choice(run.cut.layout, CsgUvLayout::Legacy)) || !in.get(run.to_world.m))
            return false;
        if (run.operations == 0 || !std::isfinite(run.cut.scale) || !std::isfinite(run.cut.offset.x) || !std::isfinite(run.cut.offset.y)) return false;
        if (!std::all_of(std::begin(run.to_world.m), std::end(run.to_world.m), [](double v) { return std::isfinite(v); })) return false;
        applied += run.operations;
    }
    if (applied > r.log.size() || (!r.has_source && applied != 0)) return false;
    r.applied = static_cast<std::uint32_t>(applied);
    if (!in.count(n, 4 + kOperationBytes)) return false;
    r.held.resize(n);
    std::uint32_t last = static_cast<std::uint32_t>(r.log.size());
    for (CsgOperation& h : r.held) {
        if (!in.get(h.sequence) || h.sequence <= last || !get_operation(in, h)) return false;
        h.body = schema::EntityRef{r.entity};
        last = h.sequence;
    }
    bool kept = false;
    if (!in.flag(kept) || (r.has_source && kept != (r.mode == CsgColliderMode::Keep))) return false;
    if (!kept) return true;
    auto c = std::make_shared<ColliderShapes>();
    if (!read_collider(in, *c)) return false;
    r.kept = std::move(c);
    return true;
}

bool parse(std::span<const std::uint8_t> section, std::uint32_t version, Parsed& p) {
    ecs::SectionReader in(section);
    std::uint32_t n = 0;
    const auto by_entity = [](const auto& a, const auto& b) { return a.entity >= b.entity; };
    if (!in.count(n, 8)) return false;
    p.bodies.resize(n);
    for (BodyRecord& r : p.bodies) if (!parse_body(in, version, r)) return false;
    if (std::adjacent_find(p.bodies.begin(), p.bodies.end(), by_entity) != p.bodies.end()) return false;
    if (!in.count(n, 1 + 8 + 4 + 1 + 4 + 4 + 4)) return false;
    p.events.resize(n);
    for (BodyEvent& e : p.events) {
        std::uint64_t body = 0;
        if (!in.choice(e.kind, BodyEvent::Kind::Split) || !in.get(body) || !in.get(e.sequence) || !in.choice(e.op, CsgOp::Intersect) || !in.get(e.volume) || !in.get(e.removed) || !in.get(e.parts)) return false;
        e.body = ecs::Entity::from_id(body);
    }
    if (!in.count(n, 8 + 8 + 1 + 1)) return false;
    p.combines.resize(n);
    for (CombineRecord& r : p.combines) {
        bool carried = false;
        if (!in.get(r.entity) || !in.get(r.built) || !in.flag(r.failed) || !in.flag(carried)) return false;
        if (!carried) continue;
        auto c = std::make_shared<ColliderShapes>();
        if (!read_collider(in, *c)) return false;
        r.carried = std::move(c);
    }
    if (std::adjacent_find(p.combines.begin(), p.combines.end(), by_entity) != p.combines.end()) return false;
    return in.done();
}

bool capture(const ecs::World& cw, std::vector<std::uint8_t>& out, std::string&) {
    auto& world = const_cast<ecs::World&>(cw);
    const std::vector<BodyEvent> events = pending_events(world);
    if (!has_components(world) && events.empty()) return true;
    JAGE_PROFILE_ZONE("csg.snapshot.capture", "csg");
    ecs::SectionWriter o{out};
    const std::vector<BodyRecord> bodies = body_records(world);
    o.count(bodies.size());
    for (const BodyRecord& r : bodies) {
        o.put(r.entity);
        o.put(static_cast<std::uint8_t>(r.has_source));
        o.put(static_cast<std::uint8_t>(r.emptied));
        put_shape(o, r.source);
        o.put(r.source_layout);
        o.put(r.mode);
        o.put(r.smoothing_angle);
        o.count(r.log.size());
        for (const CsgOperation& p : r.log) put_operation(o, p);
        o.count(r.runs.size());
        for (const Run& run : r.runs) { o.put(run.operations); o.put(run.cut.projection); o.put(run.cut.space); o.put(run.cut.scale); o.put(run.cut.offset); o.put(run.cut.material); o.put(run.cut.layout); o.put(run.to_world.m); }
        o.count(r.held.size());
        for (const CsgOperation& p : r.held) { o.put(p.sequence); put_operation(o, p); }
        o.put(static_cast<std::uint8_t>(r.kept != nullptr));
        if (r.kept != nullptr) write_collider(o, *r.kept);
    }
    o.count(events.size());
    for (const BodyEvent& e : events) { o.put(e.kind); o.put(e.body.id()); o.put(e.sequence); o.put(e.op); o.put(e.volume); o.put(e.removed); o.put(e.parts); }
    const std::vector<CombineRecord> combines = combine_records(world);
    o.count(combines.size());
    for (const CombineRecord& r : combines) {
        o.put(r.entity);
        o.put(r.built);
        o.put(static_cast<std::uint8_t>(r.failed));
        o.put(static_cast<std::uint8_t>(r.carried != nullptr));
        if (r.carried != nullptr) write_collider(o, *r.carried);
    }
    return true;
}

bool check(std::span<const std::uint8_t> section, std::uint32_t version, std::string& error) {
    Parsed p;
    if (section.empty() || !reads(version) || parse(section, version, p)) return true;
    error = "snapshot: the CSG section is truncated or inconsistent";
    return false;
}

void restore(ecs::World& world, std::span<const std::uint8_t> section, std::uint32_t version) {
    JAGE_PROFILE_ZONE("csg.snapshot.restore", "csg");
    if (section.empty() && has_components(world)) return;  // from before the section: the results stay as they are
    Parsed p;
    if (!section.empty() && (!reads(version) || !parse(section, version, p))) {
        core::emit(core::Severity::Warning, "csg", "the snapshot's CSG section is of version " + std::to_string(version) + ", this build reads " + std::to_string(kSnapshotSectionVersion) + ": the carved bodies stay as they are");
        return;
    }
    restore_bodies(world, std::move(p.bodies), std::move(p.events));
    restore_combines(world, p.combines);
}

}  // namespace

void register_snapshot() { ecs::register_snapshot_section(ecs::SnapshotSectionHooks{kSnapshotSection, kSnapshotSectionVersion, &capture, &check, &restore}); }

}  // namespace detail
}  // namespace jage::csg
