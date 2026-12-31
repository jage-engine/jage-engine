#include "object_brush_points.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"

namespace jage::editor::brush {
namespace {
constexpr std::array<std::string_view, kKinds> kKindNames = {"tree", "rock", "bush", "undergrowth"};
constexpr double kCrowdCell = 4;
constexpr float kStorey = 3;  // things further apart in height do not stand in each other's way

float smooth(float t) noexcept { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }

// Where on the way from one dab to the next a place is nearest, 0 to 1.
double along(const Dab* from, const Dab& to, double x, double z) noexcept {
    if (from == nullptr || !to.joined) return 1;
    const double dx = to.x - from->x, dz = to.z - from->z, length = dx * dx + dz * dz;
    return length > 1e-12 ? std::clamp(((x - from->x) * dx + (z - from->z) * dz) / length, 0.0, 1.0) : 1;
}
struct Near { double distance = 0, radius = 0, y = 0, lift = 0; };
Near near(const Dab* from, const Dab& to, double x, double z) noexcept {
    const double t = along(from, to, x, z);
    const Dab& a = from != nullptr && to.joined ? *from : to;
    const auto mixed = [t](double p, double q) { return p + (q - p) * t; };
    Near n;
    const double cx = mixed(a.x, to.x), cz = mixed(a.z, to.z);
    n.distance = std::hypot(x - cx, z - cz);
    n.radius = mixed(static_cast<double>(a.radius), static_cast<double>(to.radius));
    n.lift = mixed(static_cast<double>(a.lift), static_cast<double>(to.lift));
    const double nx = mixed(static_cast<double>(a.nx), static_cast<double>(to.nx)), nz = mixed(static_cast<double>(a.nz), static_cast<double>(to.nz));
    const double ny = std::max(0.25, mixed(static_cast<double>(a.ny), static_cast<double>(to.ny)));
    n.y = mixed(a.y, to.y) - (nx * (x - cx) + nz * (z - cz)) / ny;
    return n;
}
}  // namespace

double slack_of(double radius) noexcept { return 2.5 + 0.75 * radius; }

std::string_view kind_name(Kind kind) noexcept { return kKindNames[static_cast<std::size_t>(kind) % kKinds]; }
bool parse_kind(std::string_view text, Kind& out) noexcept {
    for (std::size_t i = 0; i < kKinds; ++i) if (kKindNames[i] == text) { out = static_cast<Kind>(i); return true; }
    return false;
}
std::string_view mode_name(Mode mode) noexcept {
    constexpr std::array<std::string_view, 4> names = {"paint", "erase", "thin", "replace"};
    return names[static_cast<std::size_t>(mode) % names.size()];
}
std::string_view refusal_text(Refusal why) noexcept {
    switch (why) {
        case Refusal::NoGround: return "no ground";
        case Refusal::Covered: return "below or above something";
        case Refusal::Surface: return "a surface the brush leaves out";
        case Refusal::Slope: return "slope";
        case Refusal::Height: return "height";
        case Refusal::Layer: return "ground layer";
        case Refusal::Water: return "distance to water";
        case Refusal::Blocked: return "too close to something";
        case Refusal::Crowded: return "spacing";
        case Refusal::Loading: return "ground that is still loading";
        case Refusal::None: case Refusal::Count: break;
    }
    return {};
}
int PaintSet::find(std::string_view entry) const noexcept {
    for (std::size_t i = 0; i < entries.size(); ++i) if (entries[i].name == entry) return static_cast<int>(i);
    return -1;
}

float spacing_of(const PaintSet& set, Kind kind) noexcept {
    float least = 0;
    for (const Entry& e : set.entries) if (e.kind == kind) least = least > 0 ? std::min(least, e.spacing) : e.spacing;
    return least;
}

float covers(std::span<const Dab> dabs, double x, double z, float soft, const float* y, std::span<const Box> boxes) noexcept {
    float most = 0;
    for (std::size_t i = 0; i < dabs.size() && most < 1; ++i) {
        if (i < boxes.size() && (x < boxes[i].x0 || x > boxes[i].x1 || z < boxes[i].z0 || z > boxes[i].z1)) continue;
        const Near n = near(i > 0 ? &dabs[i - 1] : nullptr, dabs[i], x, z);
        if (n.distance >= n.radius || (y != nullptr && std::fabs(static_cast<double>(*y) - n.y) > slack_of(n.radius))) continue;
        const float edge = static_cast<float>(1 - n.distance / n.radius);
        most = std::max(most, soft > 0 ? smooth(edge / soft) : 1.0f);
    }
    return most;
}
Box around(const Dab* from, const Dab& to) noexcept {
    const auto of = [](const Dab& d) { const double r = static_cast<double>(d.radius); return Box{d.x - r, d.z - r, d.x + r, d.z + r}; };
    Box b = of(to);
    if (from == nullptr || !to.joined) return b;
    const Box a = of(*from);
    return {std::min(a.x0, b.x0), std::min(a.z0, b.z0), std::max(a.x1, b.x1), std::max(a.z1, b.z1)};
}
Box around(std::span<const Dab> dabs) noexcept {
    Box all{1, 1, 0, 0};
    for (std::size_t i = 0; i < dabs.size(); ++i) {
        const Box b = around(i > 0 ? &dabs[i - 1] : nullptr, dabs[i]);
        all = i == 0 ? b : Box{std::min(all.x0, b.x0), std::min(all.z0, b.z0), std::max(all.x1, b.x1), std::max(all.z1, b.z1)};
    }
    return all;
}
Level level_of(const Dab* from, const Dab& to, double x, double z) noexcept {
    const Near n = near(from, to, x, z);
    return {static_cast<float>(n.y), static_cast<float>(slack_of(n.radius)), static_cast<float>(n.y + std::max(0.5, n.lift)), n.distance / std::max(n.radius, 1e-3)};
}
Level level_at(std::span<const Dab> dabs, double x, double z, std::size_t* nearest) noexcept {
    Level out;
    for (std::size_t i = 0; i < dabs.size(); ++i) {
        const Level l = level_of(i > 0 ? &dabs[i - 1] : nullptr, dabs[i], x, z);
        if (l.share >= out.share) continue;
        out = l;
        if (nearest != nullptr) *nearest = i;
    }
    return out;
}

std::int64_t Crowd::cell(double v) noexcept { return core::saturate_cast<std::int64_t>(std::floor(std::clamp(v, -1e8, 1e8) / kCrowdCell)); }
std::uint64_t Crowd::key(std::int64_t i, std::int64_t j) noexcept { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(i)) << 32 | static_cast<std::uint32_t>(j); }
std::uint32_t Crowd::add(const Standing& s) {
    const auto at = static_cast<std::uint32_t>(all_.size());
    all_.push_back(s);
    gone_.push_back(false);
    cells_[key(cell(s.x), cell(s.z))].push_back(at);
    float& widest = spacing_[static_cast<std::size_t>(s.kind) % kKinds];
    widest = std::max(widest, s.spacing);
    room_ = std::max(room_, s.room);
    return at;
}
void Crowd::remove(std::uint32_t at) {
    if (at >= all_.size() || gone_[at]) return;
    gone_[at] = true;
    if (const auto it = cells_.find(key(cell(all_[at].x), cell(all_[at].z))); it != cells_.end()) std::erase(it->second, at);
}
void Crowd::clear() { *this = Crowd{}; }
void Crowd::in_box(const Box& box, std::vector<std::uint32_t>& out) const {
    const auto take = [&](const std::vector<std::uint32_t>& cell_of) {
        for (const std::uint32_t at : cell_of) if (const Standing& s = all_[at]; s.x >= box.x0 && s.x <= box.x1 && s.z >= box.z0 && s.z <= box.z1) out.push_back(at);
    };
    if (!(box.x0 <= box.x1 && box.z0 <= box.z1)) return;
    const std::int64_t i0 = cell(box.x0), i1 = cell(box.x1), j0 = cell(box.z0), j1 = cell(box.z1);
    if (static_cast<double>(i1 - i0 + 1) * static_cast<double>(j1 - j0 + 1) > static_cast<double>(cells_.size())) {
        for (const auto& [at, held] : cells_) take(held);
        std::sort(out.begin(), out.end());
        return;
    }
    for (std::int64_t i = i0; i <= i1; ++i)
        for (std::int64_t j = j0; j <= j1; ++j) if (const auto it = cells_.find(key(i, j)); it != cells_.end()) take(it->second);
}
std::int64_t Crowd::blocked(double x, double z, float y, Kind kind, float spacing, float room, const std::vector<bool>* without) const {
    const double reach = static_cast<double>(std::max((spacing + spacing_[static_cast<std::size_t>(kind) % kKinds]) * 0.5f, room + room_));
    double nearest = std::numeric_limits<double>::infinity();
    std::int64_t found = -1;
    for (std::int64_t i = cell(x - reach); i <= cell(x + reach); ++i) {
        for (std::int64_t j = cell(z - reach); j <= cell(z + reach); ++j) {
            const auto it = cells_.find(key(i, j));
            if (it == cells_.end()) continue;
            for (const std::uint32_t at : it->second) {
                const Standing& s = all_[at];
                if (without != nullptr && at < without->size() && (*without)[at]) continue;
                const bool same = s.whose != Whose::Other && s.kind == kind;
                const float apart = same && s.whose == Whose::KeptFree ? s.spacing * 0.5f : std::max(same ? (spacing + s.spacing) * 0.5f : 0.0f, room + s.room);
                const double dx = s.x - x, dz = s.z - z, d = dx * dx + dz * dz, a = static_cast<double>(apart) * 0.999;
                if (d >= a * a || d >= nearest || std::fabs(s.y - y) > std::max(kStorey, apart)) continue;
                nearest = d;
                found = at;
            }
        }
    }
    return found;
}

