#pragma once

#include <algorithm>

#include "jage/renderer/renderer.hpp"

#include <utility>

namespace jage::renderer {
struct StoreRangeTest {
    static auto& cull(Renderer& r) { return *r.cull_; }
    static std::pair<rhi::ResourceState, rhi::ResourceState> atlas_states(const Renderer& r) { return {r.shadow_atlas_state_, r.local_shadow_atlas_state_}; }  // the sun's, the lamps'
    static void reset_cull(Renderer& r) { ++r.mesh_parts_version_; r.cull_reset(); }
    static void cull_rows(Renderer& r, const RenderSettings& settings, const std::vector<ExtractedInstance>& rows, std::span<const std::uint32_t> view) {
        ++r.frame_;
        r.extracted_ = rows;
        r.extractor_.spans = {{1, 0, static_cast<std::uint32_t>(rows.size()), true}};
        r.update_store(true);
        r.cull_begin(settings, Mat4::identity());
        std::fill(r.store_dirty_.begin(), r.store_dirty_.end(), 0ull);
        r.buckets_.clear();
        r.visible_.clear();
        r.cull_camera(settings, Mat4::identity(), 0, false);
        std::vector<std::uint32_t> counts;
        const std::uint32_t drawn[] = {0};
        r.cull_shadows(view, drawn, 1, counts);
        for (const auto key : r.cull_shadow_order()) if (counts[key] != 0) r.cull_shadow_list(0, key);
    }
    // The world's LOD groups as the stage follows and picks them; the count of their timed fades.
    static std::size_t follow_groups(Renderer& r, ecs::World& world, const RenderSettings& settings) {
        r.extractor_.extract(world, r.extracted_, r.lights_, r.camera_, false);
        r.cull_groups();
        for (const auto& g : r.extractor_.lod_groups) (void)r.pick_group(g, settings, {}, 0.5f);
        return r.group_fade_states_.size();
    }
    static void limit(Renderer& r, std::uint64_t bytes) { r.store_range_limit_ = bytes; }
    static std::uint64_t memory_limit(const Renderer& r) { return r.store_memory_limit(); }
    static void advance(Renderer& r, std::uint32_t frames) { r.frame_ += frames; }
    static std::uint32_t rebinds(const Renderer& r) { return r.store_rebinds_.load(std::memory_order_relaxed); }
    static std::uint32_t copies(const Renderer& r) { return r.store_list_copies_; }
    static std::uint64_t mobile_reserve(Renderer& r, const RenderSettings& settings) {
        limit(r, 128ull << 20);
        r.store_window_slots_ = r.store_window_size(settings, 447488);
        (void)r.plan_store_windows(447488);
        return r.store_layout().buffer_bytes;
    }

    struct Upload {
        std::uint32_t draws = 0, missing = 0;
        bool ok = false;
        rhi::BufferHandle buffer;
    };

    static Upload upload(Renderer& r, rendergraph::Graph& graph, std::uint32_t count) {
        limit(r, 256);
        r.store_window_slots_ = 1;
        ++r.frame_;
        r.store_unreachable_ = r.transient_count_ = r.transient_uploaded_ = 0;
        r.buckets_.clear();
        r.visible_.clear();
        for (std::uint32_t i = 0; i < count; ++i) {
            Bucket& b = r.buckets_.emplace_back();
            b.instance_count = 1;
            b.first_instance = i;
            r.visible_.push_back({r.store_transient(GpuInstance{}), 0});
        }
        const bool ok = r.submit_store(graph);
        std::uint32_t draws = 0;
        for (const Bucket& b : r.buckets_)
            if (b.store_first != 0xFFFFFFFFu && b.instance_count != 0) ++draws;
        return {draws, r.store_unreachable_, ok, r.store_buffer_};
    }

    static bool retains_overflow(Renderer& r) {
        limit(r, 256);
        r.store_window_slots_ = 1;
        r.visible_.resize(3);
        r.buckets_.resize(3);
        for (auto& b : r.buckets_) b.instance_count = 1;
        if (!r.plan_store_windows(1)) return false;
        const auto offset = r.buckets_[2].store_offset;
        if (offset == 0 || r.buckets_[1].store_offset != 0) return false;
        r.buckets_.pop_back();
        if (r.plan_store_windows(1)) return false;
        r.buckets_.emplace_back().instance_count = 1;
        return !r.plan_store_windows(1) && r.buckets_[2].store_offset == offset && r.store_unreachable_ == 0;
    }
    static std::uint32_t rejected_entries(Renderer& r) {
        limit(r, 256);
        r.store_window_slots_ = 1;
        r.visible_.resize(3);
        Bucket& b = r.buckets_.emplace_back();
        b.instance_count = 3;
        (void)r.plan_store_windows(1);
        return b.store_list == 0xFFFFFFFFu && b.store_count == 0 ? r.store_unreachable_ : 0;
    }
};
}  // namespace jage::renderer
