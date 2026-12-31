// source: own, manual 15 "Far-field proxies"

// Far-field proxies at run time (manual 15, "Far-field proxies"): upload, the cells' states per camera, the proxies as instances.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

bool Renderer::hlod_member_shader(std::string_view shader) noexcept {
    if (shader == "Unlit" || is_graph_shader(shader)) return false;  // unlit surfaces would be lit in the proxy
    return material_family(shader) == MaterialFamily::Surface && program_of(shader) == 0;
}

bool Renderer::ensure_hlod_material(std::string& error) {
    if (hlod_material_ != 0) return true;
    GpuMaterial m;
    m.smoothness = 0.5f;
    hlod_material_ = materials_->add("jage/hlod-proxy", m, kHlodShader, false, false);
    if (materials_->record(hlod_material_) == nullptr) { hlod_material_ = 0; error = "the far-field proxy material did not register"; return false; }
    return true;
}

std::uint32_t Renderer::hlod_frame(bool authored, const double ecef[3]) {
    for (std::size_t i = 0; i < hlod_frames_.size(); ++i)
        if (hlod_frames_[i].authored == authored && (!authored || std::memcmp(hlod_frames_[i].ecef, ecef, sizeof hlod_frames_[i].ecef) == 0)) return static_cast<std::uint32_t>(i);
    HlodFrame f;
    f.authored = authored;
    if (authored) std::memcpy(f.ecef, ecef, sizeof f.ecef);
    hlod_frames_.push_back(std::move(f));
    hlod_frames_dirty_ = true;
    return static_cast<std::uint32_t>(hlod_frames_.size() - 1);
}

void Renderer::prune_hlod_frames() {
    std::vector<std::uint32_t> to(hlod_frames_.size(), UINT32_MAX);
    for (const HlodCell& c : hlod_cells_) to[c.frame] = 0;
    for (const auto& [key, set] : streamed_sets_) to[set.frame] = 0;
    std::uint32_t kept = 0;
    for (std::size_t i = 0; i < to.size(); ++i) {
        if (to[i] == UINT32_MAX) continue;
        if (kept != i) hlod_frames_[kept] = std::move(hlod_frames_[i]);
        to[i] = kept++;
    }
    hlod_frames_.resize(kept);
    for (HlodCell& c : hlod_cells_) c.frame = to[c.frame];
    for (auto& [key, set] : streamed_sets_) set.frame = to[set.frame];
}

void Renderer::place_hlod_frames() {
    ++hlod_cell_serial_;
    for (HlodFrame& f : hlod_frames_) {
        f.world = Mat4{};
        f.to_bake = {};
        f.to_bake_offset = {};
        f.refused = hlod_has_origin_ && !f.authored;
        if (f.refused && !f.warned) {
            f.warned = true;
            core::emit(core::Severity::Error, "renderer", "far-field proxies baked without a WorldOrigin frame cannot follow the world's SceneOrigin: none of them draws, their sources do (bake the world with its WorldOrigin, manual 15, \"Far-field proxies\")");
        }
        if (!hlod_has_origin_ || !f.authored) continue;
        const core::geo::LocalFrame from = scene::frame_at(hlod_space_, {f.ecef[0], f.ecef[1], f.ecef[2]}), to = scene::frame_at(hlod_space_, hlod_origin_);
        const core::geo::Mat3d rotation = core::geo::mul(core::geo::engine_rotation(to), core::geo::transpose(core::geo::engine_rotation(from)));
        const core::Vec3d offset = core::geo::transfer(from, to, {});
        f.to_bake = core::geo::mul(core::geo::engine_rotation(from), core::geo::transpose(core::geo::engine_rotation(to)));
        f.to_bake_offset = core::geo::transfer(to, from, {});
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r) f.world.at(r, c) = static_cast<float>(rotation.m[r * 3 + c]);
        f.world.at(0, 3) = static_cast<float>(offset.x);
        f.world.at(1, 3) = static_cast<float>(offset.y);
        f.world.at(2, 3) = static_cast<float>(offset.z);
    }
    for (auto& [key, set] : streamed_sets_)
        for (ExtractedInstance& x : set.instances) x.world = hlod_frames_[set.frame].world;
    if (!streamed_sets_.empty()) { list_streamed_hlod(); streamed_changed_ = true; }
    hlod_frames_dirty_ = false;
}

