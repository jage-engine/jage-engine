// source: own, manual 15 "View work"
#include "jage/renderer/view_work.hpp"

#include <algorithm>
#include <span>
#include <utility>
#include "cull_stage.hpp"
#include "jage/renderer/renderer_settings.hpp"

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using Count = ViewWork::Count;

double share(Count part, Count total) { return total ? static_cast<double>(part) / static_cast<double>(total) : 0.0; }

Array breakdown(const std::map<ViewWork::Key, ViewWork::Counts>& rows) {
    Array result;
    for (const auto& [key, c] : rows) {
        const auto& [pass, source, level] = key;
        result.emplace_back(Object{{"pass", pass}, {"source", source}, {"level", Count(level)}, {"triangles", c.triangles},
                                   {"instances", c.instances}, {"draws", c.draws}});
    }
    return result;
}
}  // namespace

void ViewWork::Near::add(bool within_first, bool at_first, bool single, bool budget) {
    ++total;
    if (within_first) ++within;
    if (at_first) {
        ++first;
        if (single) ++fixed;
        else if (within_first) ++size;
        else ++held;
    } else if (budget) ++demoted;
}

Value ViewWork::Near::json() const {
    return Object{{"total", total}, {"within_first", within}, {"within_first_share", share(within, total)}, {"first", first},
                  {"size_rule", size}, {"no_coarser", fixed}, {"held", held}, {"budget_demoted", demoted}};
}

void ViewWork::Counts::add(const Counts& c) {
    triangles += c.triangles;
    instances += c.instances;
    draws += c.draws;
    outside += c.outside;
}

void ViewWork::node(std::uint32_t& range, std::uint32_t level, const schema::Vec3& lo, const schema::Vec3& hi) {
    if (range == 0xFFFFFFFFu) {
        range = static_cast<std::uint32_t>(terrain.size());
        terrain.emplace_back();
    }
    Counts& c = terrain[range][level];
    ++c.instances;
    if (!camera.intersects_box(lo, hi)) ++c.outside;
}

void ViewWork::draw(std::string_view pass, std::string_view source, std::uint32_t level, std::string_view name, Counts counts, Ring* ring) {
    if (counts.instances == 0) return;
    const Key key{pass, source, level};
    rows[key].add(counts);
    Mesh& mesh = meshes[std::string(name)];
    mesh.total.add(counts);
    mesh.rows[key].add(counts);
    if (!ring) return;
    ring->total.add(counts);
    if (source != "plants") return;
    ring->parts[ring->tile].plants += counts.instances;
    ring->parts[ring->tile].triangles += counts.triangles;
}

Value ViewWork::json(Count frame) const {
    std::vector<decltype(meshes)::const_iterator> order;
    for (auto it = meshes.begin(); it != meshes.end(); ++it) order.push_back(it);
    std::stable_sort(order.begin(), order.end(), [](auto a, auto b) { return a->second.total.triangles > b->second.total.triangles; });
    Array top;
    for (auto it : order) {
        const auto& m = it->second;
        top.emplace_back(Object{{"name", it->first}, {"triangles", m.total.triangles}, {"instances", m.total.instances}, {"passes", breakdown(m.rows)}});
        if (top.size() == 20) break;
    }
    Array rings;
    for (const auto& [id, ring] : sun) {
        Array reasons;
        const auto reason = [&](Reason flag, const char* text) { if ((ring.reasons & flag) != 0) reasons.emplace_back(text); };
        reason(Cold, "cold");
        reason(Camera, "camera_moved");
        reason(Caster, "caster_changed");
        reason(Wind, "wind");
        reason(Resize, "map_resized");
        reason(Record, "projection_or_layout");
        reason(Interval, "moving_interval");
        reason(Uncached, "uncached");
        reason(MovingRefresh, "moving_refresh");
        const auto& c = ring.total;
        Object tiles;
        constexpr const char* names[]{"whole", "strips", "rects", "moving"};
        for (std::size_t k = 0; k < ring.parts.size(); ++k) {
            const auto& p = ring.parts[k];
            tiles.emplace_back(names[k], Object{{"drawn", p.drawn}, {"plants", p.plants}, {"plant_triangles", p.triangles}});
        }
        rings.emplace_back(Object{{"light", Count(id.first)}, {"level", Count(id.second)}, {"drawn", ring.drawn},
            {"layer_mask", Count(ring.layers)}, {"reason_mask", Count(ring.reasons)}, {"reasons", std::move(reasons)},
            {"rects", Count(ring.rects)}, {"strips", Count(ring.strips)}, {"wind_bands", Count(ring.wind_bands)}, {"tiles", std::move(tiles)}, {"triangles", c.triangles}, {"draws", c.draws},
            {"masked_draws", ring.masked_draws}, {"masked_triangles", ring.masked_triangles},
            {"outside_triangles", c.outside}, {"outside_share", share(c.outside, c.triangles)}});
    }
    Object row{{"frame", frame}, {"passes", breakdown(rows)}, {"top_meshes", std::move(top)}, {"plants", plants.json()},
               {"trees", trees.json()}, {"sun", std::move(rings)}, {"occlusion", occlusion}};
    if (!error.empty()) row.emplace_back("error", error);
    if (pixels != 0) {
        Object result{{"ready", coverage_ready}, {"pixels", pixels}};
        if (coverage_ready) {
            Count total = 0, discarded = 0;
            constexpr const char* sources[]{"plants", "terrain", "other"};
            for (std::size_t k = 0; k < coverage.size(); ++k) {
                const auto& c = coverage[k];
                const Count lost = c.tested - std::min(c.survived, c.tested);
                total += c.fragments;
                discarded += lost;
                result.emplace_back(sources[k], Object{{"fragments", c.fragments}, {"fragments_per_pixel", share(c.fragments, pixels)}, {"alpha_discarded", lost}});
            }
            result.emplace_back("fragments_per_pixel", share(total, pixels));
            result.emplace_back("alpha_discarded", discarded);
        }
        row.emplace_back("opaque_overdraw", std::move(result));
    }
    return row;
}

