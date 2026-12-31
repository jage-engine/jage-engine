#include "object_brush_work.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/terrain/live_quads.hpp"

#include "object_brush_set.hpp"

namespace jage::editor::brush {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::Transform;
using schema::Vec3;

constexpr std::uint64_t kExact = (std::uint64_t{1} << 53) - 1;  // what every reader of JSON keeps
constexpr double wide(float v) noexcept { return static_cast<double>(v); }

Box cut(const Box& a, const Box& b) noexcept { return {std::max(a.x0, b.x0), std::max(a.z0, b.z0), std::min(a.x1, b.x1), std::min(a.z1, b.z1)}; }
bool some(const Box& b) noexcept { return b.x0 <= b.x1 && b.z0 <= b.z1; }

template <typename T> Value to_value(std::string_view type, const T& v) {
    const schema::Type* t = schema::find_type(type);
    return t != nullptr ? schema::to_json(*t, &v, scene::scene_ref_codec()) : Value(Object{});
}
std::string hex(std::uint64_t v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}
Dab dab_of(std::span<const float> p) noexcept {
    Dab d;
    d.x = wide(p[0]); d.y = wide(p[1]); d.z = wide(p[2]);
    d.nx = p[3]; d.ny = p[4]; d.nz = p[5];
    d.radius = p[6]; d.lift = p[7]; d.joined = p[8] != 0;
    return d;
}
std::array<float, kPointFloats> floats_of(const Dab& d) noexcept {
    return {static_cast<float>(d.x), static_cast<float>(d.y), static_cast<float>(d.z), d.nx, d.ny, d.nz, d.radius, d.lift, d.joined ? 1.0f : 0.0f};
}
schema::Quat times(const schema::Quat& a, const schema::Quat& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
// A place that stays free: of its kind as far as `radius`, of the others as if one of the kind stood there.
Standing kept_free(double x, double z, Kind kind, float radius) {
    Standing free;
    free.x = x; free.z = z;
    free.y = std::numeric_limits<float>::quiet_NaN();  // at any height
    free.whose = Whose::KeptFree;
    free.kind = kind;
    free.spacing = radius * 2;
    free.room = std::min(entry_of({}, kind).room, radius);
    return free;
}
scene::PaintedStroke stroke_of(const Op& op, float density) {
    scene::PaintedStroke s;
    s.mode = static_cast<std::uint32_t>(op.mode);
    s.density = op.mode != Mode::Erase ? op.density / density : op.density;
    s.soft = op.soft;
    if (!op.only.empty()) s.only = schema::intern(op.only);
    s.terrain = op.terrain;
    s.objects = op.objects;
    s.layers = op.layers;
    return s;
}
bool same_op(const scene::PaintedStroke& a, const scene::PaintedStroke& b) noexcept {
    return a.mode == b.mode && a.density == b.density && a.soft == b.soft && a.only == b.only && a.terrain == b.terrain && a.objects == b.objects && a.layers == b.layers;
}
// The dabs of a stroke that meet a region, each joined to the one before only where that one is there too.
std::vector<Dab> met(std::span<const Dab> dabs, const Region& region) {
    std::vector<bool> meets(dabs.size() + 1, false);
    for (std::size_t i = 0; i < dabs.size(); ++i) if (region.meets(around(i > 0 ? &dabs[i - 1] : nullptr, dabs[i]))) { meets[i] = true; if (i > 0 && dabs[i].joined) meets[i - 1] = true; }
    std::vector<Dab> out;
    for (std::size_t i = 0; i < dabs.size(); ++i) if (meets[i]) { out.push_back(dabs[i]); out.back().joined = dabs[i].joined && i > 0 && meets[i - 1]; }
    return out;
}
// Whether the last stroke of an object went there already.
bool repeats(const Painted& p, const scene::PaintedStroke& stroke, std::span<const Dab> dabs) {
    if (p.strokes.empty() || !same_op(p.strokes.back(), stroke)) return false;
    const std::size_t n = std::min<std::size_t>(p.strokes.back().points, p.points.size() / kPointFloats);
    const std::span<const float> points = std::span<const float>(p.points).last(n * kPointFloats);
    return std::all_of(dabs.begin(), dabs.end(), [&](const Dab& d) {
        for (std::size_t i = 0; i < n; ++i) {
            const Dab o = dab_of(points.subspan(i * kPointFloats, kPointFloats));
            if (o.radius == d.radius && std::hypot(o.x - d.x, o.z - d.z) < wide(d.radius) * 0.1 && std::fabs(o.y - d.y) < 1) return true;
        }
        return false;
    });
}
constexpr std::uint32_t kNobody = ~0u, kBeside = ~0u - 1;  // owners in a crowd that are no field
}  // namespace

bool Region::contains(double x, double z) const noexcept {
    const auto in = [&](const Box& b) { return x >= b.x0 && x < b.x1 && z >= b.z0 && z < b.z1; };
    return !limited || (outside && !in(grid)) || std::any_of(cells.begin(), cells.end(), in);
}
bool Region::meets(const Box& b) const noexcept {
    return !limited || (outside && (b.x0 < grid.x0 || b.z0 < grid.z0 || b.x1 >= grid.x1 || b.z1 >= grid.z1)) ||
           std::any_of(cells.begin(), cells.end(), [&](const Box& c) { return b.x1 >= c.x0 && b.x0 < c.x1 && b.z1 >= c.z0 && b.z0 < c.z1; });
}

void Region::clamp(double& x, double& z) const noexcept {
    if (contains(x, z)) return;
    double nearest = std::numeric_limits<double>::infinity(), to_x = x, to_z = z;
    for (const Box& c : cells) {
        const double cx = std::clamp(x, c.x0, c.x1 - 0.01), cz = std::clamp(z, c.z0, c.z1 - 0.01), d = std::hypot(cx - x, cz - z);
        if (d < nearest) { nearest = d; to_x = cx; to_z = cz; }
    }
    x = to_x;
    z = to_z;
}

std::size_t Painted::size() const noexcept { return points.size() / kPointFloats + kept_free.size(); }

bool read_group(const Value& component, Group& out) {
    const schema::Type* t = schema::find_type("PaintedObjects");
    if (t == nullptr || component.type() != core::json::Type::Object) return false;
    scene::PaintedObjects o;
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*t, component, &o, issues, scene::scene_ref_codec());
    if (o.set.empty()) return false;
    out.set = o.set;
    out.seed = o.seed;
    out.density = o.density > 0 ? o.density : 1;
    out.origin = o.origin;
    auto p = std::make_shared<Painted>();
    p->strokes.assign(o.strokes.begin(), o.strokes.end());
    p->points.assign(o.points.begin(), o.points.end());
    p->kept_free.assign(o.kept_free.begin(), o.kept_free.end());
    out.painted = std::move(p);
    return true;
}
Value group_json(const Group& g) {
    scene::PaintedObjects o;
    o.set = g.set;
    o.seed = g.seed;
    o.density = g.density;
    o.origin = g.origin;
    if (g.painted != nullptr) {
        for (const scene::PaintedStroke& s : g.painted->strokes) o.strokes.push_back(s);
        o.points.reserve(g.painted->points.size());
        for (const float v : g.painted->points) o.points.push_back(v);
        for (const scene::PaintedSpot& s : g.painted->kept_free) o.kept_free.push_back(s);
    }
    return to_value("PaintedObjects", o);
}