namespace {
GpuVertex proxy_vertex(const assets::HlodVertex& h) {
    const std::uint32_t color = static_cast<std::uint32_t>(h.base_color[0]) | (static_cast<std::uint32_t>(h.base_color[1]) << 8) | (static_cast<std::uint32_t>(h.base_color[2]) << 16) | (static_cast<std::uint32_t>(h.base_color[3]) << 24);
    return GpuVertex{h.position[0], h.position[1], h.position[2], h.normal[0], h.normal[1], h.normal[2], h.emission[0], h.emission[1], h.emission[2], h.occlusion, h.metallic, h.smoothness, 0, 0, color, 0};
}
}  // namespace

std::vector<MeshStore::PreparedLod> Renderer::proxy_levels(const assets::HlodProxy& proxy) {
    if (proxy.vertices.empty() || proxy.indices.empty()) return {};
    std::vector<MeshStore::PreparedLod> out(1);
    MeshStore::PreparedLod& p = out.front();
    p.indices = proxy.indices;
    p.vertices.reserve(proxy.vertices.size());
    for (const assets::HlodVertex& v : proxy.vertices) p.vertices.push_back(proxy_vertex(v));
    p.bounds_min = p.bounds_max = {p.vertices[0].px, p.vertices[0].py, p.vertices[0].pz};
    for (const GpuVertex& v : p.vertices) {
        p.bounds_min = {std::min(p.bounds_min.x, v.px), std::min(p.bounds_min.y, v.py), std::min(p.bounds_min.z, v.pz)};
        p.bounds_max = {std::max(p.bounds_max.x, v.px), std::max(p.bounds_max.y, v.py), std::max(p.bounds_max.z, v.pz)};
    }
    return out;
}

bool Renderer::add_hlod_proxies(std::string_view key, std::span<const assets::HlodProxy> proxies, std::string& error, const MadeProxy& made) {
    JAGE_PROFILE_ZONE("hlod-upload", "renderer");
    if (!ready_) { error = "renderer not initialised"; return false; }
    bool has_frame = false;
    double frame[3]{};
    for (const assets::HlodProxy& p : proxies) {
        if (!p.has_frame) continue;
        if (has_frame && std::memcmp(frame, p.frame_ecef, sizeof frame) != 0) { error = "far-field proxies of one set use different WorldOrigin frames"; return false; }
        std::memcpy(frame, p.frame_ecef, sizeof frame);
        has_frame = true;
    }
    remove_hlod_proxies(key);
    if (proxies.empty()) return true;
    const float size = proxies.front().cell_size;
    for (const assets::HlodProxy& p : proxies) if (p.cell_size != size) { error = "far-field proxies of one set on two cell sizes"; return false; }
    if (!hlod_proxies_.empty() && size != hlod_cell_size_) { error = "far-field proxies on a cell size of " + std::to_string(size) + " m beside sets on " + std::to_string(hlod_cell_size_) + " m"; return false; }
    if (!ensure_hlod_material(error)) return false;
    hlod_cell_size_ = size;
    const std::uint32_t at_frame = hlod_frame(has_frame, frame);
    for (std::size_t at = 0; at < proxies.size(); ++at) {
        const assets::HlodProxy& p = proxies[at];
        HlodProxyEntry e;
        e.set = std::string(key);
        e.members = p.members;
        e.layers = p.layers;
        e.casts = p.casts;
        e.receive_shadows = p.receive_shadows;
        e.member_ids = p.member_ids;
        if (!p.indices.empty()) {
            char name[96];
            std::snprintf(name, sizeof name, "jage/hlod/%llu/%d_%d", static_cast<unsigned long long>(++hlod_serial_), static_cast<int>(p.cell_x), static_cast<int>(p.cell_z));
            if (made) {
                e.mesh = made(at, name);
            } else {
                std::vector<GpuVertex> v(p.vertices.size());
                for (std::size_t i = 0; i < v.size(); ++i) v[i] = proxy_vertex(p.vertices[i]);
                e.mesh = meshes_->add_vertices(name, v, p.indices);
            }
            if (e.mesh == 0) { error = "a far-field proxy did not upload"; remove_hlod_proxies(key); prune_hlod_frames(); return false; }
            e.mesh_key = 0x484C4F4400000000ull | hlod_serial_;  // "HLOD" and the serial: never an asset id the scene binds
            mesh_binding_[e.mesh_key] = e.mesh;  // a proxy key: never in the guarded copies
            ++binding_serial_;
        }
        // the cell: its proxies' union box and members
        std::size_t c = 0;
        while (c < hlod_cells_.size() && (hlod_cells_[c].x != p.cell_x || hlod_cells_[c].z != p.cell_z || hlod_cells_[c].frame != at_frame)) ++c;
        if (c == hlod_cells_.size()) {
            HlodCell cell;
            cell.x = p.cell_x; cell.z = p.cell_z;
            cell.frame = at_frame;
            for (int k = 0; k < 3; ++k) { cell.lo[k] = p.bounds_min[k]; cell.hi[k] = p.bounds_max[k]; }
            hlod_cells_.push_back(cell);
        }
        HlodCell& cell = hlod_cells_[c];
        for (int k = 0; k < 3; ++k) { cell.lo[k] = std::min(cell.lo[k], p.bounds_min[k]); cell.hi[k] = std::max(cell.hi[k], p.bounds_max[k]); }
        e.cell = static_cast<std::uint32_t>(c);
        hlod_proxies_.push_back(std::move(e));
    }
    rebuild_hlod_cells();
    return true;
}

