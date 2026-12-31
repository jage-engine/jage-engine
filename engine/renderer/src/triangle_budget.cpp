// source: makeev2026, own, manual 15 "Triangle budget"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "cull_stage.hpp"

namespace jage::renderer {

void Renderer::begin_triangles(const RenderSettings& settings) {
    const bool scene = settings.view != nullptr;
    if (scene != triangle_scene_) {
        std::swap(triangle_frame_, triangle_other_);
        triangle_scene_ = scene;
    }
    auto& t = triangle_frame_;
    if (t.chosen) {
        // Replace the first camera with its current demand. Other views have yet to say which tiles they redraw.
        t.rest = t.camera;
        t.rest.include(t.shadows);
        for (unsigned i = 0; i <= kLastError; ++i) t.rest.changes[i] -= t.first.changes[i];
        t.camera = {};
        t.shadows = {};
    }
    t.first_complete = t.chosen && t.reset;
    t.reset = !t.chosen || settings.triangle_budget != t.limit;
    t.limit = settings.triangle_budget;
    if (t.limit == 0) t.step = 0;
    t.chosen = false;
    t.cameras_drawn = t.shadows_drawn = 0;
}

unsigned Renderer::choose_triangle_error(const RenderSettings& settings, const TriangleDemand& plants) {
    auto& t = triangle_frame_;
    if (settings.triangle_budget == 0) return 0;
    t.camera.include(plants);
    if (!t.chosen) {
        t.first = t.camera;
        TriangleDemand all = t.first;
        if (!t.reset) all.include(t.rest);
        const auto previous = t.reset ? 0u : t.step;
        const auto choice = solve_triangles(all, settings.triangle_budget, previous, 1, t.reset || t.first_complete ? kLastError : 1u, t.reset);
        t.step = t.motion.advance(previous, choice.step, settings.time_seconds, t.reset);
        t.chosen = true;
    }
    return t.step;
}

void Renderer::price_camera(const RenderSettings& settings, const Mat4& view_projection) {
    const core::ScopedZone zone("triangle-budget", "renderer");
    auto& t = triangle_frame_;
    CullState& c = *cull_;
    const auto eye = camera_.world.transform_point({0, 0, 0});
    const float tangent = static_cast<float>(core::detmath::tan(static_cast<double>(camera_.camera.fov * 3.14159265f / 360)));
    t.heroes.clear();
    t.heights.resize(extractor_.lod_groups.size());
    for (std::size_t i = 0; i < t.heights.size(); ++i) t.heights[i] = group_height(extractor_.lod_groups[i], settings, eye, tangent);
    if (!t.heights.empty()) for (const auto& r : c.records)
        if ((r.flags & (cull::kLive | cull::kKeepLevel)) == (cull::kLive | cull::kKeepLevel) && r.group < c.groups.size()) t.heroes.insert(c.groups[r.group]);
    portal_walk(settings, view_projection, c.frame);
    for (std::uint32_t slot = 0; slot < c.frame[cull::kFSlots]; ++slot) {
        const auto& r = c.records[slot];
        if (cull::camera_sees(c.frame.data(), r) && cull::room_shows(c.frame.data(), r.room, r.lo, r.hi)) price_mesh(slot, false, 1);
    }
    if ((!capturing_ || capture_plants_) && vegetation_source_ != nullptr && frame_world_ != nullptr) {
        const ProceduralView pv{*frame_world_, settings, camera_, camera_.world.inverse_rigid(), raster_projection_, settings.width, settings.height, frame_, history(), nullptr, cull_projection_, frame_cut_, capturing_};
        vegetation_draws_.clear();
        vegetation_source_->collect(*this, pv, vegetation_draws_);
        t.prepared = true;
    }
    if (!t.chosen) (void)choose_triangle_error(settings, {});
}

// The price comes from the same position tables as the lists, including extra primitives and outlines.
void Renderer::price_mesh(std::uint32_t slot, bool shadow, unsigned copies, const std::uint32_t* view) {
    CullState& c = *cull_;
    auto* f = c.frame.data();
    const auto* tables = c.tables.data();
    const auto& r = c.records[slot];
    float fade = 0;
    if (!cull::hlod_shows(f, r.cell, (r.flags & cull::kProxy) != 0, fade)) return;
    auto root = c.records[r.part0 < f[cull::kFSlots] ? r.part0 : slot];
    root.flags &= ~static_cast<std::uint32_t>(cull::kAnimate);
    auto& t = triangle_frame_;
    const auto& keys = shadow ? c.shadow.word_key : c.camera.word_key;
    const auto cost = [&](unsigned level, unsigned variant) -> std::uint64_t {
        const auto w = cull::table_word(f, tables, shadow ? r.shadow_table : r.camera_table, r.levels, shadow ? 2u : 3u, level, variant);
        const auto word = (w & cull::kPosIndex) / 32u;
        if (w == cull::kNone || word >= keys.size()) return 0;
        const auto key = keys[word];
        const auto triangles = [&](const auto& k) -> std::uint64_t {
            const GpuMesh* mesh = meshes_->mesh(k.mesh);
            return mesh != nullptr && k.lod < mesh->lods.size() ? static_cast<std::uint64_t>(mesh->lods[k.lod].index_count / 3) * copies : 0;
        };
        if (shadow) return key < c.shadow_keys.size() ? triangles(c.shadow_keys[key]) : 0;
        return key < c.camera_keys.size() ? triangles(c.camera_keys[key]) : 0;
    };
    auto& demand = shadow ? t.shadows : t.camera;
    const auto source = r.group < c.range_groups.size() ? c.range_groups[r.group].source : cull::kNone;
    const bool own = view != nullptr && (f[cull::kFFlags] & cull::kShadowLevels) != 0 && fade == 0 && (r.flags & (cull::kProxy | cull::kResidentOnly)) == 0;
    const auto pick = [&](unsigned i) {
        const float error = level_error(i);
        f[cull::kFError2] = std::bit_cast<std::uint32_t>(error * error);
        if (!shadow) return cull::pick_of(f, tables, root);
        auto p = cull::shadow_pick(f, tables, r, root);
        if (!own) return p;
        const auto& q = (root.flags & cull::kPickable) != 0 ? root : r;
        if (q.lod >= f[cull::kFTableWords]) return p;
        const auto count = std::clamp(tables[q.lod], 1u, cull::kMaxLevels);
        const auto span = cull::view_lines2(view, q.lo, q.hi) * cull::level_error2(f, q.flags);
        const auto lod = shadow_mesh_level(p.lod, count, q.reach2, span, [&](std::uint32_t l) { return cull::fw(tables, q.lod + 1 + l); });
        if (lod > p.lod) { p.lod = lod; p.other = cull::kNone; }
        return p;
    };
    const auto price = [&](const cull::Pick& p) {
        const bool fading = p.other != cull::kNone;
        std::uint64_t sum = 0;
        if (cull::part_shows(r, p, p.lod)) sum = cost(p.lod, fading ? 1u : 0u) + (shadow ? 0 : cost(p.lod, 2));
        if (fading && cull::part_shows(r, p, p.other)) sum += cost(p.other, 1);
        return sum;
    };
    if (source < t.heights.size()) {
        const auto& g = extractor_.lod_groups[source];
        const auto member = [&](unsigned i) {
            const float height = budget_height(g, t.heights[source], i);
            unsigned camera = static_cast<unsigned>(g.group.levels.size());
            if (height >= g.impostor_height) for (unsigned k = 0; k < g.group.levels.size(); ++k)
                if (height >= g.group.levels[k].screen_height) { camera = k; break; }
            if (!c.partial_groups.empty()) {
                const auto it = c.partial_groups.find(g.entity);
                if (it != c.partial_groups.end()) return it->second.choose(camera);
            }
            if (own) {
                f[cull::kFError2] = std::bit_cast<std::uint32_t>(level_error(i) * level_error(i));
                const auto group = cull::view_group_level(f, c.group_info.data(), view, r.group, camera);
                if (group != cull::kNone) return group;
            }
            return camera;
        };
        struct Selection {
            unsigned group;
            cull::Pick mesh;
            bool operator==(const Selection& rhs) const noexcept {
                return group == rhs.group && mesh.lod == rhs.mesh.lod && mesh.other == rhs.mesh.other;
            }
        };
        demand.levels([&](unsigned i) { return Selection{member(i), pick(i)}; },
                      [&](const Selection& choice) { return choice.group == r.group_level ? price(choice.mesh) : 0; });
    } else if (r.levels <= 1 || (root.flags & cull::kKeepLevel) != 0) {
        demand.fixed(price(pick(0)));
    } else {
        const auto level = [&](unsigned i) {
            const auto p = pick(i);
            return p.lod * 2 + (p.other != cull::kNone ? 1u : 0u);
        };
        for (unsigned start = 0; start <= kLastError;) {
            const auto p = pick(start);
            const auto tag = p.lod * 2 + (p.other != cull::kNone ? 1u : 0u);
            unsigned lo = start + 1, hi = kLastError + 1;
            while (lo < hi) {
                const auto mid = (lo + hi) / 2;
                if (level(mid) == tag) lo = mid + 1;
                else hi = mid;
            }
            demand.add(start, lo, price(p));
            start = lo;
        }
    }
}

void Renderer::count_triangles(const RenderSettings& settings) {
    auto& t = triangle_frame_;
    t.limit = settings.triangle_budget;
    stats_.triangle_budget = t.limit;
    t.cameras_drawn += stats_.triangles + (stats_.vegetation_draws != 0 ? vegetation_source_->camera_triangles() : 0);
    t.shadows_drawn += stats_.shadow_triangles;
    stats_.camera_triangles_drawn = t.cameras_drawn;
    stats_.shadow_triangles_drawn = t.shadows_drawn;
    stats_.triangle_error = level_error(t.step);
    stats_.camera_triangles_asked = t.camera.at(0);
    stats_.shadow_triangles_asked = t.shadows.at(0);
    report_triangles();
}

void Renderer::settle_triangles() {
    const auto camera = [&]() { return stats_.triangles + (stats_.vegetation_draws != 0 ? vegetation_source_->camera_triangles() : 0); };
    const auto before = camera(), shadow = stats_.shadow_triangles;
    cull_settle();
    if (vegetation_source_ != nullptr) vegetation_source_->settle(*this);
    stats_.camera_triangles_drawn += camera() - before;
    stats_.shadow_triangles_drawn += stats_.shadow_triangles - shadow;
    report_triangles();
}

void Renderer::report_triangles() {
    if (stats_.triangle_error == 1) {
        stats_.camera_triangles_asked = stats_.camera_triangles_drawn;
        stats_.shadow_triangles_asked = stats_.shadow_triangles_drawn;
    }
    const auto drawn = stats_.camera_triangles_drawn + stats_.shadow_triangles_drawn;
    stats_.triangle_excess = stats_.triangle_budget != 0 && drawn > stats_.triangle_budget ? drawn - stats_.triangle_budget : 0;
    core::counter("camera-triangles-asked", "renderer", static_cast<std::int64_t>(stats_.camera_triangles_asked));
    core::counter("camera-triangles-drawn", "renderer", static_cast<std::int64_t>(stats_.camera_triangles_drawn));
    core::counter("shadow-triangles-asked", "renderer", static_cast<std::int64_t>(stats_.shadow_triangles_asked));
    core::counter("shadow-triangles-drawn", "renderer", static_cast<std::int64_t>(stats_.shadow_triangles_drawn));
    core::counter("triangle-excess", "renderer", static_cast<std::int64_t>(stats_.triangle_excess));
    core::counter("triangle-error-1024", "renderer", static_cast<std::int64_t>(stats_.triangle_error * 1024));
}

}  // namespace jage::renderer