std::vector<std::uint32_t> of_set(std::span<const Group> groups, schema::StringId set) {
    std::vector<std::uint32_t> out;
    for (std::uint32_t i = 0; i < groups.size(); ++i) if (groups[i].set == set && !groups[i].moved) out.push_back(i);
    std::sort(out.begin(), out.end(), [&](std::uint32_t a, std::uint32_t b) { return groups[a].id < groups[b].id; });
    return out;
}
std::vector<Step> steps_of(std::span<const Group> groups, std::span<const std::uint32_t> own) {
    std::vector<Step> out;
    for (const std::uint32_t at : own) {
        const Group& g = groups[at];
        if (g.painted == nullptr) continue;
        std::span<const float> left(g.painted->points);
        for (const scene::PaintedStroke& s : g.painted->strokes) {
            const std::span<const float> points = left.first(std::min<std::size_t>(s.points, left.size() / kPointFloats) * kPointFloats);
            left = left.subspan(points.size());
            if (points.empty()) continue;
            Step step;
            step.op.mode = static_cast<Mode>(std::min<std::uint32_t>(s.mode, 3));
            step.op.density = s.density;
            step.op.soft = s.soft;
            step.op.only = std::string(schema::intern_text(s.only));
            step.op.terrain = s.terrain;
            step.op.objects = s.objects;
            step.op.layers = s.layers;
            step.group = at;
            step.seed = g.seed;
            step.times = g.density;
            if (!s.goes_on || out.empty() || !(out.back().op == step.op)) out.push_back(std::move(step));
            for (std::size_t i = 0; i < points.size(); i += kPointFloats) out.back().dabs.push_back(dab_of(points.subspan(i, kPointFloats)));
        }
    }
    return out;
}

std::uint64_t prefab_hash(std::string_view path) noexcept { return core::xxh64(path.data(), path.size(), 0x70616E74); }
std::uint64_t made_hash(const Transform& t, std::uint64_t prefab) noexcept {
    float f[10] = {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w, t.scale.x, t.scale.y, t.scale.z};
    for (float& v : f) if (v == 0) v = 0;  // one zero, whatever its sign
    return std::max<std::uint64_t>(core::xxh64(f, sizeof f, prefab) & kExact, 1);
}
Transform placed(const Stand& s, const Transform& root, const Vec3& origin) noexcept {
    Transform t;
    t.position = {static_cast<float>(s.x - wide(origin.x)), static_cast<float>(s.y - wide(origin.y)), static_cast<float>(s.z - wide(origin.z))};
    schema::Quat q = times({s.qx, s.qy, s.qz, s.qw}, root.rotation);
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    t.rotation = l > 1e-6f ? schema::Quat{q.x / l, q.y / l, q.z / l, q.w / l} : schema::Quat{};
    t.scale = {root.scale.x * s.scale, root.scale.y * s.scale, root.scale.z * s.scale};
    return t;
}

