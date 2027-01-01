// Placed meshes: the tree over them, and what a ray meets in them.
// source: own, manual 62 "Holes and glass"
#include "jage/trace/scene.hpp"

#include <algorithm>
#include <limits>
#include <unordered_set>
#include <utility>

#include "triangle_walk.hpp"

namespace jage::trace {
namespace {
constexpr Light kNothing{0, 0, 0}, kAll{1, 1, 1};

struct Pane { double t; std::uint32_t item, triangle; Light through; };
bool before(double t, std::uint32_t item, std::uint32_t triangle, double t2, std::uint32_t item2, std::uint32_t triangle2) noexcept {
    return t != t2 ? t < t2 : item != item2 ? item < item2 : triangle < triangle2;
}
// The product of the panes before `reach`, nearest first whatever order the tree found them in.
Light product(std::vector<Pane>& panes, double reach) {
    std::sort(panes.begin(), panes.end(), [](const Pane& a, const Pane& b) { return before(a.t, a.item, a.triangle, b.t, b.item, b.triangle); });
    Light out = kAll;
    for (const Pane& p : panes) if (p.t < reach) for (std::size_t c = 0; c < 3; ++c) out[c] *= p.through[c];
    return out;
}
}  // namespace

std::uint32_t Scene::add(std::shared_ptr<const TriangleTree> tree, const Placed& place, bool asks) {
    items_.push_back({std::move(tree), place, asks});
    return static_cast<std::uint32_t>(items_.size() - 1);
}

void Scene::build(Surface surface) {
    surface_ = std::move(surface);
    placed_.clear();
    std::vector<Box> boxes;
    for (std::uint32_t i = 0; i < items_.size(); ++i) {
        const Item& item = items_[i];
        if (item.tree == nullptr || item.tree->count() == 0 || !item.place.ok) continue;
        const Box& b = item.tree->bounds();
        std::array<double, 3> lo, hi;
        lo.fill(std::numeric_limits<double>::infinity());
        hi.fill(-std::numeric_limits<double>::infinity());
        for (int k = 0; k < 8; ++k) {
            const Vec3 p = item.place.out({static_cast<double>((k & 1) != 0 ? b.hi[0] : b.lo[0]), static_cast<double>((k & 2) != 0 ? b.hi[1] : b.lo[1]), static_cast<double>((k & 4) != 0 ? b.hi[2] : b.lo[2])});
            const std::array<double, 3> q{p.x, p.y, p.z};
            for (std::size_t c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], q[c]); hi[c] = std::max(hi[c], q[c]); }
        }
        Box box{};
        bool whole = true;
        for (std::size_t c = 0; c < 3; ++c) {
            whole = whole && lo[c] > -1e37 && hi[c] < 1e37;
            if (!whole) break;
            box.lo[c] = static_cast<float>(lo[c]);
            box.hi[c] = static_cast<float>(hi[c]);
        }
        if (!whole) continue;
        boxes.push_back(box);
        placed_.push_back(i);
    }
    tree_.build(boxes, 1);
}

std::uint64_t Scene::triangles() const noexcept {
    std::uint64_t n = 0;
    for (const std::uint32_t i : placed_) n += items_[i].tree->count();
    return n;
}

std::size_t Scene::bytes() const noexcept {
    std::unordered_set<const TriangleTree*> seen;
    std::size_t n = tree_.bytes() + items_.capacity() * sizeof(Item) + placed_.capacity() * sizeof(std::uint32_t);
    for (const Item& item : items_) if (item.tree != nullptr && seen.insert(item.tree.get()).second) n += item.tree->bytes();
    return n;
}

// Calls `take(met, item number, item, corners, through)`; a hole never reaches it.
template <typename Take>
void Scene::each_hit(Vec3 o, Vec3 d, const double& best, const Take& take) const {
    detail::walk(tree_, o, d, best, [&](std::uint32_t first, std::uint32_t count) {
        bool stop = false;
        for (std::uint32_t k = first; k < first + count && !stop; ++k) {
            const std::uint32_t at = placed_[tree_.order()[k]];
            const Item& item = items_[at];
            item.tree->each_hit(item.place.into(o - item.place.at), item.place.into(d), best, [&](const Met& m, const Corners& t) {
                const Light through = item.asks && surface_ ? surface_({at, m.triangle, m.u, m.v, m.front}) : kNothing;
                if (through[0] >= 1 && through[1] >= 1 && through[2] >= 1) return false;
                return stop = take(m, at, item, t, through);
            });
        }
        return stop;
    });
}

namespace {
template <typename Item>
Hit hit_of(const Met& m, std::uint32_t at, const Item& item, const Corners& t, const Light& through) {
    return {m.t, item.place.normal(cross(wide(t[1]) - wide(t[0]), wide(t[2]) - wide(t[0]))), {at, m.triangle, m.u, m.v, m.front}, through};
}
}  // namespace

bool Scene::nearest(Vec3 o, Vec3 d, double reach, Hit& hit) const {
    double best = reach;
    bool any = false;
    each_hit(o, d, best, [&](const Met& m, std::uint32_t at, const Item& item, const Corners& t, const Light& through) {
        if (!(m.t < best || (any && before(m.t, at, m.triangle, best, hit.at.item, hit.at.triangle)))) return false;
        hit = hit_of(m, at, item, t, through);
        best = m.t;
        any = true;
        return false;
    });
    return any;
}

bool Scene::nearest_solid(Vec3 o, Vec3 d, double reach, Hit& hit, Light& passed) const {
    double best = reach;
    bool any = false;
    std::vector<Pane> panes;
    each_hit(o, d, best, [&](const Met& m, std::uint32_t at, const Item& item, const Corners& t, const Light& through) {
        if (through != kNothing) { panes.push_back({m.t, at, m.triangle, through}); return false; }
        if (!(m.t < best || (any && before(m.t, at, m.triangle, best, hit.at.item, hit.at.triangle)))) return false;
        hit = hit_of(m, at, item, t, through);
        best = m.t;
        any = true;
        return false;
    });
    passed = product(panes, best);
    return any;
}

Light Scene::passes(Vec3 o, Vec3 d, double reach) const {
    bool stopped = false;
    std::vector<Pane> panes;
    each_hit(o, d, reach, [&](const Met& m, std::uint32_t at, const Item&, const Corners&, const Light& through) {
        if (!(m.t < reach)) return false;
        if (through != kNothing) { panes.push_back({m.t, at, m.triangle, through}); return false; }
        return stopped = true;
    });
    return stopped ? kNothing : product(panes, reach);
}

}  // namespace jage::trace