void Renderer::remove_hlod_proxies(std::string_view key) {
    const std::size_t before = hlod_proxies_.size();
    for (const HlodProxyEntry& e : hlod_proxies_) if (e.set == key && e.mesh != 0) { meshes_->release(e.mesh); binding_serial_ += mesh_binding_.erase(e.mesh_key); }
    std::erase_if(hlod_proxies_, [&](const HlodProxyEntry& e) { return e.set == key; });
    if (hlod_proxies_.size() != before) rebuild_hlod_cells();
}

bool Renderer::has_hlod_proxies(std::string_view key) const noexcept {
    return std::any_of(hlod_proxies_.begin(), hlod_proxies_.end(), [&](const HlodProxyEntry& e) { return e.set == key; });
}

void Renderer::clear_hlod_proxies() {
    for (const HlodProxyEntry& e : hlod_proxies_) if (e.mesh != 0) { meshes_->release(e.mesh); binding_serial_ += mesh_binding_.erase(e.mesh_key); }
    hlod_proxies_.clear();
    rebuild_hlod_cells();
}

void Renderer::rebuild_hlod_cells() {
    // the cells from the proxies again (boxes, members), in the proxies' order, and the dense grid over them
    ++hlod_cell_serial_;
    std::vector<HlodCell> cells;
    for (HlodProxyEntry& e : hlod_proxies_) {
        const HlodCell& old = hlod_cells_[e.cell];
        std::size_t c = 0;
        while (c < cells.size() && (cells[c].x != old.x || cells[c].z != old.z || cells[c].frame != old.frame)) ++c;
        if (c == cells.size()) { HlodCell cell; cell.x = old.x; cell.z = old.z; cell.frame = old.frame; for (int k = 0; k < 3; ++k) { cell.lo[k] = old.lo[k]; cell.hi[k] = old.hi[k]; } cell.warned = old.warned; cells.push_back(cell); }
        cells[c].members += e.members;
        cells[c].proxies.push_back(static_cast<std::uint32_t>(&e - hlod_proxies_.data()));
        e.cell = static_cast<std::uint32_t>(c);
    }
    hlod_cells_ = std::move(cells);
    hlod_member_cell_.clear();
    for (const HlodProxyEntry& e : hlod_proxies_)
        for (const std::uint64_t id : e.member_ids) hlod_member_cell_.emplace_back(id, static_cast<std::int32_t>(e.cell));
    std::sort(hlod_member_cell_.begin(), hlod_member_cell_.end());
    hlod_member_cell_.erase(std::unique(hlod_member_cell_.begin(), hlod_member_cell_.end()), hlod_member_cell_.end());
    prune_hlod_frames();
    if (hlod_cells_.empty()) hlod_cell_size_ = 0;
    for (std::size_t i = 0; i < hlod_frames_.size(); ++i) {
        HlodFrame& f = hlod_frames_[i];
        f.grid.clear();
        f.grid_w = f.grid_h = 0;
        std::int64_t x0 = INT64_MAX, x1 = INT64_MIN, z0 = INT64_MAX, z1 = INT64_MIN;
        for (const HlodCell& c : hlod_cells_) {
            if (c.frame != i) continue;
            x0 = std::min<std::int64_t>(x0, c.x); x1 = std::max<std::int64_t>(x1, c.x);
            z0 = std::min<std::int64_t>(z0, c.z); z1 = std::max<std::int64_t>(z1, c.z);
        }
        if (x1 < x0) continue;
        const std::int64_t w = x1 - x0 + 1, h = z1 - z0 + 1;
        if (w > (1 << 22) || h > (1 << 22) || w * h > (1 << 22)) { core::emit(core::Severity::Warning, "renderer", "far-field proxies over more than 4194304 grid cells: none draws"); continue; }
        f.grid_x = static_cast<std::int32_t>(x0); f.grid_z = static_cast<std::int32_t>(z0); f.grid_w = static_cast<std::int32_t>(w); f.grid_h = static_cast<std::int32_t>(h);
        f.grid.assign(static_cast<std::size_t>(w * h), -1);
        for (std::size_t c = 0; c < hlod_cells_.size(); ++c)
            if (hlod_cells_[c].frame == i) f.grid[static_cast<std::size_t>((hlod_cells_[c].z - z0) * w + (hlod_cells_[c].x - x0))] = static_cast<std::int32_t>(c);
    }
}