std::vector<Dab> carrying(const Mind::Field& f, std::span<const Step> steps) {
    Crowd all;
    if (f.things != nullptr) for (const Thing& t : *f.things) {
        if (t.whose != Whose::Painted || t.fixed || !f.region.contains(t.x, t.z) || std::none_of(f.own.begin(), f.own.end(), [&](std::uint32_t g) { return f.groups[g].id == t.group; })) continue;
        Standing s;
        s.x = t.x; s.z = t.z; s.y = t.y;
        (void)all.add(s);
    }
    std::vector<Dab> out;
    std::vector<std::uint32_t> close_by;
    std::vector<bool> asked(all.size(), false);
    for (const Step& s : steps) {
        if (s.op.mode != Mode::Paint) continue;
        const std::span<const Dab> dabs(s.dabs);
        std::vector<bool> carries(dabs.size(), false);
        for (std::size_t i = 0; i < dabs.size(); ++i) {
            const std::size_t from = i > 0 && dabs[i].joined ? i - 1 : i;
            const bool first = f.region.contains(dabs[from].x, dabs[from].z), last = f.region.contains(dabs[i].x, dabs[i].z);
            const std::span<const Dab> run = dabs.subspan(from, i - from + 1);
            close_by.clear();
            all.in_box(around(run), close_by);
            for (const std::uint32_t at : close_by) {
                if ((first || last) && (!first || carries[from]) && (!last || carries[i])) break;
                const Standing& t = all[at];
                if (covers(run, t.x, t.z, 0, &t.y) <= 0) continue;
                if (!first && !last) {  // both ends lie beside the region: one thing speaks for them
                    if (!asked[at]) {
                        Dab under = dabs[i];
                        under.x = t.x; under.y = static_cast<double>(t.y); under.z = t.z;
                        under.joined = false;
                        out.push_back(under);
                        asked[at] = true;
                    }
                    break;
                }
                // the nearer end of the way gave it its height
                const bool to_last = last && (!first || std::hypot(t.x - dabs[i].x, t.z - dabs[i].z) <= std::hypot(t.x - dabs[from].x, t.z - dabs[from].z));
                carries[to_last ? i : from] = true;
            }
        }
        for (std::size_t i = 0; i < dabs.size(); ++i) if (carries[i]) out.push_back(dabs[i]);
    }
    return out;
}

Mind::Mind() = default;
Mind::~Mind() = default;

float Mind::room_of(Kind kind) const noexcept {
    float most = 0.1f;
    for (const Entry& e : set->entries) if (e.kind == kind) most = std::max(most, e.room);
    return std::min(most, 10.0f);
}
Pattern& Mind::pattern(std::uint32_t from, Kind kind, float spacing) {
    const std::uint64_t key = mix(mix(from, static_cast<std::uint64_t>(kind)), core::xxh64(&spacing, sizeof spacing));
    return patterns_.try_emplace(key, from, kind, spacing).first->second;
}

std::uint32_t Mind::spot(std::uint32_t field, std::uint32_t step, const Place& at, const Level& level, std::size_t dab) {
    const auto n = static_cast<std::uint32_t>(spots_.size());
    spots_.push_back({at, {}});
    about_.push_back({field, step, -1, level, dab, 0, true});
    fresh_.push_back(n);
    return n;
}

void Mind::ask_fresh() {
    for (const std::uint32_t n : std::exchange(fresh_, {})) {
        Spot& about = about_[n];
        const Place& at = spots_[n].at;
        about.fresh = false;
        if (about.level.share == std::numeric_limits<double>::infinity()) continue;  // the brush left it again
        about.same = -1;
        // the same place of an earlier stroke stands on the same ground
        if (const auto [it, first] = first_.try_emplace(place_key(at.key, at.seed), n); !first && it->second != n) {
            const Level& o = about_[it->second].level;
            if (std::fabs(o.y - about.level.y) <= about.level.slack * 0.5f && std::fabs(o.from - about.level.from) <= 1) about.same = it->second;
        }
        if (about.same < 0) asks.push_back({n, about.field, static_cast<float>(at.x), static_cast<float>(at.z), about.level.from, about.level.y, about.level.slack, room_of(at.kind), ++about.turn});
    }
}

