#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/load_head.hpp"
#include "jage/core/json.hpp"
#include "jage/scene/transform.hpp"

namespace jage::renderer {

enum class LoadDetail : std::uint8_t { Coarse, Whole };
inline constexpr double kFineHeight = 1.0 / 8;

inline LoadDetail load_detail(bool coarse, bool fixed, bool capture, bool recording) noexcept {
    return coarse && !fixed && !capture && !recording ? LoadDetail::Coarse : LoadDetail::Whole;
}

struct LoadWaiter {
    std::function<bool()> ready;
    [[nodiscard]] bool is_ready() const { return !ready || ready(); }
};

struct LoadView {
    double x = 0, y = 0, z = 0, fov = 60, ortho = 0;
    bool known = false;
    [[nodiscard]] double height(double px, double py, double pz, double diameter) const {
        if (!known || !(diameter > 0)) return 1;
        if (ortho > 0) return diameter / (2 * ortho);
        const double distance = std::hypot(px - x, py - y, pz - z);
        const double scale = 2 * distance * std::tan(fov * 0.008726646259971648);
        return scale > 0 ? diameter / scale : 1;
    }
};

struct LoadPart {
    std::uint64_t mesh = 0, material = 0;
    std::string label;
    scene::Mat4 local{};
};

struct LoadGroup {
    double x = 0, y = 0, z = 0, diameter = 0;
    std::size_t count = 0;
    std::map<std::size_t, std::vector<LoadPart>> levels;
    [[nodiscard]] bool complete() const {
        if (count < 2 || levels.size() != count || levels.rbegin()->first != count - 1) return false;
        for (const auto& pair : levels) {
            if (pair.second.empty()) return false;
            for (const auto& part : pair.second) if (!part.mesh) return false;
        }
        return true;
    }
};

struct LoadSet {
    using Id = std::uint64_t;
    struct Demand { double height = 0; std::vector<Id> covers; bool required = false; };
    std::map<Id, Demand> demands;
    void include(const LoadGroup& group, const LoadView& view) {
        if (!group.complete()) return;
        const double height = view.height(group.x, group.y, group.z, group.diameter);
        const auto& coarse = group.levels.rbegin()->second;
        for (const auto& [level, parts] : group.levels) for (const auto& part : parts) {
            auto& demand = demands[part.mesh];
            demand.height = std::max(demand.height, height);
            demand.required |= level + 1 == group.count;
            if (!demand.required) for (const auto& cover : coarse)
                if (std::ranges::find(demand.covers, cover.mesh) == demand.covers.end()) demand.covers.push_back(cover.mesh);
            if (part.material) {
                auto& material = demands[part.material];
                material.height = std::max(material.height, height);
                material.required = true;
            }
        }
    }

    [[nodiscard]] bool needs_fine(Id id) const {
        const auto it = demands.find(id);
        return it == demands.end() || it->second.height >= kFineHeight;
    }

    void order(std::vector<Id>& ids) const {
        const auto priority = [&](Id id) {
            const auto it = demands.find(id);
            if (it == demands.end()) return std::pair{true, 0.0};
            const auto& d = it->second;
            return std::pair{d.required || d.height >= kFineHeight, d.height};
        };
        std::stable_sort(ids.begin(), ids.end(), [&](Id a, Id b) { return priority(a) > priority(b); });
    }

    template<class Finished, class HasHead>
    [[nodiscard]] bool ready(std::span<const Id> ids, LoadDetail detail, Finished finished, HasHead head) const {
        for (const auto id : ids) {
            if (finished(id)) continue;
            if (detail == LoadDetail::Whole) return false;
            const auto it = demands.find(id);
            if (it == demands.end() || it->second.height >= kFineHeight) return false;
            const auto& d = it->second;
            if (head(id, id)) continue;
            if (d.required || d.covers.empty()) return false;
            for (const auto cover : d.covers) if (!finished(cover) || !head(cover, id)) return false;
        }
        return true;
    }
};

struct MeshBounds {
    bool any = false;
    schema::Vec3 lo{}, hi{};