std::vector<Renderer::PreparedHlodProxy> Renderer::prepare_hlod_proxies(std::span<const assets::HlodProxy> proxies) {
    std::vector<PreparedHlodProxy> out;
    out.reserve(proxies.size());
    for (const assets::HlodProxy& p : proxies) {
        if (p.indices.empty()) continue;
        PreparedHlodProxy x;
        x.cell_x = p.cell_x;
        x.cell_z = p.cell_z;
        x.members = p.members;
        x.layers = p.layers;
        x.casts = p.casts;
        x.receive_shadows = p.receive_shadows;
        x.has_frame = p.has_frame;
        std::memcpy(x.frame_ecef, p.frame_ecef, sizeof x.frame_ecef);
        x.lod.vertices.resize(p.vertices.size());
        for (std::size_t i = 0; i < p.vertices.size(); ++i) x.lod.vertices[i] = proxy_vertex(p.vertices[i]);
        x.lod.indices = p.indices;
        x.lod.bounds_min = {p.bounds_min[0], p.bounds_min[1], p.bounds_min[2]};
        x.lod.bounds_max = {p.bounds_max[0], p.bounds_max[1], p.bounds_max[2]};
        out.push_back(std::move(x));
    }
    return out;
}

std::uint64_t Renderer::hlod_upload_bytes(std::span<const PreparedHlodProxy> proxies) noexcept {
    std::uint64_t bytes = 0;
    for (const PreparedHlodProxy& p : proxies) bytes += MeshStore::upload_bytes(std::span<const MeshStore::PreparedLod>(&p.lod, 1));
    return bytes;
}