// The tip of a stroke moved: what had its level from there takes it from the dabs before, until the new ones are looked at.
void Mind::forget_from(const Look& l) {
    std::size_t& looked = looked_[{l.field, l.step}];
    const bool moved = l.dab < looked;
    looked = l.dab + 1;
    if (!moved) return;
    const std::span<const Dab> before = std::span<const Dab>(steps[l.step].dabs).first(l.dab);
    for (std::uint32_t n = 0; n < about_.size(); ++n) {
        Spot& s = about_[n];
        if (s.field != l.field || s.step != l.step || s.dab < l.dab) continue;
        s.level = level_at(before, spots_[n].at.x, spots_[n].at.z, &s.dab);
        if (!std::exchange(s.fresh, true)) fresh_.push_back(n);
    }
}

void Mind::look(const Look& l) {
    if (l.field >= fields.size() || l.step >= steps.size() || l.dab >= steps[l.step].dabs.size()) return;
    const Field& f = fields[l.field];
    const Step& s = steps[l.step];
    if (!f.paints || s.op.mode != Mode::Paint) return;
    forget_from(l);
    const std::array<Dab, 2> run = {s.dabs[l.dab > 0 ? l.dab - 1 : 0], s.dabs[l.dab]};
    const bool joined = l.dab > 0 && run[1].joined;
    const std::span<const Dab> part = joined ? std::span<const Dab>(run) : std::span<const Dab>(run).last(1);
    const Box box = around(part);
    if (!f.region.meets(box)) return;
    const double most = wide(s.op.density) * wide(s.times);
    const std::uint32_t from = again ? s.seed : f.seed;
    std::vector<Place> found;
    for (std::size_t k = 0; k < kKinds; ++k) {
        const Kind kind = static_cast<Kind>(k);
        const bool wanted = std::any_of(set->entries.begin(), set->entries.end(), [&](const Entry& e) { return e.kind == kind && e.share > 0 && (s.op.only.empty() || e.name == s.op.only); });
        if (!wanted) continue;
        Pattern& p = pattern(from, kind, spacing_of(*set, kind));
        found.clear();
        if (!f.region.limited || f.region.outside) p.in_box(box.x0, box.z0, box.x1, box.z1, most, found);
        else for (const Box& cell : f.region.cells) if (const Box b = cut(box, cell); some(b)) p.in_box(b.x0, b.z0, b.x1, b.z1, most, found);
        for (const Place& at : found) {
            if (at.rank >= most * wide(covers(part, at.x, at.z, s.op.soft)) || !f.region.contains(at.x, at.z)) continue;
            const Level level = level_of(joined ? &run[0] : nullptr, run[1], at.x, at.z);
            const auto [it, first] = known_.try_emplace(mix(place_key(at.key, at.seed), l.step + 1), 0);
            if (first) { it->second = spot(l.field, l.step, at, level, l.dab); continue; }
            // a place takes its level from the dab nearest to it, whichever came first
            Spot& known = about_[it->second];
            if (level.share >= known.level.share) continue;
            const bool moves = !known.level.same(level);
            known.level = level;
            known.dab = l.dab;
            if (moves && !std::exchange(known.fresh, true)) fresh_.push_back(it->second);
        }
    }
}

Standing Mind::standing(std::uint32_t field, const Thing& t) const {
    Standing s;
    s.x = t.x; s.z = t.z; s.y = t.y;
    s.kind = t.kind;
    s.whose = t.whose;
    s.fixed = t.fixed;
    s.seed = t.seed;
    s.place = t.place;
    s.pattern = t.spacing;
    s.of_set = t.whose == Whose::Loose || t.set == set_id;
    if (s.of_set) s.entry = set->find(schema::intern_text(t.entry));
    const Entry rules = s.entry >= 0 ? set->entries[static_cast<std::size_t>(s.entry)] : entry_of({}, t.kind);
    s.spacing = rules.spacing;
    s.room = rules.room;
    s.owner = field;
    return s;
}