core::json::Value Renderer::take_view_work(std::uint64_t frame) {
    if (!work_) return {};
    auto current = std::move(work_);
    ViewWork& work = *current;
    if (work.coverage_ready) read_overdraw_counts(work);
    std::vector<std::uint32_t> lists;
    std::vector<OcclusionList> tested;
    using Slots = std::vector<std::uint32_t>;
    std::vector<Slots> shadow;
    if (!cull_lists(lists, work.error) || (occlusion_active_ && !occlusion_lists(tested, work.error, &shadow))) return work.json(frame);
    const auto sample = view_occlusion();
    append_occlusion_counts(work.occlusion, sample);
    work.occlusion.emplace_back("occlusion_shadow_casters_culled", Count(sample.occlusion_shadow_casters_culled));
    work.occlusion.emplace_back("occlusion_shadow_culled_triangles", sample.occlusion_shadow_culled_triangles);
    work.occlusion.emplace_back("occlusion_depth_normals_culled_triangles", sample.occlusion_depth_normals_culled_triangles);
    if (vegetation_source_ && !vegetation_draws_.empty() && !vegetation_source_->describe_view(work, work.error)) return work.json(frame);

    std::map<std::pair<std::size_t, std::uint32_t>, Slots> by_key;
    for (std::size_t at = 0; at < lists.size();) {
        auto& slots = by_key[{lists[at], lists[at + 1]}];
        const std::uint32_t count = lists[at + 2];
        at += 4;
        for (std::uint32_t j = 0; j < count; ++j, at += 2) slots.push_back(lists[at] & kVisibleIndex);
    }
    std::map<Count, bool> trees;
    const auto submit = [&](const Bucket& b, std::string_view pass, std::size_t view, ViewWork::Ring* ring, const Slots* filtered, bool primary) {
        const auto record = [&](std::uint32_t mesh, std::uint32_t lod, std::string_view source, std::uint32_t level, ViewWork::Counts counts) {
            const GpuMesh* gpu = meshes_->mesh(mesh);
            if (!gpu || lod >= gpu->lods.size() || counts.instances == 0) return;
            const Count triangles = (b.index_count && b.vegetation == kRunNone ? b.index_count : gpu->lods[lod].index_count) / 3;
            counts.triangles = triangles * counts.instances;
            counts.outside *= triangles;
            counts.draws = 1;
            if (ring) {
                const auto* material = materials_->record(b.material);
                if (b.program == kImpostorProgram || (b.cull_key < cull_->shadow_keys.size() && cull_->shadow_keys[b.cull_key].clip) ||
                    (material && (material->flags & (kAlphaClip | kTerrainHoles)) != 0)) {
                    ++ring->masked_draws;
                    ring->masked_triangles += counts.triangles;
                }
            }
            work.draw(pass, source, level, meshes_->key_of(mesh), counts, ring);
        };
        if (b.vegetation < vegetation_draws_.size()) {
            for (const auto& k : vegetation_draws_[b.vegetation].keys) {
                if (k.key >= work.keys.size()) continue;
                const auto& plant = work.keys[k.key];
                record(k.mesh, k.lod, "plants", plant.level, {0, view ? k.count : plant.count, 0, k.outside});
            }
            return;
        }
        if (b.terrain_range < work.terrain.size()) {
            for (const auto& [level, counts] : work.terrain[b.terrain_range]) record(b.mesh, b.lod, "terrain", level, counts);
            return;
        }
        if (b.cull_key == kRunNone || b.sort_class == 3) {
            record(b.mesh, b.lod, "other", b.lod, {0, b.instance_count, 0, b.outside_camera ? b.instance_count : 0u});
            return;
        }
        const Slots& slots = filtered ? *filtered : by_key[{view, b.cull_key}];
        std::map<std::pair<bool, std::uint32_t>, ViewWork::Counts> split;
        for (const std::uint32_t slot : slots) {
            if (slot >= cull_->records.size()) continue;
            const auto& rec = cull_->records[slot];
            const auto src = rec.group < cull_->range_groups.size() ? cull_->range_groups[rec.group].source : cull::kNone;
            const auto* group = src < extractor_.lod_groups.size() ? &extractor_.lod_groups[src] : nullptr;
            const bool tree = group && group->impostor_height > 0;
            const std::uint32_t level = group ? rec.group_level : b.lod;
            if (tree && primary) trees[group->entity] |= level == 0;
            auto& counts = split[{tree, level}];
            ++counts.instances;
            if (ring && !work.camera.intersects_box({rec.lo[0], rec.lo[1], rec.lo[2]}, {rec.hi[0], rec.hi[1], rec.hi[2]})) ++counts.outside;
        }
        for (const auto& [id, counts] : split) record(b.mesh, b.lod, id.first ? "trees" : "other", id.second, counts);
    };
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        const auto& b = buckets_[i];
        if (b.undrawn || b.store_first == kRunNone) continue;
        const auto k = i < occlusion_of_.size() ? occlusion_of_[i] : kRunNone;
        const auto* occ = k < tested.size() ? &tested[k] : nullptr;
        const auto* color = occ ? &occ->phase_b : nullptr;
        if (occ) submit(b, "occlusion-prepass", 0, nullptr, &occ->phase_a, false);
        if (stats_.depth_normals && b.depth_normals) submit(b, "depth-normals", 0, nullptr, occ && occlusion_dn_active_ ? &occ->depth : nullptr, false);
        if (b.depth_equal && i < work.coverage_end) submit(b, b.solid_depth ? "forward-depth" : "forward-coverage", 0, nullptr, color, false);
        if (b.glass && stats_.depth_normals) submit(b, "depth-normals-glass", 0, nullptr, color, false);
        if (i < work.forward_pass.size() && !work.forward_pass[i].empty()) submit(b, work.forward_pass[i], 0, nullptr, color, true);
    }
    for (const auto& [entity, first] : trees) {
        const auto [within, demoted] = work.tree_rules[entity];
        work.trees.add(within, first, false, demoted);
    }
    for (std::size_t v = 0; v < shadow_views_.size(); ++v) {
        const auto& sv = shadow_views_[v];
        auto* ring = sv.kind == 0 ? &work.sun[{sv.light, sv.level}] : nullptr;
        if (ring && !sv.strip && sv.layer != 2) ring->wind_bands += sv.wind_bands;
        if (!sv.render) continue;
        if (ring) {
            ring->drawn = true;
            ring->tile = sv.layer == 2 ? ViewWork::Moving : sv.rect ? ViewWork::Rect : sv.strip ? ViewWork::Strip : ViewWork::Whole;
            ++ring->parts[ring->tile].drawn;
            ring->layers |= 1u << sv.layer;
            ring->reasons |= sv.work_reasons ? sv.work_reasons : (sv.layer == 2 ? ViewWork::MovingRefresh : ViewWork::Uncached);
            if (sv.rect) ++ring->rects;
            else if (sv.strip) ++ring->strips;
        }
        const auto pass = ring ? "sun-" + std::to_string(sv.light) + "-" + std::to_string(sv.level) :
            sv.kind == kOverheadView ? "overhead" : "local-" + std::to_string(sv.light);
        for (std::size_t i = sv.first_bucket; i < sv.first_bucket + sv.bucket_count; ++i) {
            const auto& b = shadow_buckets_[i];
            if (b.undrawn || b.store_first == kRunNone || forward_skipped(b)) continue;
            const auto k = i < occlusion_shadow_of_.size() ? occlusion_shadow_of_[i] : kRunNone;
            submit(b, pass, v + 1, ring, k < shadow.size() ? &shadow[k] : nullptr, false);
        }
    }
    return work.json(frame);
}

}  // namespace jage::renderer