bool Renderer::add_streamed_hlod_set(std::string_view key, std::span<const PreparedHlodProxy> proxies, std::string& error, const MadeProxy& made) {
    JAGE_PROFILE_ZONE("hlod-upload", "renderer");
    if (!ready_) { error = "renderer not initialised"; return false; }
    bool has_frame = false;
    double frame[3]{};
    for (const PreparedHlodProxy& p : proxies) {
        if (!p.has_frame) continue;
        if (has_frame && std::memcmp(frame, p.frame_ecef, sizeof frame) != 0) { error = "far-field proxies of one set use different WorldOrigin frames"; return false; }
        std::memcpy(frame, p.frame_ecef, sizeof frame);
        has_frame = true;
    }
    remove_streamed_hlod_set(key);
    if (!ensure_hlod_material(error)) return false;
    StreamedHlodSet set;
    const auto state = streamed_sources_.find(key);
    set.sources = state != streamed_sources_.end() && state->second;
    for (std::size_t at = 0; at < proxies.size(); ++at) {
        const PreparedHlodProxy& p = proxies[at];
        char name[112];
        std::snprintf(name, sizeof name, "jage/hlod/%llu/%d_%d", static_cast<unsigned long long>(++hlod_serial_), static_cast<int>(p.cell_x), static_cast<int>(p.cell_z));
        const std::uint32_t mesh = made ? made(at, name) : meshes_->add_prepared(name, std::span<const MeshStore::PreparedLod>(&p.lod, 1));
        if (mesh == 0) {
            for (std::size_t i = 0; i < set.meshes.size(); ++i) { meshes_->release(set.meshes[i]); mesh_binding_.erase(set.mesh_keys[i]); }
            error = "a far-field proxy did not upload";
            return false;
        }
        const std::uint64_t mesh_key = 0x484C4F4400000000ull | hlod_serial_;
        mesh_binding_[mesh_key] = mesh;  // a proxy key: never in the guarded copies
        ++binding_serial_;
        set.meshes.push_back(mesh);
        set.mesh_keys.push_back(mesh_key);
        set.bytes += MeshStore::upload_bytes(std::span<const MeshStore::PreparedLod>(&p.lod, 1));
        set.triangles += p.lod.indices.size() / 3;
        ExtractedInstance x;
        x.entity = ecs::Entity{0x80000000u | static_cast<std::uint32_t>(hlod_serial_ & 0x7FFFFFFFu), 0xFFFFFFFFu};  // no entity of a world, no counted proxy's
        x.mesh_key = x.renderer_mesh = mesh_key;
        x.material = hlod_material_;
        x.layers = p.layers != 0 ? p.layers : 1u;
        x.shadow_casting_mode = p.casts ? ShadowCastingMode::On : ShadowCastingMode::Off;
        x.receive_shadows = p.receive_shadows;
        x.hlod_proxy = true;
        set.instances.push_back(x);
    }
    set.frame = hlod_frame(has_frame, frame);
    for (ExtractedInstance& x : set.instances) x.world = hlod_frames_[set.frame].world;
    streamed_bytes_ += set.bytes;
    streamed_sets_.emplace(std::string(key), std::move(set));
    streamed_changed_ = true;
    return true;
}

void Renderer::remove_streamed_hlod_set(std::string_view key) {
    const auto it = streamed_sets_.find(key);
    if (it == streamed_sets_.end()) return;
    for (std::size_t i = 0; i < it->second.meshes.size(); ++i) { meshes_->release(it->second.meshes[i]); mesh_binding_.erase(it->second.mesh_keys[i]); }
    streamed_bytes_ -= it->second.bytes;
    streamed_sets_.erase(it);
    prune_hlod_frames();
    streamed_changed_ = true;
}

void Renderer::set_streamed_hlod_sources(std::string_view key, bool sources_drawn) { streamed_pending_.emplace_back(std::string(key), sources_drawn); }

void Renderer::list_streamed_hlod() {
    streamed_shown_.clear();
    streamed_shown_sets_ = 0;
    for (const auto& [key, set] : streamed_sets_) {
        if (set.sources || hlod_frames_[set.frame].refused) continue;
        ++streamed_shown_sets_;
        streamed_shown_.insert(streamed_shown_.end(), set.instances.begin(), set.instances.end());
    }
}

void Renderer::apply_streamed_hlod() {
    for (const auto& [key, sources] : streamed_pending_) {
        streamed_sources_[key] = sources;
        if (const auto it = streamed_sets_.find(key); it != streamed_sets_.end() && it->second.sources != sources) {
            it->second.sources = sources;
            streamed_changed_ = true;
            if (sources) streamed_switched_.push_back(key);
        }
    }
    streamed_pending_.clear();
    if (!streamed_changed_) return;
    streamed_changed_ = false;
    list_streamed_hlod();
}

Renderer::StreamedHlodView Renderer::streamed_hlod() const noexcept {
    StreamedHlodView v;
    for (const auto& [key, set] : streamed_sets_) {
        ++v.sets;
        v.shown += set.sources || hlod_frames_[set.frame].refused ? 0u : 1u;
        v.proxies += static_cast<std::uint32_t>(set.instances.size());
        v.triangles += set.triangles;
    }
    v.bytes = streamed_bytes_;
    return v;
}