void Mind::crowd_again() {
    crowd_.clear();
    owners_.clear();
    replaced_.clear();
    beyond = 0;
    for (std::uint32_t i = 0; i < fields.size(); ++i) {
        const Field& f = fields[i];
        if (f.things != nullptr) for (std::uint32_t k = 0; k < f.things->size(); ++k) {
            const Thing& t = (*f.things)[k];
            if (t.whose == Whose::Painted && !t.fixed && std::find(f.replayed.begin(), f.replayed.end(), t.group) != f.replayed.end()) {
                if (f.region.contains(t.x, t.z)) continue;
                // the strokes are painted again within the region alone, so what stands past it would not come back
                if (i == 0 && std::any_of(f.own.begin(), f.own.end(), [&](std::uint32_t g) { return f.groups[g].id == t.group; })) ++beyond;
            }
            Standing s = standing(i, t);
            if (again && s.whose == Whose::Painted) s.whose = Whose::Changed;  // what is not painted again gives way to nothing
            (void)crowd_.add(s);
            owners_.emplace_back(i, k);
            // where a moved one stood stays as free as it is now
            if (!again || t.whose != Whose::Changed || i != 0) continue;
            double x = 0, z = 0;
            if (const float spacing = t.spacing > 0 ? t.spacing : spacing_of(*set, t.kind); spacing > 0 && pattern(t.seed, t.kind, spacing).at(t.place, x, z) && std::hypot(x - t.x, z - t.z) > 0.1) {
                (void)crowd_.add(kept_free(x, z, t.kind, spacing * 0.5f));
                owners_.emplace_back(kNobody, 0);
            }
        }
    }
    if (!again) return;
    // of the parts beside this one: painted, so a lower kind gives way to a higher one over the border too
    for (std::uint32_t k = 0; k < beside.size(); ++k) { (void)crowd_.add(beside[k]); owners_.emplace_back(kBeside, k); }
    for (const std::uint32_t g : fields.front().own) {
        const Group& own = fields.front().groups[g];
        if (own.painted != nullptr) for (const scene::PaintedSpot& at : own.painted->kept_free) {
            (void)crowd_.add(kept_free(wide(at.x), wide(at.z), static_cast<Kind>(at.kind & 3), at.radius));
            owners_.emplace_back(kNobody, 0);
        }
    }
}

void Mind::solve_stroke() {
    const Step& s = steps.front();
    Outcome o;
    resolve(*set, layers, s.op, s.dabs, spots_, crowd_, loose, o);
    refused = o.refused;
    for (const Outcome::New& n : o.made) {
        const Candidate& c = spots_[n.candidate];
        made.push_back({about_[n.candidate].field, n.entry, c.at, stand(set->entries[static_cast<std::size_t>(n.entry)], c.at, c.ground)});
    }
    for (const std::uint32_t at : o.gone) if (owners_[at].first < fields.size()) gone.push_back(owners_[at]);
    for (const auto& [at, entry] : o.changed) {
        const Standing& was = crowd_[at];
        if (owners_[at].first >= fields.size()) continue;
        const auto known = replaced_.find(at);
        if (known == replaced_.end()) {
            Place place;
            place.key = was.place; place.x = was.x; place.z = was.z; place.kind = was.kind; place.seed = was.seed; place.spacing = was.pattern;
            replaced_.emplace(at, spot(owners_[at].first, 0, place, {was.y, 2, was.y + 2, 0}, 0));
            continue;
        }
        const Candidate& c = spots_[known->second];
        Refusal why = Refusal::None;
        const int takes = c.ground.asked ? choose(*set, layers, s.op, c.at, c.ground, why) : -1;
        if (why != Refusal::None) ++refused[static_cast<std::size_t>(why)];
        if (takes < 0 || takes == was.entry) continue;
        gone.push_back(owners_[at]);
        made.push_back({owners_[at].first, takes, c.at, stand(set->entries[static_cast<std::size_t>(takes)], c.at, c.ground)});
    }
}