namespace {
Refusal refuses(const Entry& e, const std::vector<std::string>& layers, const Ground& g) {
    const float slope = std::acos(std::clamp(g.ny, -1.0f, 1.0f)) * 57.2957795f;
    if (slope < e.slope.low - 0.01f || slope > e.slope.high + 0.01f) return Refusal::Slope;
    if (g.y < e.height.low || g.y > e.height.high) return Refusal::Height;
    if (!e.layers.empty() && (g.layer < 0 || static_cast<std::size_t>(g.layer) >= layers.size() ||
                              std::find(e.layers.begin(), e.layers.end(), layers[static_cast<std::size_t>(g.layer)]) == e.layers.end())) return Refusal::Layer;
    if (g.wet && !e.in_water) return Refusal::Water;
    if (const float water = g.wet ? 0 : g.water; water < e.water.low || (e.water.high > 0 && water > e.water.high)) return Refusal::Water;
    if (g.over > std::max(0.35f, e.room * 0.6f)) return Refusal::Blocked;
    return Refusal::None;
}
}  // namespace

int choose(const PaintSet& set, const std::vector<std::string>& layers, const Op& op, const Place& at, const Ground& ground, Refusal& why) {
    why = ground.refused != Refusal::None ? ground.refused : (ground.mesh ? op.objects && (ground.layers & op.layers) != 0 : op.terrain) ? Refusal::None : Refusal::Surface;
    if (why != Refusal::None) return -1;
    double sum = 0;
    std::vector<std::pair<int, double>> may;
    for (std::size_t i = 0; i < set.entries.size(); ++i) {
        const Entry& e = set.entries[i];
        if (e.kind != at.kind || !(e.share > 0) || (!op.only.empty() && e.name != op.only)) continue;
        if (const Refusal r = refuses(e, layers, ground); r != Refusal::None) { if (may.empty()) why = r; continue; }
        const double share = op.only.empty() ? static_cast<double>(e.share) : 1;
        may.emplace_back(static_cast<int>(i), share);
        sum += share;
    }
    if (may.empty()) return -1;
    why = Refusal::None;
    double left = share_of(mix(mix(at.seed, at.key), op.mode == Mode::Replace ? 1000 : 2)) * std::max(1.0, sum);
    for (const auto& [entry, share] : may) { if (left < share) return entry; left -= share; }
    return -1;
}