std::int32_t Renderer::hlod_cell_of_instance(const ExtractedInstance& e) const {
    const core::Vec3d point{static_cast<double>(e.world.m[12]), static_cast<double>(e.world.m[13]), static_cast<double>(e.world.m[14])};
    const double size = static_cast<double>(hlod_cell_size_);
    const auto baked_in = [&](const HlodFrame& f) { return core::geo::add(core::geo::mul(f.to_bake, point), f.to_bake_offset); };
    // a member the bake names stays in its cell while it lies within its float position's rounding of it
    bool named = false;
    if (e.stable != 0)
        for (auto it = std::lower_bound(hlod_member_cell_.begin(), hlod_member_cell_.end(), std::pair<std::uint64_t, std::int32_t>{e.stable, INT32_MIN}); it != hlod_member_cell_.end() && it->first == e.stable; ++it) {
            const HlodCell& c = hlod_cells_[static_cast<std::size_t>(it->second)];
            const HlodFrame& f = hlod_frames_[c.frame];
            named = true;
            if (f.refused || f.grid.empty()) continue;
            const core::Vec3d baked = baked_in(f);
            const double slack = 1.0 / 1024 + std::max(std::fabs(point.x), std::fabs(point.z)) * 0x1p-22;
            const double x0 = static_cast<double>(c.x) * size, z0 = static_cast<double>(c.z) * size;
            if (baked.x >= x0 - slack && baked.x <= x0 + size + slack && baked.z >= z0 - slack && baked.z <= z0 + size + slack) return it->second;
        }
    // moved out of the cells that name it: only their frames' cells take it, so no other scene's cell counts it
    const auto names = [&](std::size_t frame) {
        for (auto it = std::lower_bound(hlod_member_cell_.begin(), hlod_member_cell_.end(), std::pair<std::uint64_t, std::int32_t>{e.stable, INT32_MIN}); it != hlod_member_cell_.end() && it->first == e.stable; ++it)
            if (hlod_cells_[static_cast<std::size_t>(it->second)].frame == frame) return true;
        return false;
    };
    for (std::size_t i = 0; i < hlod_frames_.size(); ++i) {
        const HlodFrame& f = hlod_frames_[i];
        if (f.refused || f.grid.empty() || (named && !names(i))) continue;
        const core::Vec3d baked = baked_in(f);
        std::int32_t cx = 0, cz = 0;
        assets::hlod_cell_of(baked.x, baked.z, hlod_cell_size_, cx, cz);
        const std::int64_t gx = static_cast<std::int64_t>(cx) - f.grid_x, gz = static_cast<std::int64_t>(cz) - f.grid_z;
        if (gx < 0 || gz < 0 || gx >= f.grid_w || gz >= f.grid_h) continue;
        const std::int32_t cell = f.grid[static_cast<std::size_t>(gz) * static_cast<std::size_t>(f.grid_w) + static_cast<std::size_t>(gx)];
        if (cell >= 0) return cell;
    }
    return -1;
}

void Renderer::append_hlod_proxies() {
    // a streamed set's proxies draw as listed at the frame start: nothing per member, nothing per cell
    if (!streamed_shown_.empty()) extracted_.insert(extracted_.end(), streamed_shown_.begin(), streamed_shown_.end());
    if (hlod_cells_.empty()) return;
    JAGE_PROFILE_ZONE("hlod-cells", "renderer");
    for (HlodCell& c : hlod_cells_) c.parts = 0;
    hlod_member_materials_.assign(hlod_member_materials_.size(), -1);
    for (ExtractedInstance& e : extracted_) {
        e.hlod_cell = -1;
        if (!e.is_static || e.hlod_proxy) continue;
        if (e.group_impostor) continue;  // no part of a cell: it follows its own parts, below
        const std::int32_t cell = hlod_cell_of_instance(e);
        if (cell < 0) continue;
        // the bake's rule: a part whose material a proxy takes
        const std::uint32_t material_slot = MaterialStore::gpu_index(e.material);
        if (hlod_member_materials_.size() <= material_slot) hlod_member_materials_.resize(static_cast<std::size_t>(material_slot) + 1, -1);
        std::int8_t& member = hlod_member_materials_[material_slot];
        if (member < 0) member = hlod_member_shader(materials_->shader_of(e.material)) ? 1 : 0;
        if (member == 0) continue;
        e.hlod_cell = cell;
        ++hlod_cells_[static_cast<std::size_t>(cell)].parts;
    }
    cell_group_impostors(extracted_);
    // a cell whose member parts differ from the bake's is stale: its sources draw and its proxy does not
    for (HlodCell& c : hlod_cells_) {
        if (c.parts == c.members || c.warned || hlod_frames_[c.frame].refused || hlod_frames_[c.frame].grid.empty()) continue;
        c.warned = true;
        core::emit(core::Severity::Warning, "renderer", "far-field cell (" + std::to_string(c.x) + ", " + std::to_string(c.z) + ") has " + std::to_string(c.parts) + " static parts where its proxy was baked from " + std::to_string(c.members) + ": its sources draw until `jage hlod bake` runs again");
    }
    for (std::size_t i = 0; i < hlod_proxies_.size(); ++i) {
        const HlodProxyEntry& p = hlod_proxies_[i];
        const HlodFrame& f = hlod_frames_[hlod_cells_[p.cell].frame];
        if (p.mesh == 0 || f.refused || f.grid.empty() || hlod_cells_[p.cell].parts != hlod_cells_[p.cell].members) continue;
        ExtractedInstance x;
        x.entity = ecs::Entity{static_cast<std::uint32_t>(i), 0xFFFFFFFFu};  // generation 0xFFFFFFFF: no entity of a world
        x.mesh_key = x.renderer_mesh = p.mesh_key;
        x.material = hlod_material_;
        x.layers = p.layers != 0 ? p.layers : 1u;
        x.shadow_casting_mode = p.casts ? ShadowCastingMode::On : ShadowCastingMode::Off;
        x.receive_shadows = p.receive_shadows;
        x.hlod_cell = static_cast<std::int32_t>(p.cell);
        x.hlod_proxy = true;
        x.world = f.world;
        extracted_.push_back(x);
    }
}