void Mind::solve_again() {
    Crowd crowd = crowd_;
    struct Now { std::uint32_t spot = 0; int entry = 0; std::uint32_t group = 0; bool stands = true; };
    std::vector<Now> now;
    std::unordered_map<std::uint32_t, std::size_t> of_crowd;
    std::vector<std::vector<std::uint32_t>> of_step(steps.size());
    for (std::uint32_t i = 0; i < about_.size(); ++i) of_step[about_[i].step].push_back(i);
    const auto standing_of = [&](const Candidate& c, int entry) {
        const Entry& e = set->entries[static_cast<std::size_t>(entry)];
        Standing s;
        s.x = c.at.x; s.z = c.at.z; s.y = c.ground.y;
        s.kind = e.kind; s.of_set = true; s.entry = entry; s.seed = c.at.seed; s.place = c.at.key; s.spacing = e.spacing; s.room = e.room; s.pattern = c.at.spacing;
        return s;
    };
    for (std::size_t k = 0; k < steps.size(); ++k) {
        std::vector<Candidate> places;
        for (const std::uint32_t i : of_step[k]) places.push_back(spots_[i]);
        Op op = steps[k].op;
        if (op.mode != Mode::Erase) op.density *= steps[k].times;
        Outcome o;
        resolve(*set, layers, op, steps[k].dabs, places, crowd, false, o);
        for (std::size_t r = 0; r < kRefusals; ++r) refused[r] += o.refused[r];
        for (const Outcome::New& n : o.made) {
            of_crowd.emplace(crowd.add(standing_of(places[n.candidate], n.entry)), now.size());
            now.push_back({of_step[k][n.candidate], n.entry, steps[k].group, true});
        }
        for (const std::uint32_t at : o.gone) {
            if (const auto it = of_crowd.find(at); it != of_crowd.end()) { now[it->second].stands = false; crowd.remove(at); }
            else if (op.mode == Mode::Paint && at < owners_.size() && owners_[at].first == kBeside) {
                const Standing& s = beside[owners_[at].second];
                yields.emplace_back(s.owner, place_key(s.place, s.seed));
                crowd.remove(at);
            }
        }
        for (const auto& [at, entry] : o.changed) {
            const auto it = of_crowd.find(at);
            if (it == of_crowd.end()) continue;
            Refusal why = Refusal::None;
            const Candidate& c = spots_[now[it->second].spot];
            if (const int takes = choose(*set, layers, op, c.at, c.ground, why); takes >= 0) { now[it->second].entry = takes; crowd.at(at).entry = takes; }
        }
    }
    // what stands as it would be made again stays
    const Field& own = fields.front();
    std::unordered_map<std::uint64_t, std::uint32_t> before;
    std::map<scene::LocalId, Vec3> origins;
    for (const std::uint32_t g : own.own) origins.emplace(own.groups[g].id, own.groups[g].origin);
    if (own.things != nullptr) for (std::uint32_t k = 0; k < own.things->size(); ++k) {
        const Thing& t = (*own.things)[k];
        if (t.whose != Whose::Painted || t.fixed || !origins.contains(t.group) || !own.region.contains(t.x, t.z)) continue;
        if (!before.emplace(place_key(t.place, t.seed), k).second) gone.emplace_back(0u, k);
    }
    for (const Now& n : now) {
        const Candidate& c = spots_[n.spot];
        if (!n.stands || yielded.contains(place_key(c.at.key, c.at.seed))) continue;
        const Entry& e = set->entries[static_cast<std::size_t>(n.entry)];
        stands.push_back(standing_of(c, n.entry));
        New next{0, n.entry, c.at, stand(e, c.at, c.ground), n.group};
        if (const auto it = before.find(place_key(c.at.key, c.at.seed)); it != before.end() && static_cast<std::size_t>(n.entry) < roots.size()) {
            const Thing& t = (*own.things)[it->second];
            if (t.now == made_hash(placed(next.stand, roots[static_cast<std::size_t>(n.entry)], origins[t.group]), prefab_hash(e.prefab))) { before.erase(it); continue; }
        }
        made.push_back(next);
    }
    for (const auto& [place, thing] : before) gone.emplace_back(0u, thing);
    std::sort(gone.begin(), gone.end());
}

Value Mind::object_json(const New& n, const Group& g, Thing& thing) const {
    const Entry& e = set->entries[static_cast<std::size_t>(n.entry)];
    const Transform t = placed(n.stand, static_cast<std::size_t>(n.entry) < roots.size() ? roots[static_cast<std::size_t>(n.entry)] : Transform{}, g.origin);
    scene::PaintedBy by;
    by.entry = schema::intern(e.name);
    by.place = n.at.key;
    by.seed = n.at.seed;
    by.spacing = n.at.spacing;
    thing.prefab = prefab_hash(e.prefab);
    by.made = made_hash(t, thing.prefab);
    thing.stable = std::max<std::uint64_t>(mix(mix(stables, n.at.key), mix(n.at.seed, static_cast<std::uint64_t>(n.entry))), scene::kFirstStableRef);
    thing.group = g.id;
    thing.place = by.place;
    thing.now = by.made;
    thing.x = n.stand.x; thing.z = n.stand.z; thing.y = static_cast<float>(n.stand.y);
    thing.kind = e.kind;
    thing.set = set_id;
    thing.entry = by.entry;
    thing.seed = n.at.seed;
    thing.spacing = n.at.spacing;
    Object prefab{{"path", Value(e.prefab)}, {"overrides", Value(Object{})}};
    Object components{{"PaintedBy", to_value("PaintedBy", by)}, {"Transform", to_value("Transform", t)}};
    return Value(Object{{"id", Value(std::string())}, {"stable", Value(hex(thing.stable))}, {"name", Value(e.name)}, {"prefab", Value(std::move(prefab))},
                        {"components", Value(std::move(components))}, {"children", Value(Array{})}});
}

void Mind::write() {
    std::vector<std::vector<const New*>> added(fields.size());
    std::vector<std::vector<const Thing*>> lost(fields.size());
    for (const New& n : made) added[n.field].push_back(&n);
    for (const auto& [field, k] : gone) lost[field].push_back(&(*fields[field].things)[k]);
    for (std::uint32_t i = 0; i < fields.size(); ++i) write_field(i, added[i], lost[i]);
}

