// source: own, manual 15 "The map from above"

// The map from above (manual 15): what covers the surroundings of the frame camera along the way the weather falls, as one more shadow view.
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "cull_stage.hpp"
#include "local_shadows.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr std::uint32_t kLookFrames = 4;  // covers that move or stream in draw the map again at most every so many frames

double dot3(const double a[3], const schema::Vec3& b) { return a[0] * static_cast<double>(b.x) + a[1] * static_cast<double>(b.y) + a[2] * static_cast<double>(b.z); }
schema::Vec3 cross3(const schema::Vec3& a, const schema::Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
schema::Vec3 unit3(const schema::Vec3& a) {
    const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return l > 1e-9f ? schema::Vec3{a.x / l, a.y / l, a.z / l} : schema::Vec3{0, -1, 0};
}
bool same(const schema::Vec3& a, const schema::Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
}  // namespace

void OverheadMap::rows(const schema::Vec3& origin, float bias, float out[12]) const noexcept {
    const double at[3] = {centre[0] - static_cast<double>(origin.x), centre[1] - static_cast<double>(origin.y), centre[2] - static_cast<double>(origin.z)};
    const auto row = [&](float* o, const schema::Vec3& axis, double scale, double offset) {
        o[0] = static_cast<float>(static_cast<double>(axis.x) * scale);
        o[1] = static_cast<float>(static_cast<double>(axis.y) * scale);
        o[2] = static_cast<float>(static_cast<double>(axis.z) * scale);
        o[3] = static_cast<float>(offset - dot3(at, axis) * scale);
    };
    const double across = 0.5 / static_cast<double>(std::max(half_extent, 0.01f)), along = 1.0 / static_cast<double>(std::max(depth, 0.01f));
    row(out, right, across, 0.5);
    row(out + 4, up, -across, 0.5);
    row(out + 8, direction, along, 0.5 - static_cast<double>(bias) * along);
}

float OverheadDepths::cover_above(const double world[3]) const noexcept {
    constexpr float kOpen = std::numeric_limits<float>::infinity();
    if (depth.empty() || map.size == 0) return kOpen;
    const double at[3] = {world[0] - map.centre[0], world[1] - map.centre[1], world[2] - map.centre[2]};
    const double across = 0.5 / static_cast<double>(map.half_extent), side = static_cast<double>(map.size);
    const double x = (dot3(at, map.right) * across + 0.5) * side, y = (0.5 - dot3(at, map.up) * across) * side;
    if (!(x >= 0 && y >= 0 && x < side && y < side)) return kOpen;
    const float first = depth[static_cast<std::size_t>(y) * map.size + static_cast<std::size_t>(x)];
    if (first >= 1.0f) return kOpen;
    return static_cast<float>(dot3(at, map.direction) + (0.5 - static_cast<double>(first)) * static_cast<double>(map.depth));
}

// The copy in flight, once the device has completed its frame.
void Renderer::collect_overhead() {
    if (!overhead_copying_ || device_.frame_index() <= overhead_copy_frame_ + device_.frames_in_flight()) return;
    overhead_copying_ = false;
    const auto* p = static_cast<const std::uint8_t*>(device_.map(overhead_readback_));
    if (p != nullptr) {
        texture_rows_r32f(p, shadow_atlas_format(), overhead_reading_.map.size, overhead_reading_.depth);
        overhead_reading_.reads = overhead_depths_.reads + 1;
        std::swap(overhead_depths_, overhead_reading_);
    }
    device_.unmap(overhead_readback_);
}

void Renderer::drop_overhead() {
    if (overhead_.texture.valid()) device_.destroy(overhead_.texture);
    const std::uint64_t draws = overhead_.draws, places = overhead_.places;
    overhead_ = OverheadMap{};
    overhead_.draws = draws;
    overhead_.places = places;
    overhead_state_ = r::ResourceState::Common;
    overhead_dirty_ = false;
    overhead_view_ = kNoOverheadView;
    overhead_copying_ = false;
    overhead_depths_.depth.clear();
}

// The map's view after every light's: gathered when the map takes a new place, else every few frames, drawn when a cover changed.
void Renderer::plan_overhead(bool emptied) {
    overhead_view_ = kNoOverheadView;
    if (!history()) return;  // another camera reads the frame camera's map
    overhead_.drawn = false;
    collect_overhead();
    const OverheadRequest& q = overhead_request_;
    if (!q.readback) { overhead_copying_ = false; overhead_depths_.depth.clear(); }
    if (!q.active || shadow_atlas_format() == r::Format::RGBA8Unorm) { if (overhead_.valid) drop_overhead(); return; }
    const std::uint32_t size = std::bit_floor(std::clamp<std::uint32_t>(q.size, 64, 2048));
    const schema::Vec3 dir = unit3(q.direction);
    const float half = std::max(q.half_extent, 1.0f), depth = std::max(q.depth, 1.0f), recentre = std::clamp(q.recentre, 0.0f, 0.5f * half);
    OverheadMap& m = overhead_;
    const schema::Vec3 here = camera_.world.transform_point({0, 0, 0});
    const double eye[3] = {static_cast<double>(here.x) + static_cast<double>(render_origin_.x), static_cast<double>(here.y) + static_cast<double>(render_origin_.y), static_cast<double>(here.z) + static_cast<double>(render_origin_.z)};
    const double away[3] = {eye[0] - m.centre[0], eye[1] - m.centre[1], eye[2] - m.centre[2]};
    const std::uint64_t key = core::hash_combine(frame_world_ != nullptr ? frame_world_->id() : 0u, camera_.camera.layers);
    const bool kept = m.valid && m.size == size && m.half_extent == half && m.depth == depth && m.recentre == recentre && same(m.direction, dir) && overhead_key_ == key &&
                      away[0] * away[0] + away[1] * away[1] + away[2] * away[2] <= static_cast<double>(recentre) * static_cast<double>(recentre);
    if (!kept) {
        // the camera's place on the map's own texel grid across the direction, so a step moves no edge by part of a texel
        const schema::Vec3 right = unit3(cross3(dir, std::fabs(dir.y) < 0.99f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0})), up = cross3(right, dir);
        const double texel = 2.0 * static_cast<double>(half) / static_cast<double>(size);
        const double x = std::round(dot3(eye, right) / texel) * texel, y = std::round(dot3(eye, up) / texel) * texel, z = dot3(eye, dir);
        const auto along = [&](float a, float b, float c) { return static_cast<double>(a) * x + static_cast<double>(b) * y + static_cast<double>(c) * z; };
        m.centre[0] = along(right.x, up.x, dir.x); m.centre[1] = along(right.y, up.y, dir.y); m.centre[2] = along(right.z, up.z, dir.z);
        m.direction = dir; m.right = right; m.up = up;
        m.half_extent = half; m.depth = depth; m.recentre = recentre;
        overhead_key_ = key;
        ++m.places;
    }
    const schema::Vec3 anchor{static_cast<float>(m.centre[0] - static_cast<double>(render_origin_.x)), static_cast<float>(m.centre[1] - static_cast<double>(render_origin_.y)), static_cast<float>(m.centre[2] - static_cast<double>(render_origin_.z))};
    ShadowView v;
    // of a position relative to the centre: its place across, 0 to 1 along
    Mat4 vp;
    for (int c = 0; c < 4; ++c) for (int l = 0; l < 4; ++l) vp.at(l, c) = 0;
    vp.at(0, 0) = m.right.x / half; vp.at(0, 1) = m.right.y / half; vp.at(0, 2) = m.right.z / half;
    vp.at(1, 0) = m.up.x / half; vp.at(1, 1) = m.up.y / half; vp.at(1, 2) = m.up.z / half;
    vp.at(2, 0) = dir.x / depth; vp.at(2, 1) = dir.y / depth; vp.at(2, 2) = dir.z / depth; vp.at(2, 3) = 0.5f;
    vp.at(3, 3) = 1;
    v.view_projection = vp;
    const Frustum frustum = Frustum::from(vp);
    const auto reaches = [&](const local_shadows::Box& b) {
        return frustum.intersects_box({b.lo.x - anchor.x, b.lo.y - anchor.y, b.lo.z - anchor.z}, {b.hi.x - anchor.x, b.hi.y - anchor.y, b.hi.z - anchor.z});
    };
    overhead_dirty_ = overhead_dirty_ || emptied || overhead_sets_ != overhead_sets_drawn_ || std::any_of(overhead_boxes_.begin(), overhead_boxes_.end(), reaches);
    if (kept && frame_ - overhead_looked_ < kLookFrames) return;
    overhead_looked_ = frame_;
    if (!m.texture.valid() || m.size != size) {
        if (m.texture.valid()) device_.destroy(m.texture);
        r::TextureDesc td;
        td.width = td.height = size;
        td.format = shadow_atlas_format();
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "overhead-map";
        m.texture = device_.create_texture(td);
        m.valid = false;
        if (!m.texture.valid()) { drop_overhead(); return; }
        m.size = size;
        m.index = device_.bindless_index(m.texture);
        if (device_.capabilities().binding == r::BindingModel::TextureSlots) device_.set_table_sampler(m.index, shadow_sampler_);
        overhead_state_ = r::ResourceState::Common;
    }
    v.kind = kOverheadView;
    v.layer = cull::kOverheadLayer;
    v.size = size;
    v.light = 0xFFFFFFFFu;
    v.forward = dir;
    v.sphere_centre = anchor;
    v.sphere_radius = half;
    v.texel_world = 2.0f * half / static_cast<float>(size);
    v.camera_levels = true;  // it is drawn again where a cover changes, not where the camera or its texels ask for another level
    v.render = !kept || overhead_dirty_;
    if (v.render) overhead_sets_drawn_ = overhead_sets_;
    overhead_view_ = shadow_views_.size();
    shadow_views_.push_back(v);
}