void Renderer::update_hlod_states(const RenderSettings& settings) {
    if (hlod_cells_.empty()) return;
    const schema::Vec3 rel = camera_.world.transform_point({0, 0, 0}), cam{rel.x + render_origin_.x, rel.y + render_origin_.y, rel.z + render_origin_.z};  // cells are baked in the world
    const core::Vec3d camera{static_cast<double>(cam.x), static_cast<double>(cam.y), static_cast<double>(cam.z)};
    const float band = settings.lod_cross_fade ? settings.hlod_switch_distance * settings.hlod_fade_width : 0.0f;
    for (HlodCell& c : hlod_cells_) {
        const HlodFrame& f = hlod_frames_[c.frame];
        const core::Vec3d local = core::geo::add(core::geo::mul(f.to_bake, camera), f.to_bake_offset);
        // the distance from the camera to the cell's proxy box
        const double dx = std::max({static_cast<double>(c.lo[0]) - local.x, 0.0, local.x - static_cast<double>(c.hi[0])});
        const double dy = std::max({static_cast<double>(c.lo[1]) - local.y, 0.0, local.y - static_cast<double>(c.hi[1])});
        const double dz = std::max({static_cast<double>(c.lo[2]) - local.z, 0.0, local.z - static_cast<double>(c.hi[2])});
        c.distance = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
        c.fade = 0;
        if (f.refused || f.grid.empty()) c.state = HlodState::Sources;
        else if (c.parts != c.members) c.state = HlodState::Stale;
        else if (!settings.hlod || c.distance < settings.hlod_switch_distance) c.state = HlodState::Sources;
        else if (band > 0 && c.distance < settings.hlod_switch_distance + band) {
            c.state = HlodState::Fading;
            c.fade = std::clamp(1.0f - (c.distance - settings.hlod_switch_distance) / band, 1.0f / 512, 1.0f);  // the sources' visible share, never 0
        } else c.state = HlodState::Proxy;
    }
}

bool Renderer::hlod_shows(const ExtractedInstance& e, float& fade) const noexcept {
    fade = 0;
    if (e.hlod_cell < 0 || static_cast<std::size_t>(e.hlod_cell) >= hlod_cells_.size()) return true;
    const HlodCell& c = hlod_cells_[static_cast<std::size_t>(e.hlod_cell)];
    switch (c.state) {
        case HlodState::Proxy: return e.hlod_proxy;
        case HlodState::Fading: fade = e.hlod_proxy ? -c.fade : c.fade; return true;
        default: return !e.hlod_proxy;
    }
}

bool Renderer::instance_shows(std::size_t i, float& fade) const noexcept {
    return hlod_shows(extracted_[i], fade);
}

std::vector<Renderer::HlodCellView> Renderer::hlod_cells() const {
    std::vector<HlodCellView> out;
    out.reserve(hlod_cells_.size());
    for (const HlodCell& c : hlod_cells_) out.push_back(HlodCellView{c.x, c.z, c.members, c.parts, c.distance, c.fade, c.state});
    return out;
}

}  // namespace jage::renderer
