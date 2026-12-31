#include "jage/streaming/space.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <utility>

#include "jage/scene/transform.hpp"
#include "placement.hpp"

namespace jage::streaming {
namespace {

using detail::Affine;

struct Stands {
    Affine world;
    bool placed = false, on_earth = false;
};

// An entity's own transform, an instance's with its prefab's root and its overrides.
bool own_transform(PrefabSource* prefabs, const scene::Entity& e, Affine& out, bool& on_earth) {
    core::json::Value held;
    const auto read = [&](std::string_view type) -> const core::json::Value* {
        if (prefabs != nullptr && e.prefab != nullptr) return merged_component(*prefabs, e, type, held) ? &held : nullptr;
        const auto it = e.components.find(std::string(type));
        return it != e.components.end() ? &it->second : nullptr;
    };
    on_earth = read("WorldPosition") != nullptr;
    if (const core::json::Value* a = read("AffineTransform")) {
        double m[12] = {};
        if (scene::read_affine_json(*a, m)) { out = detail::affine_from_column_major(m); return true; }
    }
    if (const core::json::Value* t = read("Transform")) { out = detail::local_transform(*t); return true; }
    return false;
}

class Placer {
public:
    Placer(const scene::Document& doc, PrefabSource* prefabs) : doc_(doc), prefabs_(prefabs) {}
    const Stands& of(scene::LocalId id) {
        std::vector<scene::LocalId> chain;
        for (scene::LocalId at = id; at.valid() && !held_.contains(at); at = doc_.find(at)->parent) {
            if (doc_.find(at) == nullptr) break;
            chain.push_back(at);
        }
        for (std::size_t i = chain.size(); i-- > 0;) {
            const scene::Entity& e = *doc_.find(chain[i]);
            const auto above = e.parent.valid() ? held_.find(e.parent) : held_.end();
            Stands s = above != held_.end() ? above->second : Stands{};
            Affine own;
            bool on_earth = false;
            if (own_transform(prefabs_, e, own, on_earth)) { s.world = s.world * own; s.placed = true; }
            s.on_earth = s.on_earth || on_earth;
            held_.emplace(chain[i], s);
        }
        return held_[id];
    }

private:
    const scene::Document& doc_;
    PrefabSource* prefabs_;
    std::map<scene::LocalId, Stands> held_;
};

void add_extent(const scene::Document& doc, const scene::Entity& e, scene::LocalId id, const Affine& world, const MeshBox& mesh, std::vector<Extent>& out) {
    Extent x;
    x.id = id;
    x.name = e.name;
    for (int a = 0; a < 3; ++a) x.at[a] = world.m[a * 4 + 3];
    if (!std::isfinite(x.at[0]) || !std::isfinite(x.at[1]) || !std::isfinite(x.at[2])) return;
    double lo[3] = {}, hi[3] = {};
    if (mesh && mesh(doc, e, lo, hi)) {
        x.mesh = true;
        for (int a = 0; a < 3 && x.mesh; ++a) {
            x.min[a] = x.max[a] = world.m[a * 4 + 3];
            for (int c = 0; c < 3; ++c) {
                const double p = world.m[a * 4 + c] * lo[c], q = world.m[a * 4 + c] * hi[c];
                x.min[a] += std::min(p, q);
                x.max[a] += std::max(p, q);
            }
            x.mesh = std::isfinite(x.min[a]) && std::isfinite(x.max[a]);
        }
    }
    out.push_back(std::move(x));
}

std::string metres(double v) { char b[48]; std::snprintf(b, sizeof b, "%.2f", v); return b; }

}  // namespace

void extents(const scene::Document& doc, std::span<const scene::LocalId> of, PrefabSource& prefabs, const scene::PrefabLoader& load, const MeshBox& mesh, std::vector<Extent>& out) {
    std::vector<scene::LocalId> ids;
    if (of.empty()) ids = doc.all();
    std::set<scene::LocalId> taken;
    for (const scene::LocalId root : of) if (doc.find(root) != nullptr) for (const scene::LocalId id : doc.subtree(root)) if (taken.insert(id).second) ids.push_back(id);
    Placer placer(doc, &prefabs);
    for (const scene::LocalId id : ids) {
        const scene::Entity& e = *doc.find(id);
        const Stands s = placer.of(id);
        if (s.on_earth) continue;
        if (e.prefab != nullptr && mesh && load) {
            scene::Document inner;
            std::vector<scene::Issue> issues;
            (void)scene::expand_entity(doc, id, load, inner, issues);
            const Affine above = e.parent.valid() ? placer.of(e.parent).world : Affine{};
            const bool stands = e.parent.valid() && placer.of(e.parent).placed;
            Placer inside(inner, nullptr);
            for (const scene::LocalId part : inner.all()) {
                const Stands& at = inside.of(part);
                if ((at.placed || stands) && !at.on_earth) add_extent(inner, *inner.find(part), id, above * at.world, mesh, out);
            }
            continue;
        }
        if (s.placed) add_extent(doc, e, id, s.world, mesh, out);
    }
}

void SpaceReach::add(const double lo[3], const double hi[3], std::string_view object) {
    for (int a = 0; a < 3; ++a) {
        if (!any || lo[a] < min[a]) { min[a] = lo[a]; low[a] = object; }
        if (!any || hi[a] > max[a]) { max[a] = hi[a]; high[a] = object; }
    }
    any = true;
}

SpaceReach reach_of(std::span<const Extent> objects) {
    SpaceReach r;
    for (const Extent& x : objects) r.add(x.at, x.at, x.name);
    return r;
}

std::string outside_text(const SpaceReach& r, const double min[3], const double max[3]) {
    if (!r.any) return {};
    constexpr const char* kAxis[3] = {"x", "y", "z"};
    std::string parts;
    for (int a = 0; a < 3; ++a) {
        const std::string axis = kAxis[a];
        if (r.min[a] < min[a]) parts += (parts.empty() ? "" : ", ") + ("\"" + r.low[a] + "\" at " + axis + " " + metres(r.min[a]) + ", " + metres(min[a] - r.min[a]) + " m before its box begins at " + metres(min[a]));
        if (r.max[a] > max[a]) parts += (parts.empty() ? "" : ", ") + ("\"" + r.high[a] + "\" at " + axis + " " + metres(r.max[a]) + ", " + metres(r.max[a] - max[a]) + " m past its box's end at " + metres(max[a]));
    }
    if (parts.empty()) return {};
    return "objects of this chunk stand outside its box, where the chunk is not loaded for a camera or a player: " + parts;
}

SpaceFit space_fit(std::span<const Extent> objects, const double min[3], const double max[3]) {
    SpaceFit fit;
    double most[3];
    for (int a = 0; a < 3; ++a) most[a] = std::max(2 * (max[a] - min[a]), max[a] - min[a] + kSpaceStep);
    const auto fits = [&](const double lo[3], const double hi[3]) {
        for (int a = 0; a < 3; ++a) if (!(std::max(max[a], hi[a]) - std::min(min[a], lo[a]) <= most[a])) return false;
        return true;
    };
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const Extent& x = objects[i];
        if (x.mesh && fits(x.min, x.max)) { fit.held.add(x.min, x.max, x.name); continue; }
        if (!fits(x.at, x.at)) { fit.away.push_back(i); continue; }
        if (x.mesh) fit.hulls.push_back(i);
        fit.held.add(x.at, x.at, x.name);
    }
    return fit;
}

}  // namespace jage::streaming