void Renderer::finish_overhead(std::span<const std::vector<ProceduralDraw>> procedural) {
    if (overhead_view_ == kNoOverheadView) return;
    ShadowView& v = shadow_views_[overhead_view_];
    std::uint64_t digest = 0;
    if (overhead_view_ < procedural.size()) for (const ProceduralDraw& d : procedural[overhead_view_]) digest = local_shadows::procedural_digest(d, digest);
    v.render = v.render || digest != overhead_procedural_;
    if (!v.render) return;
    overhead_procedural_ = digest;
    overhead_dirty_ = false;
    overhead_.valid = overhead_.drawn = true;
    ++overhead_.draws;
    core::counter("overhead-maps", "renderer", static_cast<std::int64_t>(overhead_.draws));
}

rg::TextureId Renderer::add_overhead_pass(rg::Graph& graph, rg::BufferId indirect, const RenderSettings& settings, r::BufferHandle materials) {
    if (!overhead_.valid) return {};
    const rg::TextureId id = graph.import_texture(overhead_.texture, overhead_state_, "overhead-map");
    if (overhead_view_ != kNoOverheadView && overhead_view_ < shadow_views_.size() && shadow_views_[overhead_view_].render) {
        r::TextureDesc dd;
        dd.width = dd.height = overhead_.size;
        dd.format = r::Format::D32Float;
        dd.usage = r::TextureUsage::DepthStencil;
        dd.name = "overhead-depth";
        rg::PassDesc p;
        p.name = "overhead-map";
        rg::PassAttachment a;
        a.texture = id;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = 1; a.clear[1] = 1; a.clear[2] = 1; a.clear[3] = 1;
        p.colors = {a};
        p.depth.texture = graph.create_texture(dd);
        p.depth.load = r::LoadOp::Clear;
        p.depth.store = r::StoreOp::DontCare;
        p.reads = {rg::ResourceUse{indirect, rg::Access::IndirectArgument}};
        p.reads.insert(p.reads.end(), procedural_reads_.begin(), procedural_reads_.end());
        p.execute = [this, settings, materials, vi = overhead_view_](rg::PassContext& ctx) { draw_shadow_view(ctx, vi, 0, 0, settings, materials); };
        (void)graph.add_pass(std::move(p));
    }
    // a map drawn while a copy is in flight is copied once that one is read, so a cover that moves every frame never starves it
    if (history() && overhead_request_.readback && !overhead_copying_ && overhead_copied_ != overhead_.draws) {
        const std::uint32_t pitch = r::texture_copy_pitch(overhead_.size * (shadow_atlas_format() == r::Format::R16Float ? 2u : 4u));
        const std::uint64_t bytes = static_cast<std::uint64_t>(pitch) * overhead_.size;
        if (overhead_readback_bytes_ != bytes) {
            if (overhead_readback_.valid()) device_.destroy(overhead_readback_);
            r::BufferDesc bd;
            bd.size = bytes;
            bd.memory = r::MemoryKind::Readback;
            bd.usage = r::BufferUsage::CopyDest;
            bd.name = "overhead-readback";
            overhead_readback_ = device_.create_buffer(bd);
            overhead_readback_bytes_ = overhead_readback_.valid() ? bytes : 0;
        }
        if (overhead_readback_.valid()) {
            rg::PassDesc p;
            p.name = "overhead-read";
            p.reads = {rg::ResourceUse{id, rg::Access::CopySource}};
            p.side_effects = true;
            p.execute = [id, buffer = overhead_readback_, pitch](rg::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), r::TextureRegion{}, buffer, 0, pitch); };
            (void)graph.add_pass(std::move(p));
            overhead_reading_.map = overhead_;
            overhead_copied_ = overhead_.draws;
            overhead_copy_frame_ = device_.frame_index();
            overhead_copying_ = true;
        }
    }
    graph.export_resource(id, r::ResourceState::ShaderRead);
    overhead_state_ = r::ResourceState::ShaderRead;
    return id;
}

bool Renderer::read_overhead_map(std::vector<float>& out, std::uint32_t& size) {
    return overhead_.valid && read_texture_r32f(overhead_.texture, overhead_state_, overhead_.size, out, size);
}

}  // namespace jage::renderer