void resolve(const PaintSet& set, const std::vector<std::string>& layers, const Op& op, std::span<const Dab> dabs, std::span<const Candidate> candidates,
             const Crowd& crowd, bool loose, Outcome& out) {
    out = {};
    if (dabs.empty()) return;
    std::vector<Box> boxes;
    if (dabs.size() > 8) for (std::size_t i = 0; i < dabs.size(); ++i) boxes.push_back(around(i > 0 ? &dabs[i - 1] : nullptr, dabs[i]));
    if (op.mode == Mode::Paint) {
        std::vector<std::uint32_t> order;
        order.reserve(candidates.size());
        for (std::uint32_t i = 0; i < candidates.size(); ++i)
            if (candidates[i].ground.asked && candidates[i].at.rank < static_cast<double>(op.density) * static_cast<double>(covers(dabs, candidates[i].at.x, candidates[i].at.z, op.soft, nullptr, boxes))) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
            const Place &p = candidates[a].at, &q = candidates[b].at;
            return p.kind != q.kind ? p.kind < q.kind : p.rank != q.rank ? p.rank < q.rank : p.key < q.key;
        });
        Crowd fresh;
        std::vector<bool> gave_way(crowd.size(), false);
        for (const std::uint32_t i : order) {
            const Candidate& c = candidates[i];
            Refusal why = Refusal::None;
            const int entry = choose(set, layers, op, c.at, c.ground, why);
            if (entry < 0) { if (why != Refusal::None) ++out.refused[static_cast<std::size_t>(why)]; continue; }
            const Entry& e = set.entries[static_cast<std::size_t>(entry)];
            if (fresh.blocked(c.at.x, c.at.z, c.ground.y, e.kind, e.spacing, e.room) >= 0) { ++out.refused[static_cast<std::size_t>(Refusal::Crowded)]; continue; }
            // painted plants below it give way: a wood goes over the ferns that were painted first
            std::vector<std::uint32_t> below;
            std::int64_t by = -1;
            while ((by = crowd.blocked(c.at.x, c.at.z, c.ground.y, e.kind, e.spacing, e.room, &gave_way)) >= 0) {
                const Standing& s = crowd[static_cast<std::size_t>(by)];
                if (s.whose != Whose::Painted || s.fixed || s.kind <= e.kind) break;
                below.push_back(static_cast<std::uint32_t>(by));
                gave_way[static_cast<std::size_t>(by)] = true;
            }
            if (by >= 0) {
                for (const std::uint32_t k : below) gave_way[k] = false;
                // a place that is taken already is no refusal
                if (const Standing& s = crowd[static_cast<std::size_t>(by)]; std::hypot(s.x - c.at.x, s.z - c.at.z) > static_cast<double>(e.spacing) * 0.25) ++out.refused[static_cast<std::size_t>(Refusal::Crowded)];
                continue;
            }
            out.gone.insert(out.gone.end(), below.begin(), below.end());
            Standing s;
            s.x = c.at.x; s.z = c.at.z; s.y = c.ground.y;
            s.kind = e.kind; s.spacing = e.spacing; s.room = e.room;
            (void)fresh.add(s);
            out.made.push_back({i, entry});
        }
        return;
    }
    std::vector<std::uint32_t> near_it;
    crowd.in_box(around(dabs), near_it);
    const int only = op.only.empty() ? -1 : set.find(op.only);
    if (!op.only.empty() && only < 0) return;
    for (const std::uint32_t at : near_it) {
        const Standing& s = crowd[at];
        if (s.fixed || s.whose == Whose::Other || s.whose == Whose::KeptFree || (s.whose == Whose::Loose && !loose)) continue;
        if (op.mode == Mode::Replace && only >= 0 && set.entries[static_cast<std::size_t>(only)].kind != s.kind) continue;
        const float c = covers(dabs, s.x, s.z, op.soft, &s.y, boxes);
        if (!(c > 0)) continue;
        const bool ours = only < 0 || (s.of_set && s.entry == only);
        if (op.mode == Mode::Erase) {
            // the soft edge takes those first that come last when it paints; what a hand made goes with the brush's inner half
            const double rank = s.whose == Whose::Painted ? Pattern::rank(s.seed, s.place) : 0.5;
            if (ours && 1 - static_cast<double>(c) <= rank) out.gone.push_back(at);
        } else if (op.mode == Mode::Thin) {
            if (ours && s.whose == Whose::Painted && Pattern::rank(s.seed, s.place) >= 1 + (static_cast<double>(op.density) - 1) * static_cast<double>(c)) out.gone.push_back(at);
        } else if (s.whose == Whose::Painted && s.of_set && share_of(mix(mix(s.seed, s.place), 3000)) < static_cast<double>(c)) {
            Place place;
            place.key = s.place; place.x = s.x; place.z = s.z; place.kind = s.kind; place.seed = s.seed;
            // the ground it stands on carried it before: the rules were asked then
            int entry = only;
            if (entry < 0) {
                double sum = 0;
                for (const Entry& e : set.entries) if (e.kind == s.kind) sum += static_cast<double>(e.share);
                double left = share_of(mix(mix(place.seed, place.key), 1000)) * sum;
                for (std::size_t i = 0; i < set.entries.size() && entry < 0; ++i)
                    if (set.entries[i].kind == s.kind && set.entries[i].share > 0) { if (left < static_cast<double>(set.entries[i].share)) entry = static_cast<int>(i); else left -= static_cast<double>(set.entries[i].share); }
            }
            if (entry >= 0 && entry != s.entry) out.changed.emplace_back(at, entry);
        }
    }
}