// The edits of one scene: what each of the objects that hold painted ones loses, takes in and keeps of the stroke.
void Mind::write_field(std::uint32_t i, const std::vector<const New*>& added, const std::vector<const Thing*>& lost) {
    const Field& f = fields[i];
    struct After {
        Group g;
        std::uint32_t number = 1;
        bool fresh = false, changed = false, removed = false;
        std::shared_ptr<Painted> painted;
        std::vector<const Thing*> lost;
        std::vector<const New*> added;
        std::vector<Dab> dabs;  // of the stroke, with the one before
        Painted& keeps() {
            if (painted == nullptr) { painted = g.painted != nullptr ? std::make_shared<Painted>(*g.painted) : std::make_shared<Painted>(); g.painted = painted; changed = true; }
            return *painted;
        }
    };
    std::vector<After> after(f.groups.size());
    for (std::size_t k = 0; k < after.size(); ++k) after[k].g = f.groups[k];
    std::vector<scene::LocalId> alone;  // painted objects that somebody took out of their group, and loose ones
    for (const Thing* t : lost) {
        const auto of = std::find_if(after.begin(), after.end(), [&](const After& a) { return a.g.id == t->group; });
        if (of != after.end()) of->lost.push_back(t); else alone.push_back(t->id);
    }
    // the objects of a set keep its strokes together; one that was moved keeps its own
    struct Record { schema::StringId set; std::vector<std::uint32_t> own; bool at_work = false; };
    std::vector<Record> records{{set_id, f.own, true}};
    for (std::uint32_t k = 0; k < f.groups.size(); ++k) {
        const Group& g = f.groups[k];
        if (g.moved) records.push_back({g.set, {k}});
        else if (std::none_of(records.begin(), records.end(), [&](const Record& r) { return r.set == g.set && (r.at_work || !f.groups[r.own.front()].moved); })) records.push_back({g.set, of_set(f.groups, g.set)});
    }
    if (again) {
        if (i != 0) return;
        for (const New* n : added) after[n->group].added.push_back(n);
        for (const std::uint32_t k : f.own) {
            Group& g = after[k].g;
            const std::uint32_t to = seed.value_or(g.seed);
            const float dense = density.value_or(g.density);
            after[k].changed = g.seed != to || g.density != dense;
            g.seed = to;
            g.density = dense;
        }
    }
    const Op& op = steps.front().op;
    const std::vector<Dab> dabs = again ? std::vector<Dab>{} : met(steps.front().dabs, f.region);
    for (Record& r : records) {
        const bool loses = std::any_of(r.own.begin(), r.own.end(), [&](std::uint32_t k) { return !after[k].lost.empty(); });
        // a group whose undergrowth only gave way was not painted on
        if (!again && ((r.at_work && !added.empty()) || (loses && op.mode != Mode::Paint))) {
            const std::size_t first = r.own.empty() ? 0 : r.own.size() - 1;
            const Group* const newest = r.own.empty() ? nullptr : &after[r.own.back()].g;
            const std::uint32_t from_seed = newest == nullptr ? f.seed : newest->seed;
            const bool known = newest != nullptr && newest->painted != nullptr && repeats(*newest->painted, stroke_of(op, newest->density), dabs);
            for (std::size_t at = 0; at < dabs.size() && !known;) {
                const std::size_t left = dabs.size() - at;
                const Painted* const last = r.own.empty() ? nullptr : after[r.own.back()].g.painted.get();
                if (r.own.empty() || (last != nullptr ? last->size() : 0) + std::min(left, kMostHeld) > kMostHeld) {
                    r.own.push_back(static_cast<std::uint32_t>(after.size()));
                    After& a = after.emplace_back();
                    a.g.set = r.set;
                    a.g.seed = from_seed;
                    a.number = static_cast<std::uint32_t>(r.own.size());
                    a.fresh = true;
                }
                After& a = after[r.own.back()];
                Painted& p = a.keeps();
                const std::size_t n = std::min(left, kMostHeld);
                scene::PaintedStroke stroke = stroke_of(op, a.g.density);
                if (at != 0 || p.strokes.empty() || !same_op(p.strokes.back(), stroke)) { stroke.goes_on = at != 0; p.strokes.push_back(stroke); }
                p.strokes.back().points += static_cast<std::uint32_t>(n);
                for (std::size_t k = at; k < at + n; ++k) for (const float v : floats_of(dabs[k])) p.points.push_back(v);
                a.dabs.assign(dabs.begin() + static_cast<std::ptrdiff_t>(at - std::min<std::size_t>(at, 1)), dabs.begin() + static_cast<std::ptrdiff_t>(at + n));
                at += n;
            }
            if (r.at_work && !r.own.empty()) {
                for (const New* n : added) {
                    After* to = &after[r.own.back()];
                    for (std::size_t k = first; k + 1 < r.own.size(); ++k) if (After& a = after[r.own[k]]; covers(a.dabs, n->at.x, n->at.z, 0) > 0) { to = &a; break; }
                    to->added.push_back(n);
                }
                // painted on purpose where something was taken away by hand
                const auto taken = [&](const scene::PaintedSpot& s) {
                    return std::any_of(added.begin(), added.end(), [&](const New* n) { return static_cast<std::uint32_t>(n->at.kind) == s.kind && std::hypot(n->at.x - wide(s.x), n->at.z - wide(s.z)) < std::max(wide(s.radius), 0.25); });
                };
                for (const std::uint32_t k : r.own) if (const Painted* p = after[k].g.painted.get(); p != nullptr && std::any_of(p->kept_free.begin(), p->kept_free.end(), taken)) std::erase_if(after[k].keeps().kept_free, taken);
            }
        }
        bool none = loses && !again;
        for (const std::uint32_t k : r.own) {
            After& a = after[k];
            a.g.children = a.g.children - std::min<std::uint32_t>(a.g.children, static_cast<std::uint32_t>(a.lost.size())) + static_cast<std::uint32_t>(a.added.size());
            none = none && a.g.children == 0;
        }
        // an emptied one holds strokes the others need, so a set's objects go together, with the last thing in them
        if (none) for (const std::uint32_t k : r.own) after[k].removed = true;
    }
    for (After& a : after) {
        if ((a.removed && a.fresh) || !(a.removed || a.changed || !a.lost.empty() || !a.added.empty())) continue;
        Edit e;
        e.field = i;
        e.number = a.number;
        e.removed = a.removed;
        for (const Thing* t : a.lost) e.gone.push_back(t->id);
        if (a.fresh) {
            const Dab& d = a.dabs.back();
            double x = a.added.empty() ? d.x : a.added.front()->stand.x, z = a.added.empty() ? d.z : a.added.front()->stand.z;
            const double y = a.added.empty() ? d.y : a.added.front()->stand.y;
            if (f.region.contains(std::floor(x), std::floor(z))) { x = std::floor(x); z = std::floor(z); }
            f.region.clamp(x, z);
            a.g.origin = {static_cast<float>(x), static_cast<float>(std::floor(y)), static_cast<float>(z)};
        }
        e.changed = a.changed && !a.removed;
        if (e.changed) e.component = group_json(a.g);
        e.objects.reserve(a.added.size());
        for (const New* n : a.added) { Thing t; e.objects.push_back(object_json(*n, a.g, t)); e.things.push_back(std::move(t)); }
        e.group = std::move(a.g);
        edits.push_back(std::move(e));
    }
    if (!alone.empty()) { Edit e; e.field = i; e.gone = std::move(alone); edits.push_back(std::move(e)); }
}