    void include(const assets::MeshPrimitive& prim, bool metadata) {
        if (prim.positions.empty() && !metadata) return;
        schema::Vec3 plo{prim.bounds_min.x, prim.bounds_min.y, prim.bounds_min.z};
        schema::Vec3 phi{prim.bounds_max.x, prim.bounds_max.y, prim.bounds_max.z};
        if (plo.x == 0 && plo.y == 0 && plo.z == 0 && phi.x == 0 && phi.y == 0 && phi.z == 0) {
            if (prim.positions.empty()) return;
            plo = phi = {prim.positions[0].x, prim.positions[0].y, prim.positions[0].z};
            for (const assets::Vec3& v : prim.positions) {
                plo.x = std::min(plo.x, v.x); plo.y = std::min(plo.y, v.y); plo.z = std::min(plo.z, v.z);
                phi.x = std::max(phi.x, v.x); phi.y = std::max(phi.y, v.y); phi.z = std::max(phi.z, v.z);
            }
        }
        if (!any) { lo = plo; hi = phi; any = true; }
        else {
            lo.x = std::min(lo.x, plo.x); lo.y = std::min(lo.y, plo.y); lo.z = std::min(lo.z, plo.z);
            hi.x = std::max(hi.x, phi.x); hi.y = std::max(hi.y, phi.y); hi.z = std::max(hi.z, phi.z);
        }
    }
    bool get(schema::Vec3& low, schema::Vec3& high) const {
        if (any) { low = lo; high = hi; }
        return any;
    }
};

inline bool head_bounds(std::span<const assets::MeshBlob> parts, schema::Vec3& lo, schema::Vec3& hi) noexcept {
    MeshBounds bounds;
    for (const auto& part : parts) if (!part.lods.empty())
        bounds.include(part.lods.front().mesh, part.lods.size() > 1);
    return bounds.get(lo, hi);
}

struct LoadGroups {
    using Value = core::json::Value;
    std::map<std::string, LoadGroup> groups;
    std::vector<LoadPart> independent;
    LoadView view;
    std::int64_t priority = 0;
    std::string eye;

    static std::string text(const Value& object, const char* field) {
        const auto* v = object.find(field);
        return v ? v->as_string() : std::string{};
    }
    void add(const std::string& id, const std::string& label, const Value* transform, const Value* camera,
             const Value* group, const Value* member, const Value* mesh) {
        const auto* position = transform ? transform->find("position") : nullptr;
        const auto coord = [&](std::size_t axis) {
            return position && position->as_array().size() == 3 ? position->as_array()[axis].as_double() : 0.;
        };
        const auto* rank = camera ? camera->find("priority") : nullptr;
        const auto order = rank ? rank->as_int() : 0;
        if (camera && !assets::AssetId::parse(text(*camera, "target_texture")).value &&
            (!view.known || order >= priority)) {
            priority = order;
            eye = id;
            view = {coord(0), coord(1), coord(2), 60, 0, true};
            if (const auto* fov = camera->find("fov")) view.fov = fov->as_double();
            if (const auto* mode = camera->find("orthographic"); mode && mode->as_bool())
                if (const auto* size = camera->find("ortho_size")) view.ortho = size->as_double();
        }
        if (group) {
            auto& row = groups[id];
            if (const auto* levels = group->find("levels")) row.count = levels->as_array().size();
            row.diameter = group->find("size") ? group->find("size")->as_double() : 1;
            row.x = coord(0); row.y = coord(1); row.z = coord(2);
        }
        if (!mesh) return;
        const auto key = assets::AssetId::parse(text(*mesh, "mesh")).value;
        const auto* level = member ? member->find("level") : nullptr;
        LoadPart part{key, assets::AssetId::parse(text(*mesh, "material")).value, label};
        if (transform) part.local = scene::components_local_matrix({{"Transform", *transform}});
        if (!member || (level && level->as_int() < 0)) {
            independent.push_back(part);
            return;
        }
        auto& row = groups[text(*member, "group")];
        row.levels[level ? static_cast<std::size_t>(level->as_int()) : 0].push_back(std::move(part));
    }
    void object(const Value& value) {
        if (const auto* c = value.find("components"))
            add(text(value, "id"), text(value, "name"), c->find("Transform"), c->find("Camera"), c->find("LodGroup"), c->find("LodMember"), c->find("MeshRenderer"));
    }
    [[nodiscard]] LoadSet plan(const assets::ModelHead* heads = nullptr) const {
        LoadSet result;
        for (const auto& pair : groups) result.include(pair.second, view);
        for (const auto& part : independent) {
            const auto& m = part.local.m;
            const auto length = [&](int i) { return static_cast<double>(std::hypot(m[i], m[i + 1], m[i + 2])); };
            double height = 1;
            if (heads) {
                schema::Vec3 lo, hi;
                const auto it = heads->find(part.mesh);
                if (it != heads->end() && head_bounds(it->second.parts, lo, hi)) {
                    const auto center = part.local.transform_point({(lo.x + hi.x) * .5f, (lo.y + hi.y) * .5f, (lo.z + hi.z) * .5f});
                    const auto size = static_cast<double>(std::hypot(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z));
                    height = view.height(static_cast<double>(center.x), static_cast<double>(center.y), static_cast<double>(center.z), size * std::max({length(0), length(4), length(8)}));
                }
            }
            for (const auto id : {part.mesh, part.material}) if (id) {
                auto& demand = result.demands[id];
                demand.required = true;
                demand.height = std::max(demand.height, height);
            }
        }
        return result;
    }
};

}  // namespace jage::renderer