Stand stand(const Entry& e, const Place& at, const Ground& g) noexcept {
    const std::uint64_t base = mix(mix(at.seed, at.key), 4);
    const auto roll = [&](std::uint64_t n) { return static_cast<float>(share_of(mix(base, n))); };
    constexpr float kRad = 0.0174532925f;
    Stand s;
    s.scale = e.scale.low + (e.scale.high - e.scale.low) * roll(0);
    struct Q { float x, y, z, w; };
    const auto times = [](const Q& a, const Q& b) {
        return Q{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    };
    const auto about = [](float x, float y, float z, float angle) { const float h = std::sin(angle * 0.5f); return Q{x * h, y * h, z * h, std::cos(angle * 0.5f)}; };
    const float turn = (roll(1) * 2 - 1) * e.turn * kRad, lean = std::sqrt(roll(2)) * e.tilt * kRad, way = roll(3) * 6.28318531f;
    Q q = times(about(std::cos(way), 0, std::sin(way), lean), about(0, 1, 0, turn));
    const float flat = std::sqrt(g.nx * g.nx + g.nz * g.nz);
    if (e.follow > 0 && flat > 1e-5f) q = times(about(g.nz / flat, 0, -g.nx / flat, std::acos(std::clamp(g.ny, -1.0f, 1.0f)) * e.follow), q);
    s.qx = q.x; s.qy = q.y; s.qz = q.z; s.qw = q.w;
    s.x = at.x;
    s.y = static_cast<double>(g.y - e.sink * s.scale);
    s.z = at.z;
    return s;
}

}  // namespace jage::editor::brush