void Mind::round() {
    JAGE_PROFILE_ZONE("editor.paint.round", "editor");
    const schema::ReadScope reads("editor");
    asks.clear();
    for (const Look& l : std::exchange(looks, {})) look(l);
    ask_fresh();
    for (Answer& a : std::exchange(answers, {})) {
        if (a.spot >= spots_.size() || a.turn != about_[a.spot].turn) continue;
        Ground& g = spots_[a.spot].ground;
        g = a.ground;
        g.asked = true;
        if (terrain == nullptr || g.layer != -2) continue;  // -2: on the terrain
        g.layer = -1;
        if (quads_ == nullptr) quads_ = std::make_unique<terrain::LiveQuads>(terrain->directory, terrain->terrain, terrain->grid, terrain->root);
        const Place& at = spots_[a.spot].at;
        const double across = static_cast<double>(terrain->terrain.samples - 1) / terrain->grid.cell;
        const double x = std::floor((at.x - terrain->grid.origin_x) * across), z = std::floor((at.z - terrain->grid.origin_z) * across);
        const double wide_x = static_cast<double>(terrain->grid.count_x) * (terrain->terrain.samples - 1), wide_z = static_cast<double>(terrain->grid.count_z) * (terrain->terrain.samples - 1);
        std::uint8_t layer = 0;
        std::string error;
        if (!(x >= 0 && z >= 0 && x < wide_x && z < wide_z)) continue;
        if (quads_->layer(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z), layer, error)) g.layer = layer;
        else { g.refused = Refusal::Loading; unread = true; }
    }
    for (std::size_t i = 0; i < spots_.size(); ++i) if (about_[i].same >= 0) spots_[i].ground = spots_[static_cast<std::size_t>(about_[i].same)].ground;
    if (std::exchange(fields_changed, false)) crowd_again();
    made.clear();
    gone.clear();
    stands.clear();
    yields.clear();
    edits.clear();
    refused = {};
    // nobody knows the layers of a terrain that cannot be read: what is painted there is not judged by them
    if (!steps.empty() && !fields.empty()) { if (!again) solve_stroke(); else if (!unread) solve_again(); }
    ask_fresh();
    preview.assign(set->entries.size(), {});
    for (const New& n : made) {
        const Transform t = placed(n.stand, static_cast<std::size_t>(n.entry) < roots.size() ? roots[static_cast<std::size_t>(n.entry)] : Transform{}, {});
        preview[static_cast<std::size_t>(n.entry)].push_back(scene::Mat4::trs(t.position, t.rotation, t.scale));
    }
    if (final && !(again && unread)) write();
}

}  // namespace jage::editor::brush
