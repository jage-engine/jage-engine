// source: own, manual 15 "Runtime meshes, textures and materials"

// The renderer's runtime surface: cameras rendering into textures, readback, runtime meshes, textures, materials and property blocks.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "background_reader.hpp"
#include "render_texture_faults.hpp"
#include "shader_internal.hpp"
#include "texture_texel.hpp"
#include "shared_content.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

float half_bits_to_float(std::uint16_t h) noexcept { return assets::texture_half_value(h); }

namespace {
std::atomic<bool> g_fill_new{false};
std::atomic<float> g_fill_value{0.0f};
std::uint32_t pack_unorm(const schema::Color& c) noexcept {
    auto q = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return q(c.r) | (q(c.g) << 8) | (q(c.b) << 16) | (q(c.a) << 24);
}
}  // namespace

namespace render_texture_faults {
void fill_new_render_textures(bool on, float value) noexcept {
    g_fill_value.store(value, std::memory_order_relaxed);
    g_fill_new.store(on, std::memory_order_release);
}
}  // namespace render_texture_faults

std::uint64_t Renderer::runtime_id(std::string_view kind, std::string_view name) {
    return core::runtime_asset_id(kind, name, ++next_runtime_id_);
}

std::string Renderer::texture_reference(std::uint64_t id) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "runtime:%016llx", static_cast<unsigned long long>(id));
    return buf;
}

std::uint64_t Renderer::submesh_id(std::uint64_t mesh, std::uint32_t submesh) noexcept { return mesh_part_key(mesh, submesh); }

void Renderer::bind_mesh_parts(std::uint64_t asset_id, std::span<const std::uint32_t> mesh_indices) {
    meshes_->join_levels(mesh_indices);
    for (std::size_t i = 0; i < mesh_indices.size(); ++i) {
        if (i == 0) { bind_mesh(asset_id, mesh_indices[0]); continue; }
        const std::uint64_t key = mesh_part_key(asset_id, static_cast<std::uint32_t>(i));
        mesh_binding_[key] = mesh_indices[i];
        note_binding(key, true);
    }
    const std::uint32_t before = mesh_part_count(asset_id);
    if (!mesh_indices.empty()) mesh_parts_[asset_id] = static_cast<std::uint32_t>(mesh_indices.size());
    else mesh_parts_.erase(asset_id);
    if (mesh_part_count(asset_id) != before) {
        extractor_.mesh_parts_changed(asset_id);
        if (measured_) measured_->mesh_parts_changed(asset_id);
    }
}

void Renderer::note_local_object(std::uint64_t id) noexcept {
    if (const std::uint64_t ord = core::script_local_ordinal(id); ord > max_local_ordinal_) max_local_ordinal_ = ord;
}

void Renderer::release_script_objects() {
    std::vector<std::uint64_t> ids;
    const auto collect = [&ids](const auto& table) { for (const auto& entry : table) if (core::is_script_local_id(entry.first)) ids.push_back(entry.first); };
    collect(runtime_meshes_);
    for (const std::uint64_t id : ids) (void)destroy_mesh(id);
    ids.clear();
    collect(runtime_textures_);
    collect(render_textures_);
    collect(storage_textures_);
    for (const std::uint64_t id : ids) (void)destroy_texture(id);
    ids.clear();
    collect(runtime_materials_);
    for (const std::uint64_t id : ids) (void)destroy_material(id);
    ids.clear();
    collect(property_blocks_);
    for (const std::uint64_t id : ids) (void)destroy_property_block(id);
    std::erase_if(object_names_, [](const auto& entry) { return core::is_script_local_id(entry.first); });
    foreign_local_warned_.clear();
    max_local_ordinal_ = 0;
    ++binding_serial_;  // a renderer that still names one of them names a foreign object now
}

bool Renderer::is_known_local(std::uint64_t id) const noexcept {
    const std::uint64_t ord = core::script_local_ordinal(id);
    return ord != 0 && ord <= max_local_ordinal_;
}

void Renderer::warn_foreign_local(std::uint64_t id, std::string_view component, std::string_view kind) {
    if (!core::is_script_local_id(id) || is_known_local(id)) return;
    if (foreign_local_warned_.insert(id).second)
        core::emit(core::Severity::Warning, "renderer", std::string(component) + " references script-local " + std::string(kind) + " id " + format_object_id(id) + " from another process; no " + std::string(kind) + " will draw until game code assigns one");
}

void Renderer::set_object_name(std::uint64_t id, std::string_view name) {
    if (id == 0) return;
    note_local_object(id);
    if (name.empty()) object_names_.erase(id);
    else object_names_[id] = std::string(name);
    if (const auto it = runtime_meshes_.find(id); it != runtime_meshes_.end()) it->second.name = std::string(name);
}

std::string_view Renderer::object_name(std::uint64_t id) const noexcept {
    if (const auto it = object_names_.find(id); it != object_names_.end()) return it->second;
    if (const auto mit = runtime_meshes_.find(id); mit != runtime_meshes_.end()) return mit->second.name;
    return {};
}

std::string Renderer::format_object_id(std::uint64_t id) const {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    const std::string_view n = object_name(id);
    return n.empty() ? std::string(hex) : "'" + std::string(n) + "' (" + hex + ")";
}

// A drawn part without a name goes by the object it belongs to.
std::string Renderer::entity_label(const ecs::World& world, ecs::Entity entity) const {
    for (ecs::Entity e = entity; e.valid(); e = ecs::parent_of(world, e)) {
        std::string name = entity_names_ ? entity_names_(world, e) : std::string();
        if (name.empty()) if (const auto* n = world.get_read<scene::EntityName>(e); n != nullptr && n->name.hash != 0) name = std::string(schema::intern_text(n->name));
        if (!name.empty()) return name + " (entity " + std::to_string(e.id()) + ")";
    }
    return "entity " + std::to_string(entity.id());
}

void Renderer::report_short_renderers(const ecs::World& world) {
    for (const ShortRenderer& s : extractor_.short_renderers) {
        const std::string mesh = format_object_id(s.mesh), who = entity_label(world, s.entity);
        // the silent submeshes: one, a run "a to b", or a list "a, b and c"
        const std::size_t n = s.silent.size();
        std::string which = n == 1 ? "submesh " + std::to_string(s.silent[0]) : "submeshes ";
        if (n > 1 && s.silent.back() - s.silent.front() + 1 == n) which += std::to_string(s.silent.front()) + " to " + std::to_string(s.silent.back());
        else if (n > 1) for (std::size_t i = 0; i < n; ++i) which += (i == 0 ? "" : i + 1 == n ? " and " : ", ") + std::to_string(s.silent[i]);
        const std::string empty = s.empty == 0 ? "" : " (" + std::to_string(s.empty) + " empty)";
        core::emit(core::Severity::Warning, "renderer", who + ": mesh " + mesh + " has " + std::to_string(s.primitives) + " submeshes and " + std::to_string(s.materials) + (s.materials == 1 ? " material" : " materials") + empty + ": " + which + (n == 1 ? " draws" : " draw") + " nothing");
    }
    extractor_.short_renderers.clear();
    for (const DefaultMaterialMesh& d : extractor_.default_material_meshes) {
        const std::string mesh = format_object_id(d.mesh), who = entity_label(world, d.entity);
        core::emit(core::Severity::Warning, "renderer", who + ": mesh " + mesh + " has no material: it draws with the default material");
    }
    extractor_.default_material_meshes.clear();
}

// ---- render textures and cameras --------------------------------------------------

std::uint64_t Renderer::create_render_texture(std::string_view name, std::uint32_t width, std::uint32_t height, std::uint64_t id) {
    return create_render_texture(name, width, height, TextureFormat::RGBAFloat, id);
}

TextureFormat Renderer::render_texture_format(std::uint64_t id) const noexcept {
    const auto it = render_textures_.find(id);
    return it == render_textures_.end() ? TextureFormat::RGBAFloat : it->second.format;
}

std::uint64_t Renderer::create_render_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format, std::uint64_t id) {
    if (id == 0) id = runtime_id("render-texture", name);
    if (!bind_render_texture(id, width, height, format)) return 0;
    set_object_name(id, name);
    return id;
}

bool Renderer::bind_render_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height, std::optional<TextureFormat> format) {
    apply_staged_texture_draws();
    if (id == 0 || width == 0 || height == 0) return false;
    RenderTextureSlot& s = render_textures_[id];
    const auto requested = format.value_or(s.format);
    if (s.texture.valid() && s.width == width && s.height == height && s.format == requested) return true;
    s.format = requested;
    const bool existing = !s.key.empty();
    const std::string key = texture_reference(id);
    if (textures_->add_render_texture(key, width, height, requested) == 0) { render_textures_.erase(id); return false; }
    if (!existing) {
        s.sampler = assets::SamplerSettings{};
        s.sampler.wrap_u = s.sampler.wrap_v = s.sampler.wrap_w = assets::TextureWrap::Clamp;  // opposite edges of a rendered view do not join
    }
    if (!s.sampler_override) s.sampler.filter = assets::TextureFilter::Bilinear;
    textures_->set_sampler_settings(key, s.sampler);
    s.key = key; s.width = width; s.height = height;
    s.texture = textures_->texture(key);
    s.index = textures_->find(key);
    s.state = r::ResourceState::Common;
    clear_new_render_texture(s);
    s.revision = ++draw_revision_;
    if (existing) {
        // a new size or recreated target is a new texture: its names point at it again and the materials that sample it are recorded again
        for (const std::string& alias : s.aliases) { (void)textures_->add_alias(alias, key); textures_->set_sampler_settings(alias, s.sampler); }
    }
    rerecord_materials_of(s);
    refresh_texture_users(s.key, s.index, true, false, s.width, s.height);
    for (const std::string& alias : s.aliases) refresh_texture_users(alias, s.index, true, false, s.width, s.height);
    return true;
}

void Renderer::clear_new_render_texture(RenderTextureSlot& s) {
    if (g_fill_new.load(std::memory_order_acquire)) {
        // the fault: the texture's memory holds the fill value, done on the GPU before the clear is taken
        r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "render-texture-fill");
        if (cl != nullptr) {
            cl->begin();
            const r::TextureBarrier to_rt[] = {{s.texture, r::ResourceState::Common, r::ResourceState::RenderTarget}};
            cl->barrier(to_rt, {});
            r::RenderPassDesc rp;
            rp.name = "render-texture-fill";
            rp.color_count = 1;
            rp.colors[0].texture = s.texture;
            rp.colors[0].load = r::LoadOp::Clear;
            for (float& c : rp.colors[0].clear) c = g_fill_value.load(std::memory_order_relaxed);
            cl->begin_render_pass(rp);
            cl->end_render_pass();
            const r::TextureBarrier to_common[] = {{s.texture, r::ResourceState::RenderTarget, r::ResourceState::Common}};
            cl->barrier(to_common, {});
            cl->end();
            r::CommandList* lists[] = {cl};
            device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
            device_.destroy_command_list(cl);
        }
    }
    if (!device_.clear_at_creation(s.texture, r::ResourceState::ShaderRead)) {
        core::emit(core::Severity::Error, "renderer", "render texture " + s.key + ": its first clear was refused");
        return;
    }
    s.state = r::ResourceState::ShaderRead;
}

std::uint64_t Renderer::create_storage_texture(std::string_view name, std::uint32_t width, std::uint32_t height) {
    return make_storage_texture(runtime_id("storage-texture", name), width, height);
}

std::uint64_t Renderer::create_internal_storage_texture(std::string_view name, std::uint32_t width, std::uint32_t height) {
    const std::uint64_t id = core::fnv1a64("jage-internal/storage-texture/" + std::string(name));
    return make_storage_texture(id == 0 ? 1 : id, width, height);
}

std::uint64_t Renderer::create_internal_float_texture(std::string_view name, std::uint32_t width, std::uint32_t height) {
    return create_internal_texture(name, width, height, TextureFormat::RGBAFloat, true, false);
}

std::uint64_t Renderer::make_storage_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height) {
    if (id == 0 || width == 0 || height == 0) return 0;
    const std::string key = texture_reference(id);
    if (textures_->add_storage_texture(key, width, height) == 0) return 0;
    assets::SamplerSettings clamp;
    clamp.filter = assets::TextureFilter::Bilinear;
    clamp.wrap_u = clamp.wrap_v = clamp.wrap_w = assets::TextureWrap::Clamp;
    textures_->set_sampler_settings(key, clamp);
    storage_textures_[id] = StorageTextureSlot{key, width, height, textures_->texture(key), r::ResourceState::Common};
    return id;
}

Renderer::StorageTarget Renderer::storage_texture(std::uint64_t id) noexcept {
    const auto it = storage_textures_.find(id);
    if (it == storage_textures_.end()) return {};
    return StorageTarget{it->second.texture, &it->second.state};
}

bool Renderer::read_storage_texture(std::uint64_t id, std::vector<float>& rgba) {
    const auto it = storage_textures_.find(id);
    return it != storage_textures_.end() && read_region(it->second.texture, it->second.state, 0, 0, it->second.width, it->second.height, rgba, true);
}

void Renderer::begin_ahead(rg::Graph& graph) {
    submit_uploads();  // the staged textures go first, so the waits below cover them on any queue
    std::uint64_t last[3];
    for (int q = 0; q < 3; ++q) last[q] = graph.submitted(static_cast<r::QueueType>(q));
    graph.begin();
    for (int q = 0; q < 3; ++q) if (last[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), last[q]);
    wait_for_cameras(graph);
}

bool Renderer::submit_ahead(rg::Graph& graph) {
    submit_uploads();
    if (!graph.compile()) { core::emit(core::Severity::Error, "renderer", "compute ahead of the frame: the graph did not compile"); return false; }
    graph.execute();
    for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
    return true;
}

bool Renderer::release_render_texture(std::uint64_t id) {
    apply_staged_texture_draws();
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end()) return false;
    RenderTextureSlot& s = it->second;
    if (!s.texture.valid()) return true;
    (void)textures_->remove(s.key);
    s.texture = {};
    s.index = 0;
    s.state = r::ResourceState::Common;
    rerecord_materials_of(s);
    refresh_texture_users(s.key, 0, true, false, 1, 1);
    for (const std::string& alias : s.aliases) refresh_texture_users(alias, 0, true, false, 1, 1);
    return true;
}

bool Renderer::render_texture_resident(std::uint64_t id) const noexcept {
    const auto it = render_textures_.find(id);
    return it != render_textures_.end() && it->second.texture.valid();
}

bool Renderer::alias_render_texture(std::uint64_t id, std::string_view alias) {
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end() || !textures_->add_alias(alias, it->second.key)) return false;
    textures_->set_sampler_settings(alias, textures_->sampler_settings(it->second.key));
    if (std::find(it->second.aliases.begin(), it->second.aliases.end(), alias) == it->second.aliases.end()) it->second.aliases.emplace_back(alias);
    rerecord_materials_of(it->second);
    refresh_texture_users(alias, it->second.index, true, false, it->second.width, it->second.height);
    return true;
}

std::array<std::uint32_t, 2> Renderer::render_texture_size(std::uint64_t id) const noexcept {
    const auto it = render_textures_.find(id);
    return it == render_textures_.end() ? std::array<std::uint32_t, 2>{0, 0} : std::array<std::uint32_t, 2>{it->second.width, it->second.height};
}

void Renderer::rerecord_materials_of(const RenderTextureSlot& slot) {
    auto samples = [&](const MaterialAsset& a) {
        for (const auto& [property, reference] : a.textures) if (reference == slot.key || std::find(slot.aliases.begin(), slot.aliases.end(), reference) != slot.aliases.end()) return true;
        return false;
    };
    auto graph_samples = [&](const RuntimeMaterial& m) {
        const core::json::Value* t = m.graph_material().find("textures");
        if (t == nullptr || t->type() != core::json::Type::Object) return false;
        for (const auto& [property, reference] : t->as_object()) {
            std::string_view ref;
            if (reference.type() == core::json::Type::String) ref = reference.as_string();
            else if (reference.type() == core::json::Type::Object) {
                if (const core::json::Value* tv = reference.find("texture"); tv != nullptr && tv->type() == core::json::Type::String) ref = tv->as_string();
            }
            if (!ref.empty() && (ref == slot.key || std::find(slot.aliases.begin(), slot.aliases.end(), ref) != slot.aliases.end())) return true;
        }
        return false;
    };
    for (auto& [id, m] : runtime_materials_) if (m.material.is_graph() ? graph_samples(m.material) : samples(m.material.asset())) m.uploaded = 0;
    for (auto& [id, g] : graph_asset_materials_) if (graph_samples(g.shared->material)) { g.uploaded = 0; g.uploaded_epoch = 0; g.recorded = 0; }
    const MaterialTextureLoader load = [](const std::string&, assets::Image&) { return false; };
    const MaterialTextureImportLoader load_import = [this](const std::string& reference, MaterialTextureImport& out) {
        if (!textures_->has_sampler_settings(reference)) return false;
        out.sampler = textures_->sampler_settings(reference);
        return true;
    };
    for (auto& [id, a] : asset_materials_) {
        if (!samples(a.shared->material.asset())) continue;
        const auto prev_it = material_binding_.find(id);
        const std::uint32_t prev_index = prev_it != material_binding_.end() ? prev_it->second : 0xFFFFFFFFu;
        const std::uint64_t prev_rev = prev_index != 0xFFFFFFFFu ? materials_->revision(prev_index) : 0u;
        std::vector<std::string> issues;
        const std::uint32_t index = add_material_asset(*materials_, *textures_, a.key, a.shared->material.resolved(), load, issues, {}, load_import);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "material " + a.key + ": " + i);
        if (index != 0xFFFFFFFFu && (prev_index != index || materials_->revision(index) != prev_rev)) bind_material(id, index);
        a.uploaded = a.shared->material.version();
        a.uploaded_epoch = a.shared->epoch;
    }
    for (auto& [k, d] : derived_materials_) d.version = 0;
    for (auto& [k, o] : graph_instance_overrides_) o.version = 0;
}

void Renderer::trim_camera_graphs(std::uint32_t idle_frames) noexcept {
    for (const std::unique_ptr<rg::Graph>& g : camera_graphs_) if (g) g->trim(idle_frames);
}

void Renderer::release_idle_camera_graphs() noexcept {
    for (const std::unique_ptr<rg::Graph>& g : camera_graphs_) if (g) g->release_idle();
    sun_visibility_release_idle();
}

void Renderer::share_content() {
    const std::shared_ptr<SharedContent> shared = SharedContent::of(device_);
    meshes_->share(shared->pool);
    textures_->share(shared);
}

void Renderer::rest() noexcept {
    const auto drop = [&](r::TextureHandle& t) { if (t.valid()) device_.destroy(t); t = r::TextureHandle{}; };
    for (const std::unique_ptr<rg::Graph>& g : camera_graphs_) if (g) g->empty_heap();
    if (probe_graph_) probe_graph_->empty_heap();
    if (texture_draw_graph_) texture_draw_graph_->empty_heap();
    sun_visibility_release();
    release_temporal();
    if (contact_shadows_) contact_shadows_->release();
    for (const std::unique_ptr<RendererFeature>& f : features_) f->rest();
    for (ProceduralSource* s : procedural_sources_) s->rest();
    for (auto& [k, st] : screen_targets_) drop(st.texture);
    screen_targets_.clear();
    rest_decals();
    light_shafts_rest();
    // the suns' atlas draws every level again; the local lights' smaller one keeps its tiles, which would all draw in one frame
    drop(shadow_atlas_);
    drop(shadow_near_);
    shadow_atlas_size_ = shadow_near_side_ = 0;
}

void Renderer::release_unused_camera_graphs() noexcept {
    for (std::size_t i = camera_graph_count_; i < camera_graphs_.size(); ++i) if (camera_graphs_[i]) camera_graphs_[i]->release_transients();
}

rg::Graph& Renderer::next_camera_graph() JAGE_LIFETIMEBOUND {
    if (camera_graph_count_ == camera_graphs_.size()) camera_graphs_.push_back(std::make_unique<rg::Graph>(device_));
    rg::Graph& graph = *camera_graphs_[camera_graph_count_++];
    camera_graph_places_.resize(camera_graphs_.size(), 0);
    camera_graph_places_[camera_graph_count_ - 1] = 0;
    if (time_cameras_) graph.set_gpu_timing(rg::GpuTiming::On);
    // its transients alias what its last execute used: the GPU finishes that first, on every queue
    std::uint64_t last[3];
    for (int q = 0; q < 3; ++q) last[q] = graph.submitted(static_cast<r::QueueType>(q));
    graph.begin();
    for (int q = 0; q < 3; ++q) if (last[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), last[q]);
    return graph;
}

void Renderer::wait_for_cameras(rg::Graph& graph) const {
    for (int q = 0; q < 3; ++q) if (camera_submitted_[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), camera_submitted_[q]);
}

void Renderer::order_after(r::QueueType queue, std::uint64_t value) noexcept {
    const int q = static_cast<int>(queue);
    outside_submitted_[q] = std::max(outside_submitted_[q], value);
    outside_fresh_[q] = true;
    camera_submitted_[q] = std::max(camera_submitted_[q], value);
    ordered_after_[q] = std::max(ordered_after_[q], value);
}

void Renderer::fail_uploads(std::uint64_t first, std::uint64_t last) {
    if (first > last) return;
    const std::lock_guard lock(uploads_failed_mutex_);
    if (!uploads_failed_.empty() && uploads_failed_.back().second + 1 >= first) uploads_failed_.back().second = last;
    else {
        if (uploads_failed_.size() == kFailedUploadRanges) uploads_failed_.erase(uploads_failed_.begin());
        uploads_failed_.emplace_back(first, last);
    }
    uploads_failed_any_.store(true, std::memory_order_release);
}

bool Renderer::texture_upload_failed(std::uint64_t serial) const {
    if (!uploads_failed_any_.load(std::memory_order_acquire)) return false;
    const std::lock_guard lock(uploads_failed_mutex_);
    for (const auto& [first, last] : uploads_failed_) if (serial >= first && serial <= last) return true;
    return false;
}

void Renderer::submit_uploads() {
    textures_->tick();
    const std::uint64_t published = uploads_in_flight_.empty() ? uploads_completed_.load(std::memory_order_relaxed) : uploads_in_flight_.back().first;
    if ((!uploads_in_flight_.empty() || uploads_requested_ > published) && !device_.lost_reason().empty()) {
        // a lost device completes nothing: every upload not yet done ends as failed
        fail_uploads(uploads_completed_.load(std::memory_order_relaxed) + 1, uploads_requested_);
        uploads_in_flight_.clear();
        uploads_completed_.store(uploads_requested_, std::memory_order_release);
    }
    if (!uploads_in_flight_.empty()) {
        const std::uint64_t completed = device_.completed_value(r::QueueType::Graphics);
        std::size_t ended = 0;
        while (ended < uploads_in_flight_.size() && uploads_in_flight_[ended].second <= completed) ++ended;
        if (ended != 0) {
            uploads_completed_.store(uploads_in_flight_[ended - 1].first, std::memory_order_release);
            uploads_in_flight_.erase(uploads_in_flight_.begin(), uploads_in_flight_.begin() + static_cast<std::ptrdiff_t>(ended));
        }
    }
    if (!device_.takes_work()) return;  // what is staged stays until the pause after a hang is over
    if (!textures_->has_staged() && !textures_->has_pending_barriers()) {
        // an upload whose copies were dropped before a submit (its texture destroyed) waits for nothing more than the ones before it
        if (uploads_in_flight_.empty()) uploads_completed_.store(uploads_requested_, std::memory_order_release);
        else uploads_in_flight_.back().first = uploads_requested_;
        return;
    }
    const auto mip_start = textures_->streaming_upload() ? platform::thread_cpu_ns() : 0;
    std::size_t slot = upload_lists_.size();
    const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
    for (std::size_t i = 0; i < upload_lists_.size(); ++i) if (upload_lists_[i].second <= done) { slot = i; break; }
    if (slot == upload_lists_.size()) {
        r::CommandList* l = device_.create_command_list(r::QueueType::Graphics, "runtime-uploads");
        if (l == nullptr) return;
        upload_lists_.emplace_back(l, 0);
    }
    r::CommandList* cl = upload_lists_[slot].first;
    upload_staging_.clear();
    cl->begin();
    textures_->record_uploads(*cl, upload_staging_);
    const std::vector<r::TextureBarrier> fresh = textures_->pending_barriers();
    if (!fresh.empty()) cl->barrier(fresh, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t refused = device_.refused_submits();
    const std::uint64_t value = device_.submit(r::QueueType::Graphics, lists);
    upload_lists_[slot].second = value;
    textures_->uploads_submitted(value, device_.refused_submits() == refused);
    const std::uint64_t last = uploads_in_flight_.empty() ? uploads_completed_.load(std::memory_order_relaxed) : uploads_in_flight_.back().first;
    if (uploads_requested_ > last) {
        // a refused submit executed none of the copies: its uploads end with the value it signalled, as failed
        if (device_.refused_submits() != refused) fail_uploads(last + 1, uploads_requested_);
        uploads_in_flight_.emplace_back(uploads_requested_, value);
    }
    camera_submitted_[static_cast<int>(r::QueueType::Graphics)] = std::max(camera_submitted_[static_cast<int>(r::QueueType::Graphics)], value);
    for (const r::BufferHandle b : upload_staging_) device_.destroy(b);  // deferred by the frames in flight
    if (mip_start > 0) {
        mip_upload_ns_ += platform::thread_cpu_ns() - mip_start;
        core::counter("mip.upload_ns", "renderer", mip_upload_ns_);
    }
}

void Renderer::resolve_instance_materials() {
    const std::uint32_t fallback = materials_->default_material();
    derived_count_ = 0;
    row_signature_ = 0;
    overridden_rows_.clear();
    for (ExtractedInstance& e : extracted_) {
        const auto mb = material_binding_.find(e.material_key);
        if (mb == material_binding_.end() && e.material_key != 0 && !decal_material_binding_.contains(e.material_key)) {
            if (const auto sk = skyboxes_.find(e.material_key); sk != skyboxes_.end()) {
                if (skybox_mesh_warned_.insert(e.material_key).second)
                    core::emit(core::Severity::Warning, "renderer", "material " + format_object_id(e.material_key) + " (" + sk->second.shader + "): a sky material draws only as Environment.skybox, not on a MeshRenderer");
            } else if (core::is_script_local_id(e.material_key)) {
                warn_foreign_local(e.material_key, "MeshRenderer.material", "material");
            } else {
                note_missed(e.material_key, MissedAsset::Material);
            }
        }
        // a binding whose material was removed draws as an unbound one
        std::uint32_t bound = mb != material_binding_.end() && materials_->record(mb->second) != nullptr ? mb->second : fallback;
        // a sprite draws with a sprite material: another program's draws as the built-in one, reported once per world and material
        if (e.sprite_entry != 0 && program_of(materials_->shader_of(bound)) != kSpriteProgram && e.material_key != kSpriteMaskMaterialId) {
            if (const auto sb = material_binding_.find(kSpriteMaterialId); sb != material_binding_.end()) {
                if (mb != material_binding_.end() && sprite_material_warned_.insert(e.material_key).second)
                    core::emit(core::Severity::Warning, "renderer", "material " + format_object_id(e.material_key) + " (" + std::string(materials_->shader_of(bound)) + ") on a SpriteRenderer: a sprite draws with a JAGE/Sprite-Unlit material, the built-in one draws instead");
                bound = sb->second;
            }
        }
        e.graph_override = 0;
        if (e.impostor_key != 0 && e.override_block != 0 && impostor_override_warned_.insert(e.entity.id()).second)
            core::emit(core::Severity::Warning, "renderer", "entity " + std::to_string(e.entity.id()) + " carries a PropertyBlock override and an Impostor: per-instance overrides are not carried by the impostor");
        e.material = e.override_block != 0 ? resolve_material_override(bound, e.override_block, e.graph_override) : bound;
        if (e.override_block != 0 && !e.drawn) sign_row(e, core::hash_combine(e.material, e.graph_override));
        if (e.graph_override != 0) if (const auto o = graph_instance_overrides_.find({bound, e.override_block}); o != graph_instance_overrides_.end() && o->second.pass == resolve_pass_) overridden_rows_.push_back(static_cast<std::uint32_t>(&e - extracted_.data()));
        if (e.material == bound) continue;
        const std::uint32_t derived_slot = MaterialStore::gpu_index(e.material);
        if (material_stamp_.size() <= derived_slot) material_stamp_.resize(derived_slot + 1, 0);
        if (material_stamp_[derived_slot] != frame_) { material_stamp_[derived_slot] = frame_; ++derived_count_; }
    }
    ++resolve_pass_;
}

bool Renderer::render_camera_into(ecs::World& world, const ExtractedCamera& camera, r::TextureHandle target, r::ResourceState& state, const PixelRect& rect, std::uint32_t target_width, std::uint32_t target_height, const RenderSettings& settings) {
    JAGE_PROFILE_ZONE("camera-target", "renderer");
    const ExtractedCamera frame_camera = camera_;
    const ViewOverride frame_view = view_override_;
    RenderSettings cs = settings;
    cs.width = rect.width; cs.height = rect.height;
    cs.display_width = cs.display_height = 0;  // the frame's own, not this camera's
    LowerTemporal* lower = nullptr;
    if (camera.camera.target_texture.id == 0 && temporal_method(cs)) {
        lower = &lower_temporal_[camera.entity];
        if (lower->has_prev) {
            const schema::Vec3 delta{render_origin_.x - lower->origin.x, render_origin_.y - lower->origin.y, render_origin_.z - lower->origin.z};
            lower->prev_view_projection = lower->prev_view_projection * Mat4::translation(delta.x, delta.y, delta.z);
        }
        lower->origin = render_origin_;
        if (lower->has_prev && lower->epoch != camera.camera.history_epoch) lower->cut = true;
        lower->epoch = camera.camera.history_epoch;
        std::swap(temporal_, lower->state);
        std::swap(prev_view_projection_, lower->prev_view_projection);
        std::swap(prev_jitter_, lower->prev_jitter);
        std::swap(has_prev_camera_, lower->has_prev);
        std::swap(prev_jittered_, lower->prev_jittered);
        lower_temporal_cut_ = lower->cut;
    }
    screen_msaa_ = screen_samples(frame_camera);
    secondary_ = true;
    secondary_camera_ = camera;
    present_x_ = rect.x; present_y_ = rect.y;
    present_region_ = !(rect == PixelRect{0, 0, target_width, target_height});
    rg::Graph& graph = next_camera_graph();
    camera_graph_places_[camera_graph_count_ - 1] = ++further_cameras_;
    wait_for_cameras(graph);
    const rg::TextureId id = graph.import_texture(target, state, "camera-target");
    const std::size_t uploads = store_pending_.size();
    render(world, graph, id, cs);
    if (camera.camera.target_texture.id != 0) record_render_texture_mips(graph, id);
    graph.export_resource(id, r::ResourceState::ShaderRead);
    const bool ok = graph.compile();
    if (!ok) recover_store_uploads(uploads);  // the next camera of the frame writes what this one's upload carried
    if (ok) {
        graph.execute();
        state = r::ResourceState::ShaderRead;
        for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
    }
    if (lower != nullptr) {
        if (!ok && temporal_) temporal_->resolved = false;
        if (ok && temporal_) lower_temporal_bytes_ += temporal_->bytes;
        std::swap(temporal_, lower->state);
        std::swap(prev_view_projection_, lower->prev_view_projection);
        std::swap(prev_jitter_, lower->prev_jitter);
        std::swap(has_prev_camera_, lower->has_prev);
        std::swap(prev_jittered_, lower->prev_jittered);
        lower->cut = false;
        lower_temporal_cut_ = false;
    }
    secondary_ = false;
    restore_lamp_movers();
    present_x_ = present_y_ = 0;
    present_region_ = false;
    camera_ = frame_camera;
    view_override_ = frame_view;
    if (!ok) core::emit(core::Severity::Error, "renderer", "camera " + std::to_string(camera.entity) + ": render graph did not compile");
    return ok;
}

std::uint32_t Renderer::render_target_cameras(ecs::World& world, const RenderSettings& settings) {
    std::uint32_t n = 0;
    // nested renders never extract: the list stays as it is while they run
    for (std::size_t i = 0; i < extractor_.cameras.size(); ++i) {
        const ExtractedCamera& c = extractor_.cameras[i];
        if (c.camera.target_texture.id == 0) continue;
        const auto it = render_textures_.find(c.camera.target_texture.id);
        if (it == render_textures_.end()) {
            if (documents_awaited() != 0) continue;  // on its way with its scene's document
            if (!target_warned_[c.entity]) core::emit(core::Severity::Warning, "renderer", "camera " + std::to_string(c.entity) + ": its target texture is not bound (bind_render_texture), the camera does not render");
            target_warned_[c.entity] = true;
            continue;
        }
        RenderTextureSlot& s = it->second;
        if (!s.texture.valid() && !bind_render_texture(c.camera.target_texture.id, s.width, s.height)) continue;
        const PixelRect rect = camera_pixel_rect(c.camera, s.width, s.height);
        if (rect.width == 0 || rect.height == 0) continue;
        if (render_camera_into(world, c, s.texture, s.state, rect, s.width, s.height, settings)) {
            s.revision = ++draw_revision_;
            ++n;
            const std::scoped_lock lock(rendered_mutex_);
            rendered_cameras_.push_back(c.entity);
        }
    }
    return n;
}

void Renderer::queue_picture(std::shared_ptr<ViewPicture> picture) { pictures_.push_back(std::move(picture)); }

namespace {
constexpr std::int64_t kPicturePipelineWaitNs = 20'000'000'000;
// Where the second texture's rows begin in the read-back: whole 512 bytes, as Direct3D 12 places a copy
std::uint64_t second_at(std::uint32_t pitch, std::uint32_t rows) { return (static_cast<std::uint64_t>(pitch) * rows + 511) / 512 * 512; }
}  // namespace
void ViewPicture::encode() {
    if (half.empty()) return;
    static const std::vector<std::uint8_t> bytes = [] {
        std::vector<std::uint8_t> t(65536);
        for (std::uint32_t i = 0; i < 65536; ++i) {
            const float v = half_bits_to_float(static_cast<std::uint16_t>(i));
            t[i] = core::saturate_cast<std::uint8_t>(std::round(linear_to_srgb(std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : v > 0 ? 1.0f : 0.0f) * 255.0f));
        }
        return t;
    }();
    rgba.resize(half.size());
    for (std::size_t i = 0; i < half.size(); ++i) rgba[i] = (i & 3u) == 3u ? 255 : bytes[half[i]];
    half = {};
}
std::size_t Renderer::pictures_waiting() const noexcept {
    if (pictures_.empty() || !picture_reads_.empty()) return 0;  // the one on the GPU comes first
    const std::int64_t since = pictures_.front()->waits_since_ns;
    // held only for what the workers end by themselves: the rest takes a frame, and a view nobody sees draws none but for its pictures
    const bool held = since != 0 && pipeline_maker_ != nullptr && rhi::lazy_work().unfinished + threaded_jobs_unfinished() != 0;
    return held && platform::monotonic_ns() - since < kPicturePipelineWaitNs ? 0 : pictures_.size();
}

// One a frame, and none while the last one is still on the GPU: the frame's own view keeps its time.
void Renderer::render_picture(ecs::World& world, const RenderSettings& settings) {
    take_pictures();
    if (pictures_waiting() == 0 || !picture_reads_.empty() || secondary_ || capturing_) return;
    const std::int64_t start = platform::monotonic_ns();
    PictureRead read;
    read.picture = std::move(pictures_.front());
    pictures_.pop_front();
    ViewPicture& p = *read.picture;
    const auto fail = [&](std::string why) {
        const std::string lost = device_.lost_reason();
        p.error = lost.empty() ? std::move(why) : "the graphics device was lost: " + lost;
        p.ended = true;
        if (read.texture.valid()) device_.destroy(read.texture);
        if (read.buffer.valid()) device_.destroy(read.buffer);
    };
    r::TextureDesc td;
    td.width = p.width; td.height = p.height;
    const bool hdr = scene_hdr_active(settings);
    td.format = hdr ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;  // the frame's own: it is copied in
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    td.name = "picture";
    read.texture = device_.create_texture(td);
    r::ResourceState state = r::ResourceState::Common;
    RenderSettings rs = settings;
    rs.render_scale = 1;
    rs.debug_view = 0;
    drawing_picture_ = &p;
    const std::uint64_t asked = off_frame_work().asked;
    const bool drew = read.texture.valid() && render_camera_into(world, p.camera, read.texture, state, PixelRect{0, 0, p.width, p.height}, p.width, p.height, rs);
    drawing_picture_ = nullptr;
    if (!drew) { fail("the picture did not render"); return; }
    // the environment its first draw asked for, not the newest: one that changes every frame would hold it for ever
    if (rs.environment_beside && !p.environment) p.environment = env_asked_change_;
    const bool unlit = rs.environment_beside && (ambient_read_.buffer.valid() || (!rs.environment_amortised && static_cast<std::int32_t>(env_shown_change_ - *p.environment) < 0));
    const bool probes_due = rs.reflection_probes_beside && !rs.neutral_light && reflection_probes_due();
    if (rs.reflection_probes_beside && (!p.probes || probes_due)) p.probes = probe_asks_;
    const bool probes_open = probes_due || (rs.reflection_probes_beside && !rs.neutral_light && probe_captures_open(*p.probes));
    // one asked for and made while it was drawn is out of it too
    if (const rhi::LazyWork left = off_frame_work(); (unlit || probes_open || left.unfinished != 0 || left.asked != asked) && (p.waits_since_ns == 0 || start - p.waits_since_ns < kPicturePipelineWaitNs)) {
        if (p.waits_since_ns == 0) p.waits_since_ns = start;
        p.texture = p.second = {};
        device_.destroy(read.texture);
        pictures_.push_front(std::move(read.picture));
        return;
    }
    if (p.words && (!p.texture.valid() || (p.two && !p.second.valid()))) { fail("the picture's words were not drawn"); return; }
    if (!p.words) { p.x = p.y = 0; p.rect_width = p.width; p.rect_height = p.height; }
    read.texel = hdr && !p.words ? 8 : 4;
    read.pitch = r::texture_copy_pitch(p.rect_width * read.texel);
    r::BufferDesc bd;
    const bool two = p.words && p.two;
    bd.size = static_cast<std::uint64_t>(read.pitch) * p.rect_height + (two ? second_at(read.pitch, p.rect_height) : 0);
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "picture-readback";
    read.buffer = device_.create_buffer(bd);
    read.list = read.buffer.valid() ? device_.create_command_list(r::QueueType::Graphics, "picture-readback") : nullptr;
    if (read.list == nullptr) { fail("the picture cannot be read back"); return; }
    read.list->begin();
    const r::TextureBarrier to_copy[] = {{read.texture, state, r::ResourceState::CopySource}};
    read.list->barrier(to_copy, {});
    r::TextureRegion region;
    region.x = p.x; region.y = p.y; region.width = p.rect_width; region.height = p.rect_height;
    read.list->copy_texture_to_buffer(p.words ? p.texture : read.texture, region, read.buffer, 0, read.pitch);
    if (two) read.list->copy_texture_to_buffer(p.second, region, read.buffer, second_at(read.pitch, p.rect_height), read.pitch);
    read.list->end();
    for (int q = 0; q < 3; ++q) if (camera_submitted_[q] != 0 && static_cast<r::QueueType>(q) != r::QueueType::Graphics) device_.queue_wait(r::QueueType::Graphics, static_cast<r::QueueType>(q), camera_submitted_[q]);
    r::CommandList* lists[] = {read.list};
    read.value = device_.submit(r::QueueType::Graphics, lists);
    p.cpu_ms = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
    picture_reads_.push_back(std::move(read));
}

void Renderer::take_pictures() { end_picture_reads(false); }

void Renderer::fail_pictures(const std::string& why) {
    const std::string lost = device_.lost_reason();
    for (const std::shared_ptr<ViewPicture>& p : std::exchange(pictures_, {})) { p->error = lost.empty() ? why : "the graphics device was lost: " + lost; p->ended = true; }
}

void Renderer::end_picture_reads(bool wait) {
    for (std::size_t i = 0; i < picture_reads_.size();) {
        PictureRead& read = picture_reads_[i];
        if (wait) device_.wait(r::QueueType::Graphics, read.value);
        else if (device_.completed_value(r::QueueType::Graphics) < read.value) { ++i; continue; }
        ViewPicture& p = *read.picture;
        const std::string lost = device_.lost_reason();  // nothing drawn may be in its buffers, which a pick would take for no hit
        const auto* bytes = lost.empty() ? static_cast<const std::uint8_t*>(device_.map(read.buffer)) : nullptr;
        const std::size_t row = static_cast<std::size_t>(p.rect_width) * read.texel;
        if (bytes != nullptr) {
            const std::size_t texels = static_cast<std::size_t>(p.rect_width) * p.rect_height;
            if (p.words) p.read.resize(texels); else if (read.texel == 8) p.half.resize(texels * 4); else p.rgba.resize(texels * 4);
            std::uint8_t* to = p.words ? reinterpret_cast<std::uint8_t*>(p.read.data()) : read.texel == 8 ? reinterpret_cast<std::uint8_t*>(p.half.data()) : p.rgba.data();
            for (std::uint32_t y = 0; y < p.rect_height; ++y) std::memcpy(to + y * row, bytes + static_cast<std::size_t>(y) * read.pitch, row);
            if (p.words && p.two) {
                p.read_second.resize(texels);
                const std::uint8_t* const from = bytes + second_at(read.pitch, p.rect_height);
                for (std::uint32_t y = 0; y < p.rect_height; ++y) std::memcpy(p.read_second.data() + static_cast<std::size_t>(y) * p.rect_width, from + static_cast<std::size_t>(y) * read.pitch, row);
            }
        } else p.error = lost.empty() ? "the picture could not be read" : "the graphics device was lost: " + lost;
        if (lost.empty()) device_.unmap(read.buffer);
        device_.destroy_command_list(read.list);
        device_.destroy(read.buffer);
        device_.destroy(read.texture);
        p.ended = true;
        picture_reads_.erase(picture_reads_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (wait) fail_pictures("the renderer ended");
}

std::vector<std::uint64_t> Renderer::take_rendered_cameras() {
    const std::scoped_lock lock(rendered_mutex_);
    return std::exchange(rendered_cameras_, {});
}

bool Renderer::render_secondary_camera(ecs::World& world, const ExtractedCamera& camera, r::TextureHandle target, r::ResourceState& state, std::uint32_t width, std::uint32_t height, const RenderSettings& settings) {
    if (!ready_ || !camera.valid || !target.valid() || width == 0 || height == 0) return false;
    const RenderStats keep_stats = stats_;
    const bool keep_env = env_in_frame_;
    env_in_frame_ = true;
    ExtractedCamera from = camera;  // the frame's instances and lights already stand relative to the render origin
    from.world.m[12] -= render_origin_.x; from.world.m[13] -= render_origin_.y; from.world.m[14] -= render_origin_.z;
    const bool ok = render_camera_into(world, from, target, state, PixelRect{0, 0, width, height}, width, height, settings);
    env_in_frame_ = keep_env;
    stats_ = keep_stats;
    return ok;
}

bool Renderer::render_camera(ecs::World& world, ecs::Entity camera, const RenderSettings& asked) {
    if (!ready_) return false;
    RenderSettings settings = asked;
    if (next_settings_ && drawn_settings_ && next_settings_->keyed == keyed_settings(asked)) drawn_settings_->apply(settings);
    settings.upscaler = UpscalerBackend::None;
    begin_frame(world, settings, camera.id());
    bool ok = false;
    for (std::size_t i = 0; i < extractor_.cameras.size() && !ok; ++i) {
        const ExtractedCamera& c = extractor_.cameras[i];
        if (c.entity != camera.id()) continue;
        const auto it = render_textures_.find(c.camera.target_texture.id);
        if (it == render_textures_.end()) break;
        if (!it->second.texture.valid() && !bind_render_texture(c.camera.target_texture.id, it->second.width, it->second.height)) break;
        const PixelRect rect = camera_pixel_rect(c.camera, it->second.width, it->second.height);
        if (rect.width > 0 && rect.height > 0) ok = render_camera_into(world, c, it->second.texture, it->second.state, rect, it->second.width, it->second.height, settings);
        if (ok) {
            it->second.revision = ++draw_revision_;
            stats_.cameras = 1;
            for (int q = 0; q < 3; ++q)
                if (camera_submitted_[q] != 0) order_after(static_cast<r::QueueType>(q), camera_submitted_[q]);
        }
    }
    return ok;
}

bool Renderer::read_region(r::TextureHandle texture, r::ResourceState state, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::vector<float>& rgba, bool wide) {
    if (!texture.valid() || width == 0 || height == 0) return false;
    JAGE_PROFILE_ZONE("render-texture-readback", "renderer");
    const r::Format fmt = device_.texture_desc(texture).format;
    const bool srgb8 = fmt == r::Format::RGBA8Srgb;
    const bool unorm8 = fmt == r::Format::RGBA8Unorm;
    const std::uint32_t bpp = r::format_bytes_per_block(fmt);
    r::BufferDesc rb;
    const std::uint32_t row = width * bpp, pitch = r::texture_copy_pitch(row);
    rb.size = static_cast<std::uint64_t>(pitch) * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "render-texture-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "render-texture-readback");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{texture, state, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion region;
    region.x = x; region.y = y; region.width = width; region.height = height;
    cl->copy_texture_to_buffer(texture, region, readback, 0, pitch);
    const r::TextureBarrier back[] = {{texture, r::ResourceState::CopySource, state}};
    cl->barrier(back, {});
    cl->end();
    // the cameras' copies run on the copy queue: the readback waits for them on the GPU, then the CPU waits for the readback
    for (int q = 0; q < 3; ++q) if (camera_submitted_[q] != 0 && static_cast<r::QueueType>(q) != r::QueueType::Graphics) device_.queue_wait(r::QueueType::Graphics, static_cast<r::QueueType>(q), camera_submitted_[q]);
    r::CommandList* lists[] = {cl};
    device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
    rgba.assign(static_cast<std::size_t>(width) * height * 4, 0.0f);
    const void* p = device_.map(readback);
    if (p != nullptr) {
        for (std::uint32_t yy = 0; yy < height; ++yy) {
            const std::uint8_t* src = static_cast<const std::uint8_t*>(p) + static_cast<std::size_t>(yy) * pitch;
            if (texture_format_channels(fmt) < 4) {
                for (std::size_t xx = 0; xx < width; ++xx) {
                    const auto v = load_texel(fmt, src + xx * bpp);
                    float* to = rgba.data() + (static_cast<std::size_t>(yy) * width + xx) * 4;
                    to[0] = v.r; to[1] = v.g; to[2] = v.b; to[3] = v.a;
                }
                continue;
            }
            if (wide || fmt == r::Format::RGBA32Float) { std::memcpy(rgba.data() + static_cast<std::size_t>(yy) * width * 4, src, static_cast<std::size_t>(width) * 16); continue; }
            if (srgb8 || unorm8) {
                for (std::uint32_t i = 0; i < width * 4; ++i) {
                    const float v = static_cast<float>(src[i]) / 255.0f;
                    rgba[static_cast<std::size_t>(yy) * width * 4 + i] = (srgb8 && (i & 3u) < 3u) ? assets::srgb_to_linear(v) : v;
                }
                continue;
            }
            const auto* half = reinterpret_cast<const std::uint16_t*>(src);
            for (std::uint32_t i = 0; i < width * 4; ++i) rgba[static_cast<std::size_t>(yy) * width * 4 + i] = half_bits_to_float(half[i]);
        }
    }
    device_.unmap(readback);
    device_.destroy_command_list(cl);
    device_.destroy(readback);
    return p != nullptr;
}

bool Renderer::read_render_texture(std::uint64_t id, assets::Image& out) {
    apply_staged_texture_draws();
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end()) return false;
    std::vector<float> rgba;
    if (!read_region(it->second.texture, it->second.state, 0, 0, it->second.width, it->second.height, rgba)) return false;
    out = assets::Image{};
    out.width = it->second.width; out.height = it->second.height;
    out.format = assets::PixelFormat::RGBA32F;
    out.srgb = false;
    out.pixels.resize(rgba.size() * 4);
    std::memcpy(out.pixels.data(), rgba.data(), out.pixels.size());
    return true;
}

bool Renderer::read_pixels(std::uint64_t render_texture, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::uint64_t texture, std::uint32_t dst_x, std::uint32_t dst_y) {
    apply_staged_texture_draws();
    const auto rt = render_textures_.find(render_texture);
    const auto tt = runtime_textures_.find(texture);
    if (rt == render_textures_.end() || tt == runtime_textures_.end()) return false;
    if (x > rt->second.width || y > rt->second.height || width > rt->second.width - x || height > rt->second.height - y) { core::emit(core::Severity::Error, "renderer", "read_pixels: the rect leaves the render texture"); return false; }
    std::vector<float> rgba;
    if (!read_region(rt->second.texture, rt->second.state, x, y, width, height, rgba)) return false;
    RuntimeTexture& t = tt->second.texture;
    const bool encode = t.format() == TextureFormat::RGBA8 && !t.linear();
    for (std::uint32_t yy = 0; yy < height && dst_y < t.height() && yy < t.height() - dst_y; ++yy) {
        for (std::uint32_t xx = 0; xx < width && dst_x < t.width() && xx < t.width() - dst_x; ++xx) {
            const float* p = rgba.data() + (static_cast<std::size_t>(yy) * width + xx) * 4;
            const schema::Color c = encode ? schema::Color{linear_to_srgb(p[0]), linear_to_srgb(p[1]), linear_to_srgb(p[2]), p[3]} : schema::Color{p[0], p[1], p[2], p[3]};
            t.set_pixel(dst_x + xx, dst_y + yy, c);
        }
    }
    return true;
}

void Renderer::prepare_texture_copies() {
    for (const PostProgram* program : {opaque_copy_program_[0], blit_premultiply_program_}) if (program != nullptr) (void)program->pipeline();
    (void)ensure_texture_draw_pipelines();
}

bool Renderer::blit(std::uint64_t source, std::uint64_t dest) {
    apply_staged_texture_draws();
    if (!ready_ || opaque_copy_program_[0] == nullptr || blit_premultiply_program_ == nullptr) return false;
    const auto dit = render_textures_.find(dest);
    if (dit == render_textures_.end()) return false;
    if (!dit->second.texture.valid() && !bind_render_texture(dest, dit->second.width, dit->second.height)) return false;
    if (source == dest) return true;
    r::TextureHandle src_tex;
    r::ResourceState src_state = r::ResourceState::ShaderRead;
    RenderTextureSlot* src_rt = nullptr;
    RuntimeTextureSlot* src_drawn = nullptr;
    bool src_premul = false;
    std::uint32_t src_w = 0, src_h = 0;
    if (const auto tit = runtime_textures_.find(source); tit != runtime_textures_.end()) {
        const std::string key = texture_reference(source);
        if (tit->second.drawable && tit->second.gpu_texture.valid() && tit->second.uploaded_pixels_version == tit->second.texture.pixels_version()
            && tit->second.gpu_width == tit->second.texture.width() && tit->second.gpu_height == tit->second.texture.height()) {
            src_drawn = &tit->second;
            src_tex = src_drawn->gpu_texture;
            src_state = src_drawn->state;
            src_w = src_drawn->gpu_width;
            src_h = src_drawn->gpu_height;
            src_premul = textures_->premultiplied(key);
        } else {
            if (textures_->find(key) == 0 && !apply_texture(source)) return false;
            submit_uploads();
            src_tex = textures_->texture(key);
            src_w = tit->second.texture.width();
            src_h = tit->second.texture.height();
            src_premul = textures_->premultiplied(key);
        }
    } else if (const auto sit = render_textures_.find(source); sit != render_textures_.end()) {
        src_rt = &sit->second;
        if (!src_rt->texture.valid() && !bind_render_texture(source, src_rt->width, src_rt->height)) return false;
        src_tex = src_rt->texture;
        src_state = src_rt->state;
        src_w = src_rt->width;
        src_h = src_rt->height;
        src_premul = true;
    } else {
        return false;
    }
    if (!src_tex.valid() || src_w == 0 || src_h == 0) return false;
    RenderTextureSlot& dst = dit->second;
    rg::Graph& graph = next_camera_graph();
    wait_for_cameras(graph);
    const rg::TextureId src_id = graph.import_texture(src_tex, src_state, "blit-source");
    const rg::TextureId dst_id = graph.import_texture(dst.texture, dst.state, "blit-dest");
    const float tw = 1.0f / static_cast<float>(src_w), th = 1.0f / static_cast<float>(src_h);
    // a render texture holds premultiplied alpha: a straight texture is multiplied on the way, a premultiplied texture copied
    PostProgram* copy = src_premul ? opaque_copy_program_[0] : blit_premultiply_program_;
    if (texture_layout(dst.format).channels < 4) {
        std::string error;
        copy = fullscreen_program("scene_copy.slang", src_premul ? "fsCopy" : "fsCopyPremultiply", device_.texture_desc(dst.texture).format, 1, Blend::None, error);
        if (!copy) { core::emit(core::Severity::Error, "renderer", "texture blit: " + error); return false; }
    }
    rg::PassDesc pass;
    pass.name = "texture-blit";
    rg::PassAttachment att;
    att.texture = dst_id;
    att.load = r::LoadOp::DontCare;
    att.store = r::StoreOp::Store;
    pass.colors = {att};
    pass.reads = {rg::ResourceUse{src_id, rg::Access::ShaderRead}};
    pass.execute = [this, copy, src_id, tw, th, w = dst.width, h = dst.height](rg::PassContext& ctx) {
        const auto pipeline = copy->pipeline();
        if (!pipeline.valid()) return;
        std::uint32_t index = device_.bindless_index(ctx.texture(src_id));
        BindlessWindowTracker windows(ctx.list, nullptr);
        const auto& caps = device_.capabilities();
        if (index >= caps.bindless_global) {
            std::uint32_t* fields[] = {&index};
            const auto& registry = materials_->window_registry();
            windows.use(registry->per_set() ? registry->place(fields, WindowRegistry::Holder::TextureDraw) : r::bindless_window(index, caps));
        }
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipeline);
        struct P { std::uint32_t source, sampler; float texel[2]; float offset, pad[3]; } p{index, sampler_index(true, false), {tw, th}, 0.0f, {0, 0, 0}};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(pass));
    graph.export_resource(src_id, r::ResourceState::ShaderRead);
    record_render_texture_mips(graph, dst_id);
    graph.export_resource(dst_id, r::ResourceState::ShaderRead);
    if (!graph.compile()) return false;
    graph.execute();
    if (src_rt != nullptr) src_rt->state = r::ResourceState::ShaderRead;
    if (src_drawn != nullptr) src_drawn->state = r::ResourceState::ShaderRead;
    dst.state = r::ResourceState::ShaderRead;
    dst.revision = ++draw_revision_;
    for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
    return true;
}

// ---- runtime meshes ---------------------------------------------------------------

std::uint64_t Renderer::create_mesh(std::string_view name, std::uint64_t id) {
    if (id == 0) id = runtime_id("mesh", name);
    runtime_meshes_[id].name = std::string(name);
    note_run_time_id(id, true);
    set_object_name(id, name);
    return id;
}

DynamicMesh* Renderer::dynamic_mesh(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND {
    const auto it = runtime_meshes_.find(id);
    return it == runtime_meshes_.end() ? nullptr : &it->second.mesh;
}

bool Renderer::destroy_mesh(std::uint64_t id) {
    const auto it = runtime_meshes_.find(id);
    if (it == runtime_meshes_.end()) return false;
    for (std::size_t i = 0; i < it->second.store.size(); ++i) { binding_serial_ += mesh_binding_.erase(submesh_id(id, static_cast<std::uint32_t>(i))); meshes_->release(it->second.store[i]); }
    if (it->second.vertices.valid()) device_.destroy(it->second.vertices);
    if (it->second.splat.valid()) device_.destroy(it->second.splat);
    if (it->second.shadow.valid()) device_.destroy(it->second.shadow);
    runtime_meshes_.erase(it);
    object_names_.erase(id);
    forget_run_time_parts(id);
    note_run_time_id(id, false);
    return true;
}


// ---- runtime textures -------------------------------------------------------------

std::uint64_t Renderer::create_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear, bool mip_chain, std::uint64_t id) {
    if (width == 0 || height == 0) return 0;
    const std::uint64_t made = make_texture(id != 0 ? id : runtime_id("texture", name), width, height, format, linear, mip_chain);
    if (made != 0) set_object_name(made, name);
    return made;
}

std::uint64_t Renderer::create_internal_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear, bool mip_chain) {
    if (width == 0 || height == 0) return 0;
    const std::uint64_t id = core::fnv1a64("jage-internal/texture/" + std::string(name));
    return make_texture(id == 0 ? 1 : id, width, height, format, linear, mip_chain);
}

std::uint64_t Renderer::make_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear, bool mip_chain) {
    const bool again = runtime_textures_.contains(id);
    RuntimeTextureSlot& s = runtime_textures_[id];
    s.texture = RuntimeTexture(width, height, format, linear);
    s.mip_chain = mip_chain;
    if (again) s.texture.mark_cleared();  // an id made again clears the texels its GPU texture holds
    if (!apply_texture(id)) { runtime_textures_.erase(id); return 0; }
    return id;
}

RuntimeTexture* Renderer::runtime_texture(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND {
    const auto it = runtime_textures_.find(id);
    return it == runtime_textures_.end() ? nullptr : &it->second.texture;
}

namespace {
// The mean of a one-level runtime texture as sums over tiles of 64 texels a side: an apply sums the tiles its block touches again.
constexpr std::uint32_t kMeanTile = 64;
constexpr double kMeanOne = 16777216.0;
constexpr std::size_t kMeanTilesInline = 16;
TextureMean tile_mean(std::vector<std::array<double, 4>>& tiles, const RuntimeTexture& t, bool srgb, const TextureRect& rect, std::uint8_t fill_alpha) {
    // sRGB to linear in 24-bit fixed point: integer sums, a few cycles a texel
    static const std::array<std::uint32_t, 256> decode = [] {
        std::array<std::uint32_t, 256> v{};
        for (std::size_t c = 0; c < v.size(); ++c) v[c] = core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(assets::srgb_to_linear(static_cast<float>(c) / 255.0f)) * kMeanOne));
        return v;
    }();
    const std::uint32_t w = t.width(), h = t.height(), across = (w + kMeanTile - 1) / kMeanTile, down = (h + kMeanTile - 1) / kMeanTile;
    const auto layout = texture_layout(t.format());
    const bool floats = t.format() == TextureFormat::RGBAFloat;
    const std::uint8_t* bytes = t.bytes().data();
    const bool fresh = tiles.size() != static_cast<std::size_t>(across) * down;
    if (fresh) tiles.assign(static_cast<std::size_t>(across) * down, {});
    std::vector<std::uint32_t> touched;
    for (std::uint32_t ty = 0; ty < down; ++ty) {
        for (std::uint32_t tx = 0; tx < across; ++tx) {
            const std::uint32_t x0 = tx * kMeanTile, y0 = ty * kMeanTile, x1 = std::min(w, x0 + kMeanTile), y1 = std::min(h, y0 + kMeanTile);
            if (rect.x < x1 && rect.y < y1 && rect.x + rect.width > x0 && rect.y + rect.height > y0) touched.push_back(ty * across + tx);
            // a tile no apply summed yet holds the fill
            else if (fresh) tiles[static_cast<std::size_t>(ty) * across + tx] = {0, 0, 0, static_cast<double>(x1 - x0) * (y1 - y0) * (static_cast<double>(fill_alpha) / 255.0)};
        }
    }
    const auto sum_tiles = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            const std::uint32_t tx = touched[i] % across, ty = touched[i] / across;
            const std::uint32_t x0 = tx * kMeanTile, y0 = ty * kMeanTile, x1 = std::min(w, x0 + kMeanTile), y1 = std::min(h, y0 + kMeanTile);
            std::array<double, 4> sum = {0, 0, 0, 0};
            std::uint64_t whole[4] = {0, 0, 0, 0};
            for (std::uint32_t y = y0; y < y1; ++y) {
                const std::uint8_t* p = bytes + (static_cast<std::size_t>(y) * w + x0) * layout.bytes;
                if (layout.channels < 4) {
                    for (std::uint32_t x = x0; x < x1; ++x, p += layout.bytes) {
                        const auto v = load_texel(layout.storage, p);
                        if (std::isfinite(v.r)) sum[0] += static_cast<double>(v.r);
                        if (std::isfinite(v.g)) sum[1] += static_cast<double>(v.g);
                    }
                    sum[3] += x1 - x0;
                } else if (floats) {
                    for (std::uint32_t x = x0; x < x1; ++x, p += 16) {
                        float v[4];
                        std::memcpy(v, p, 16);
                        for (std::size_t c = 0; c < 4; ++c) if (std::isfinite(v[c])) sum[c] += static_cast<double>(v[c]);
                    }
                } else if (srgb) {
                    for (std::uint32_t x = x0; x < x1; ++x, p += 4) { whole[0] += decode[p[0]]; whole[1] += decode[p[1]]; whole[2] += decode[p[2]]; whole[3] += p[3]; }
                } else {
                    for (std::uint32_t x = x0; x < x1; ++x, p += 4) { whole[0] += p[0]; whole[1] += p[1]; whole[2] += p[2]; whole[3] += p[3]; }
                }
            }
            if (!floats && layout.channels == 4) for (std::size_t c = 0; c < 4; ++c) sum[c] = static_cast<double>(whole[c]) / (srgb && c < 3 ? kMeanOne : 255.0);
            tiles[touched[i]] = sum;
        }
    };
    // each tile's sum is its own, so the workers share a large block and the result is the same with any number of them
    if (touched.size() >= kMeanTilesInline * 2 && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "runtime-texture-mean";
        pf.subsystem = "renderer";
        pf.count = touched.size();
        pf.batch = kMeanTilesInline;
        pf.signal = &done;
        pf.fn = sum_tiles;
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    } else {
        sum_tiles(0, touched.size());
    }
    double total[4] = {0, 0, 0, 0};
    for (const std::array<double, 4>& sum : tiles) for (std::size_t c = 0; c < 4; ++c) total[c] += sum[c];
    TextureMean mean;
    for (std::size_t c = 0; c < 4; ++c) mean.rgba[c] = static_cast<float>(total[c] / (static_cast<double>(w) * h));
    mean.known = true;
    return mean;
}
}  // namespace

bool Renderer::apply_texture(std::uint64_t id) { return apply_texture_block(id, nullptr); }
bool Renderer::apply_texture(std::uint64_t id, const TextureRect& block) { return apply_texture_block(id, &block); }

bool Renderer::apply_texture_block(std::uint64_t id, const TextureRect* block) {
    const auto it = runtime_textures_.find(id);
    if (it == runtime_textures_.end()) return false;
    RuntimeTextureSlot& s = it->second;
    const std::string key = texture_reference(id);
    const std::uint32_t width = s.texture.width(), height = s.texture.height();
    const auto layout = texture_layout(s.texture.format());
    const auto format = textures_->runtime_format(s.texture.format(), s.texture.linear(), false);
    if (format == r::Format::Unknown) { core::emit(core::Severity::Error, "renderer", "runtime texture: no filterable format for the requested channels"); return false; }
    const bool srgb = format == r::Format::RGBA8Srgb;
    const std::uint32_t levels = s.mip_chain ? static_cast<std::uint32_t>(std::bit_width(std::max(width, height))) : 1u;
    const bool sampler_changed = !(textures_->sampler_settings(key) == s.texture.sampler);
    textures_->set_sampler_settings(key, s.texture.sampler);
    // staged: the copy is recorded at the next frame start, no CPU wait
    const bool fits = !s.drawable && textures_->find(key) != 0 && textures_->size(key) == std::array<std::uint32_t, 2>{width, height}
        && textures_->mip_count(key) == levels && textures_->format(key) == format;
    bool replaced = false, staged = false;
    const std::array<std::uint8_t, 4> fill = {0, 0, 0, static_cast<std::uint8_t>(layout.channels < 4 ? 255 : 0)};
    if (!fits) {
        // a first apply, a promoted runtime texture reverting to CPU pixels, or a new size or format (load_image): made filled, no texel copied
        replaced = textures_->remove(key);
        if (textures_->add_filled(key, width, height, levels, format, fill) == 0) { core::emit(core::Severity::Error, "renderer", "runtime texture " + format_object_id(id) + ": upload failed"); return false; }
        s.mean_tiles.clear();
        staged = true;
    }
    TextureRect rect = !fits ? (s.texture.blank() ? TextureRect{} : TextureRect{0, 0, width, height}) : s.texture.dirty();
    if (fits && block != nullptr) {
        rect = TextureRect{};
        if (block->x < width && block->y < height) rect = TextureRect{block->x, block->y, std::min(block->width, width - block->x), std::min(block->height, height - block->y)};
    }
    if (fits && s.texture.blank() && !s.texture.dirty().empty()) {
        // made again or resized and not written since: the fill again, no texel from the CPU
        if (!textures_->fill(key, fill)) { core::emit(core::Severity::Error, "renderer", "runtime texture " + format_object_id(id) + ": upload failed"); return false; }
        s.mean_tiles.clear();
        rect = TextureRect{0, 0, width, height};
        staged = true;
    } else if (!rect.empty() && s.mip_chain) {
        // every level is filtered again from the whole of level 0
        const assets::Image base = s.texture.image();
        assets::MipSettings ms;
        ms.edge_u = s.texture.sampler.wrap_u; ms.edge_v = s.texture.sampler.wrap_v;
        const assets::MipBuildScope mip_scope(assets::MipBuildCause::RuntimeTexture);
        const std::vector<assets::Image> mips = assets::build_mips(base, assets::TextureRole::Color, 0, ms);
        if (!textures_->update(key, mips)) { core::emit(core::Severity::Error, "renderer", "runtime texture " + format_object_id(id) + ": upload failed"); return false; }
        rect = TextureRect{0, 0, width, height};
        staged = true;
    } else if (!rect.empty()) {
        const std::size_t texel = layout.bytes, row = static_cast<std::size_t>(width) * texel;
        const std::uint8_t* from = s.texture.bytes().data() + static_cast<std::size_t>(rect.y) * row + static_cast<std::size_t>(rect.x) * texel;
        if (!textures_->update_region(key, rect.x, rect.y, rect.width, rect.height, from, row, s.texture.format())) { core::emit(core::Severity::Error, "renderer", "runtime texture " + format_object_id(id) + ": upload failed"); return false; }
        textures_->set_mean(key, tile_mean(s.mean_tiles, s.texture, srgb, rect, fill[3]));
        staged = true;
    }
    const TextureRect dirty = s.texture.dirty();
    // a texture made new holds every texel of the CPU's, written or blank
    if (!fits || dirty.empty() || (rect.x <= dirty.x && rect.y <= dirty.y && rect.x + rect.width >= dirty.x + dirty.width && rect.y + rect.height >= dirty.y + dirty.height)) {
        s.texture.clear_dirty();
        s.uploaded_pixels_version = s.texture.pixels_version();
    }
    if (staged) { ++uploads_requested_; ++s.uploads; }
    s.drawable = false;
    s.gpu_texture = {};
    s.state = r::ResourceState::Common;
    s.gpu_width = width;
    s.gpu_height = height;
    s.index = textures_->find(key);
    refresh_texture_users(key, s.index, replaced, sampler_changed, width, height);
    return true;
}

void Renderer::refresh_texture_users(std::string_view key, std::uint32_t index, bool replaced, bool sampler_changed, std::uint32_t width, std::uint32_t height) {
    if (!replaced && !sampler_changed) return;
    if (key.empty()) return;
    auto uses_key = [&](const RuntimeMaterial& m) {
        if (m.is_graph()) {
            const core::json::Value* t = m.graph_material().find("textures");
            if (t == nullptr || t->type() != core::json::Type::Object) return false;
            for (const auto& [prop, ref] : t->as_object()) {
                if (ref.type() == core::json::Type::String && ref.as_string() == key) return true;
                if (ref.type() == core::json::Type::Object) {
                    if (const core::json::Value* tv = ref.find("texture"); tv != nullptr && tv->type() == core::json::Type::String && tv->as_string() == key) return true;
                }
            }
            return false;
        }
        for (const auto& [prop, ref] : m.asset().textures) if (ref == key) return true;
        return false;
    };
    for (auto& [mid, m] : runtime_materials_) if (uses_key(m.material)) m.uploaded = 0;
    for (auto& [aid, a] : asset_materials_) if (uses_key(a.shared->material)) { a.uploaded = 0; a.uploaded_epoch = 0; }
    for (auto& [gid, g] : graph_asset_materials_) if (uses_key(g.shared->material)) { g.uploaded = 0; g.uploaded_epoch = 0; g.recorded = 0; }
    if (materials_) materials_->refresh_texture(key, *textures_);
    if (decal_materials_) decal_materials_->refresh_texture(key, *textures_);
    for (auto& [k, d] : derived_materials_) {
        const auto bit = property_blocks_.find(k.second);
        if (bit == property_blocks_.end()) continue;
        for (const auto& [prop, val] : bit->second.values()) {
            if (const auto* ref = std::get_if<std::string>(&val); ref != nullptr && *ref == key) { d.version = 0; break; }
        }
    }
    const std::uint32_t resolved = textures_->has_sampler_settings(key) ? textures_->material_sampler(textures_->sampler_settings(key), key) : textures_->sampler();
    const bool premul = textures_->premultiplied(key);
    for (auto& [name, g] : global_texture_bindings_) {
        if (g.key != key) continue;
        if (replaced) { g.texture = index; g.width = width; g.height = height; }
        const std::span<const std::uint32_t> cur = materials_->global_words(name);
        const std::uint32_t sampler = g.explicit_sampler && cur.size() >= 2 ? cur[1] : resolved;
        write_global_texture(name, g.texture, sampler, g.width, g.height, premul);
    }
}

bool Renderer::set_texture_sampler(std::uint64_t id, const assets::SamplerSettings& sampler) {
    if (const auto it = runtime_textures_.find(id); it != runtime_textures_.end()) {
        RuntimeTextureSlot& s = it->second;
        const std::string key = texture_reference(id);
        s.texture.sampler = sampler;
        s.texture.touch();
        const bool changed = !(textures_->sampler_settings(key) == sampler);
        textures_->set_sampler_settings(key, sampler);
        refresh_texture_users(key, s.index, false, changed, s.texture.width(), s.texture.height());
        return true;
    }
    if (const auto it = render_textures_.find(id); it != render_textures_.end()) {
        RenderTextureSlot& s = it->second;
        const bool changed = !(s.sampler == sampler) || !(textures_->sampler_settings(s.key) == sampler);
        s.sampler = sampler;
        s.sampler_override = true;
        textures_->set_sampler_settings(s.key, sampler);
        for (const std::string& alias : s.aliases) textures_->set_sampler_settings(alias, sampler);
        if (changed) {
            rerecord_materials_of(s);
            refresh_texture_users(s.key, s.index, false, true, s.width, s.height);
            for (const std::string& alias : s.aliases) refresh_texture_users(alias, s.index, false, true, s.width, s.height);
        }
        return true;
    }
    return false;
}

bool Renderer::set_texture_sampler(std::string_view key, const assets::SamplerSettings& sampler) {
    const std::uint32_t idx = textures_->find(key);
    if (idx == 0) return false;
    const bool changed = !textures_->has_sampler_settings(key) || !(textures_->sampler_settings(key) == sampler);
    textures_->set_sampler_settings(key, sampler);
    if (changed) {
        const MaterialTextureLoader load = [](const std::string&, assets::Image&) { return false; };
        const MaterialTextureImportLoader load_import = [this](const std::string& reference, MaterialTextureImport& out) {
            if (!textures_->has_sampler_settings(reference)) return false;
            out.sampler = textures_->sampler_settings(reference);
            return true;
        };
        for (auto& [mid, a] : asset_materials_) {
            bool uses = false;
            for (const auto& [prop, ref] : a.shared->material.asset().textures) if (ref == key) { uses = true; break; }
            if (!uses) continue;
            const auto prev_it = material_binding_.find(mid);
            const std::uint32_t prev_index = prev_it != material_binding_.end() ? prev_it->second : 0xFFFFFFFFu;
            const std::uint64_t prev_rev = prev_index != 0xFFFFFFFFu ? materials_->revision(prev_index) : 0u;
            std::vector<std::string> issues;
            const std::uint32_t index = add_material_asset(*materials_, *textures_, a.key, a.shared->material.resolved(), load, issues, {}, load_import);
            if (index != 0xFFFFFFFFu && (prev_index != index || materials_->revision(index) != prev_rev)) bind_material(mid, index);
            a.uploaded = a.shared->material.version();
            a.uploaded_epoch = a.shared->epoch;
        }
        const auto sz = textures_->size(key);
        refresh_texture_users(key, idx, false, true, sz[0], sz[1]);
    }
    return true;
}

bool Renderer::render_texture_sampler(std::uint64_t id, assets::SamplerSettings& out) const noexcept {
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end()) return false;
    out = it->second.sampler;
    return true;
}

std::uint32_t Renderer::texture_index(std::uint64_t id) const noexcept { return textures_->find(texture_reference(id)); }
std::uint32_t Renderer::asset_texture_index(std::uint64_t id) {
    const auto it = asset_texture_keys_.find(id);
    const std::uint32_t index = it == asset_texture_keys_.end() ? 0u : textures_->find(it->second);
    if (index == 0) return 0u;
    const std::uint32_t alias = device_.bindless_alias(index, rhi::kBindlessGlobalWindow);  // any window reads it: the global range
    if (alias != rhi::kInvalidBindless) return alias;
    if (asset_texture_full_.insert(id).second) core::emit(core::Severity::Warning, "renderer", "texture asset " + texture_reference(id) + " has no room in the global bindless range: it reads white");
    return 0u;
}
rhi::TextureType Renderer::asset_texture_type(std::uint64_t id) const noexcept {
    const auto it = asset_texture_keys_.find(id);
    const rhi::TextureHandle h = it == asset_texture_keys_.end() ? rhi::TextureHandle{} : textures_->texture(it->second);
    return h.valid() ? device_.texture_desc(h).type : rhi::TextureType::Texture2D;
}
rhi::TextureHandle Renderer::texture_handle(std::uint64_t id) const noexcept { return textures_->texture(texture_reference(id)); }

// ---- runtime materials and property blocks ----------------------------------------

std::string runtime_material_key(std::uint64_t id) {
    char key[48];
    std::snprintf(key, sizeof key, "runtime-material:%016llx", static_cast<unsigned long long>(id));
    return key;
}

std::uint64_t Renderer::create_material(std::string_view name, const RuntimeMaterial& material, std::uint64_t id) {
    if (id == 0) id = runtime_id("material", name);
    runtime_materials_.emplace(id, RuntimeMaterialSlot{material, 0, 0xFFFFFFFFu});
    note_run_time_id(id, true);
    set_object_name(id, name);
    return id;
}

RuntimeMaterial* Renderer::runtime_material(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND {
    const auto it = runtime_materials_.find(id);
    return it == runtime_materials_.end() ? nullptr : &it->second.material;
}

const RuntimeMaterial* Renderer::runtime_material(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = runtime_materials_.find(id);
    return it == runtime_materials_.end() ? nullptr : &it->second.material;
}

const SkyboxMaterial* Renderer::skybox_material(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND {
    if (const auto rt = runtime_materials_.find(id); rt != runtime_materials_.end() && rt->second.material.is_skybox()) return &rt->second.material.skybox();
    const auto it = skyboxes_.find(id);
    return it == skyboxes_.end() ? nullptr : &it->second;
}

struct Renderer::SharedAssetRegistry {
    std::mutex mutex;
    std::map<std::uint64_t, std::weak_ptr<Renderer::SharedAssetMaterial>> entries;
    std::map<std::uint64_t, std::map<std::string, ToolTexturesNow::Slot>> tool_slots;  // ToolTexturesNow::slots as the materials carry them
    std::uint64_t tool_places = 0;  // of the board these slots were read from
    std::unique_lock<std::mutex> read_lock(std::uint64_t* wait_ns) {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            const auto start = platform::monotonic_ns();
            lock.lock();
            if (wait_ns != nullptr) *wait_ns += static_cast<std::uint64_t>(platform::monotonic_ns() - start);
        }
        return lock;
    }
};

namespace {
// What a graph material records from: its JSON, graph and assets folder, and the sub-graphs and include files the graph reaches.
void hash_graph_inputs(const shadergraph::Graph& g, const shadergraph::SubGraphResolver& subgraphs, const shadergraph::IncludeResolver& includes, int depth, std::uint64_t& h) {
    h = core::hash_combine(h, core::fnv1a64(g.write()));
    for (const shadergraph::Node& n : g.nodes) {
        std::string error;
        if (n.kind == "SubGraph") {
            const std::string ref = n.setting("subgraph");
            shadergraph::Graph sub;
            h = core::hash_combine(h, core::fnv1a64(ref));
            if (depth < 16 && subgraphs(ref, sub, error)) hash_graph_inputs(sub, subgraphs, includes, depth + 1, h);
        } else if (n.kind == "CustomFunction" && n.setting("source_type", "string") == "file") {
            std::string text;
            h = core::hash_combine(h, core::fnv1a64(n.setting("file")));
            if (includes(n.setting("file"), text, error)) h = core::hash_combine(h, core::fnv1a64(text));
        }
    }
}

}  // namespace

std::uint64_t material_content(const MaterialAsset& asset) { return core::fnv1a64(core::json::write(asset.to_json())); }

std::uint64_t material_content(const RuntimeMaterial& graph_material) {
    if (graph_material.graph() == nullptr) return 0;
    const GraphMaterialSource& source = *graph_material.graph();
    const core::json::Value& material = graph_material.graph_material();
    std::uint64_t h = core::hash_combine(core::fnv1a64(source.assets_dir), core::fnv1a64(core::json::write(material)));
    const core::json::Value* ref = material.find("graph");
    const std::string reference = ref != nullptr && ref->type() == core::json::Type::String ? ref->as_string() : std::string();
    const std::string path = platform::join(source.assets_dir, reference);
    const std::string root(platform::parent_path(path));
    const std::shared_ptr<const GraphGuidMap> guids = source.guids ? source.guids : project_graph_guids(source.assets_dir);
    hash_graph_inputs(source.graph, shadergraph::folder_subgraph_resolver(root, guids), shadergraph::folder_include_resolver(root, guids), 0, h);
    return h;
}

Renderer::SharedAssetRegistry& Renderer::shared_asset_registry() {
    static auto* reg = new SharedAssetRegistry();
    return *reg;
}

bool Renderer::has_asset_material(std::uint64_t id, std::uint64_t* wait_ns) const {
    const auto lock = shared_asset_registry().read_lock(wait_ns);
    return asset_materials_.contains(id) || graph_asset_materials_.contains(id);
}

Renderer::AssetMaterialRead Renderer::read_asset_material(std::uint64_t id, std::uint64_t* wait_ns) const {
    const auto lock = shared_asset_registry().read_lock(wait_ns);
    SharedAssetMaterial* shared = nullptr;
    if (const auto it = asset_materials_.find(id); it != asset_materials_.end()) shared = it->second.shared.get();
    else if (const auto graph = graph_asset_materials_.find(id); graph != graph_asset_materials_.end()) shared = graph->second.shared.get();
    if (shared == nullptr) return {};
    if (!shared->snapshot || shared->snapshot_epoch != shared->epoch || shared->snapshot->version() != shared->material.version()) {
        shared->snapshot = std::make_shared<const RuntimeMaterial>(shared->material);
        shared->snapshot_epoch = shared->epoch;
    }
    return {shared->snapshot, shared->snapshot.get()};
}

namespace {
bool read_value(const RuntimeMaterial& m, const std::string& name, std::array<float, 4>& out) {
    schema::Color c;
    schema::Vec4 v;
    out = {};
    if (m.get_float(name, out[0])) return true;
    if (m.get_color(name, c)) { out = {c.r, c.g, c.b, c.a}; return true; }
    if (m.get_vector(name, v)) { out = {v.x, v.y, v.z, v.w}; return true; }
    return false;
}
void write_value(RuntimeMaterial& m, const std::string& name, const std::array<float, 4>& is) {
    float f = 0;
    schema::Color c;
    if (m.get_float(name, f)) (void)m.set_float(name, is[0]);
    else if (m.get_color(name, c)) (void)m.set_color(name, {is[0], is[1], is[2], is[3]});
    else (void)m.set_vector(name, {is[0], is[1], is[2], is[3]});
}
// What a tool set goes back to `own`'s; a value somebody else wrote since stays.
void take_back(RuntimeMaterial& m, const RuntimeMaterial& own, const std::vector<ToolTexturePlace::Value>& values) {
    std::array<float, 4> now, was;
    for (const ToolTexturePlace::Value& v : values) if (read_value(m, v.name, now) && now == v.is && read_value(own, v.name, was)) write_value(m, v.name, was);
}
}  // namespace

void Renderer::dress_with_tool_slots(SharedAssetRegistry& reg, std::uint64_t id, SharedAssetMaterial& shared) {
    const auto it = reg.tool_slots.find(id);
    if (it == reg.tool_slots.end()) return;
    for (const auto& [slot, shown] : it->second) {
        if (!shared.material.set_texture(slot, shown.key)) { core::emit(core::Severity::Warning, "renderer", "material " + std::to_string(id) + " has no texture slot \"" + slot + "\" for a tool's texture"); continue; }
        std::array<float, 4> own;
        for (const ToolTexturePlace::Value& v : shown.values) if (read_value(shared.material, v.name, own)) write_value(shared.material, v.name, v.is);  // a shader without it needs none
    }
}

void Renderer::take_tool_textures() {
    const std::uint64_t version = tool_textures_version();
    if (version == 0) return;
    for (const std::string& key : textures_->take_covered()) texture_replaced(key);
    if (version == tool_textures_seen_) return;
    ToolTexturesNow now = tool_textures_now(device_);
    tool_textures_seen_ = now.version;
    if (std::exchange(tool_places_seen_, now.places) == now.places) return;  // a tool drew into what it shows: the picture changes, no place does
    std::vector<TextureStore::StandIn> stand_ins;
    std::map<std::string, std::vector<ToolTexturePlace::Value>, std::less<>> slots;
    constexpr std::array<std::uint8_t, 4> white{255, 255, 255, 255};
    for (const ToolTextures::Shown& s : now.shown) {
        if (s.place.material == 0) { stand_ins.push_back({s.place.names, s.texture}); continue; }
        const std::string key = tool_slot_key(s.place);
        slots.insert_or_assign(key, s.place.values);
        // the slot's own key files one texel, so a record finds it
        if (textures_->find(key) == 0) (void)textures_->add_rgba8(key, 1, 1, white, false);
        stand_ins.push_back({{key}, s.texture});
    }
    const std::vector<std::string> changed = textures_->set_stand_ins(stand_ins);
    for (const auto& held : tool_slot_keys_) if (!slots.contains(held.first)) (void)textures_->remove(held.first);
    std::map<std::string, std::vector<ToolTexturePlace::Value>, std::less<>> gone = std::exchange(tool_slot_keys_, slots);
    std::erase_if(gone, [&slots](const auto& was) { return slots.contains(was.first); });
    {
        SharedAssetRegistry& reg = shared_asset_registry();
        const std::lock_guard lock(reg.mutex);
        // a copy made of a dressed material wears the tool's texture while it is shown, then what the original has there
        for (const auto& [key, values] : gone) {
            const ToolTexturePlace place = tool_slot_place(key);
            const auto entry = reg.entries.find(place.material);
            const std::shared_ptr<SharedAssetMaterial> of = entry != reg.entries.end() ? entry->second.lock() : nullptr;
            const std::string had = of ? std::string(of->original.texture(place.slot)) : std::string();
            for (auto& [id, copy] : runtime_materials_) {
                if (copy.material.texture(place.slot) != key) continue;
                (void)copy.material.set_texture(place.slot, had);
                if (of) take_back(copy.material, of->original, values);
            }
        }
        // whichever renderer comes first changes the materials, and each records them again by their epoch; one that looked earlier changes nothing
        if (now.places >= reg.tool_places && now.slots != reg.tool_slots) {
            reg.tool_places = now.places;
            const auto before = std::exchange(reg.tool_slots, std::move(now.slots));
            for (auto& [id, entry] : reg.entries) {
                const auto was = before.find(id);
                const auto is = reg.tool_slots.find(id);
                if (was == before.end() && is == reg.tool_slots.end()) continue;
                if (was != before.end() && is != reg.tool_slots.end() && was->second == is->second) continue;
                const std::shared_ptr<SharedAssetMaterial> shared = entry.lock();
                if (!shared) continue;
                const bool edited = shared->material.version() != shared->initial_version;
                if (!edited) shared->material = shared->original;
                else if (was != before.end())
                    for (const auto& [slot, shown] : was->second) {
                        if (shared->material.texture(slot) == shown.key) (void)shared->material.set_texture(slot, std::string(shared->original.texture(slot)));
                        take_back(shared->material, shared->original, shown.values);
                    }
                dress_with_tool_slots(reg, id, *shared);
                if (!edited) shared->initial_version = shared->material.version();
                ++shared->epoch;
            }
        }
    }
    for (const std::string& key : changed) texture_replaced(key);
}

void Renderer::forget_asset_material(std::uint64_t id) {
    const std::lock_guard lock(shared_asset_registry().mutex);
    asset_materials_.erase(id);
    graph_asset_materials_.erase(id);
}

void Renderer::bind_material_asset(std::uint64_t asset_id, std::string_view key, const MaterialAsset& asset, std::uint64_t content) {
    std::shared_ptr<SharedAssetMaterial> shared;
    bool edited = false;
    if (content == 0) content = material_content(asset);
    SharedAssetRegistry& reg = shared_asset_registry();
    const std::lock_guard lock(reg.mutex);
    if (const auto it = reg.entries.find(asset_id); it != reg.entries.end()) shared = it->second.lock();
    if (shared && !shared->is_graph) {
        edited = shared->material.version() != shared->initial_version;
        // an unchanged file leaves the entry, so no other renderer records the material again
        const bool same = shared->content == content;
        if (!same) { shared->original = RuntimeMaterial(asset); shared->content = content; }
        if (!edited && !same) {
            shared->material = shared->original;
            dress_with_tool_slots(reg, asset_id, *shared);
            shared->initial_version = shared->material.version();
            ++shared->epoch;
        }
    } else {
        RuntimeMaterial rm(asset);
        shared = std::make_shared<SharedAssetMaterial>(SharedAssetMaterial{rm, rm, rm.version(), 1, false});
        dress_with_tool_slots(reg, asset_id, *shared);
        shared->initial_version = shared->material.version();
        shared->content = content;
        reg.entries[asset_id] = shared;
    }
    graph_asset_materials_.erase(asset_id);
    if (edited) {
        auto& slot = asset_materials_[asset_id];
        if (!key.empty() || slot.key.empty()) slot.key = std::string(key);
        slot.shared = std::move(shared);
        slot.uploaded = 0;
        slot.uploaded_epoch = 0;
        slot.values_only = false;
        return;
    }
    // the caller's record has the file's slots alone
    const std::uint64_t v = reg.tool_slots.contains(asset_id) ? 0 : shared->material.version(), ep = shared->epoch;
    asset_materials_.insert_or_assign(asset_id, AssetMaterialSlot{std::string(key), std::move(shared), v, ep});
}

const MaterialAsset* Renderer::material_asset(std::uint64_t asset_id) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = asset_materials_.find(asset_id);
    return it == asset_materials_.end() ? nullptr : &it->second.shared->material.asset();
}

const MaterialAsset* Renderer::material_asset_or_hurry(std::uint64_t asset_id) JAGE_LIFETIMEBOUND {
    if (const MaterialAsset* a = material_asset(asset_id)) return a;
    if (material_hurry_ && material_hurry_(asset_id)) return material_asset(asset_id);
    return nullptr;
}

const RuntimeMaterial* Renderer::graph_material_asset_or_hurry(std::uint64_t asset_id) JAGE_LIFETIMEBOUND {
    if (const RuntimeMaterial* g = graph_material_asset(asset_id)) return g;
    if (material_hurry_ && material_hurry_(asset_id)) return graph_material_asset(asset_id);
    return nullptr;
}

void Renderer::hold_entity_group(std::uint64_t world_id, std::uint64_t entity_id, std::uint64_t group_id) {
    if (group_id == 0 || entity_id == 0) return;
    const std::lock_guard lock(held_mutex_);
    const auto key = std::make_pair(world_id, entity_id);
    if (entity_to_group_.contains(key)) return;
    entity_to_group_.emplace(key, group_id);
    held_by_world_[world_id].insert(entity_id);
    held_by_group_[group_id].push_back(key);
    held_count_.store(entity_to_group_.size(), std::memory_order_release);
    global_held_entities_.fetch_add(1, std::memory_order_release);
    hold_version_.fetch_add(1, std::memory_order_release);
}

void Renderer::release_entity_group(std::uint64_t group_id) {
    if (group_id == 0) return;
    const std::lock_guard lock(held_mutex_);
    const auto git = held_by_group_.find(group_id);
    if (git == held_by_group_.end()) return;
    std::size_t removed = 0;
    for (const auto& [wid, eid] : git->second) {
        if (entity_to_group_.erase(std::make_pair(wid, eid)) != 0) ++removed;
        if (const auto wit = held_by_world_.find(wid); wit != held_by_world_.end()) {
            wit->second.erase(eid);
            if (wit->second.empty()) held_by_world_.erase(wit);
        }
    }
    held_by_group_.erase(git);
    held_count_.store(entity_to_group_.size(), std::memory_order_release);
    if (removed != 0) global_held_entities_.fetch_sub(removed, std::memory_order_release);
    hold_version_.fetch_add(1, std::memory_order_release);
}

void Renderer::bound_entity_group(std::uint64_t group_id) {
    if (groups_ask_pipelines_.load(std::memory_order_acquire)) {
        const std::lock_guard lock(held_mutex_);
        if (held_by_group_.contains(group_id)) bound_groups_.push_back(group_id);
        return;
    }
    release_entity_group(group_id);
}

void Renderer::collect_group_draws(const RenderSettings& settings, std::uint32_t lit_frame) {
    group_draws_.clear();
    asked_groups_.clear();
    if (capturing_ || held_count_.load(std::memory_order_acquire) == 0) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> held;  // group, entity
    {
        const std::lock_guard lock(held_mutex_);
        asked_groups_ = bound_groups_;
        for (const std::uint64_t group : asked_groups_)
            if (const auto it = held_by_group_.find(group); it != held_by_group_.end())
                for (const auto& [world, entity] : it->second) if (frame_world_ != nullptr && world == frame_world_->id()) held.emplace_back(group, entity);
    }
    std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t, bool>> seen;  // group, mesh layout, material, flipped
    for (const auto& [group, id] : held) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        const MeshRenderer* mr = frame_world_->alive(e) ? frame_world_->get_read<MeshRenderer>(e) : nullptr;
        if (mr == nullptr) continue;
        const std::uint32_t mesh_index = bound_mesh(mr->mesh.id);
        const GpuMesh* mesh = meshes_->mesh(mesh_index);
        if (mesh == nullptr || mesh->lods.empty()) continue;
        const auto* at = frame_world_->get_read<scene::LocalToWorld>(e);
        for (std::size_t s = 0; s < std::max<std::size_t>(1, material_count(*mr)); ++s) {
            const std::uint64_t asset = material_of(*mr, s);
            const std::uint32_t bound = asset == 0 ? materials_->default_material() : bound_material(asset);
            const std::uint32_t material = bound == 0xFFFFFFFFu ? materials_->default_material() : bound;
            const GpuMaterial* rec = materials_->record(material);
            if (rec == nullptr) continue;
            const bool flipped = effective_bucket_flipped(material, at != nullptr && mat4_det3x3(at->value) < 0.0f, false);
            if (!seen.emplace(group, mesh->layout, material, flipped).second) continue;
            Bucket b = procedural_bucket(material, *rec, settings, lit_frame);
            b.mesh = mesh_index; b.layout = mesh->layout; b.flipped = flipped;
            group_draws_.push_back({group, std::move(b)});
        }
    }
}

void Renderer::settle_bound_groups(const RenderSettings& settings, std::uint32_t samples, bool stand_ins) {
    if (asked_groups_.empty()) return;
    const bool prepass = prepass_asked(settings);
    const bool shade_once = cutouts_shade_once(settings, samples);
    std::vector<std::uint64_t> open;
    for (GroupDraw& d : group_draws_) {
        Bucket& b = d.bucket;
        const GpuMaterial* rec = materials_->record(b.material);
        if (rec == nullptr) continue;
        if (prepass_wants_plane_ && takes_sun_read(b.program, b.variant, *rec, b.transparent, b.queue, materials_->depth_normals(b.material))) b.variant |= kLitSunRead;
        const PipelineKey own = b.transparent ? split_forward_key(b, samples, !frame_scene_hdr_) : frame_forward_key(b, samples);
        bool drawn = b.transparent ? forward_program(own) != MaterialPrograms::Making : ask_opaque_ahead(b, own, prepass, shade_once);
        if (const std::uint32_t program = drawn || !stand_ins ? kMaterialPrograms : stand_in_program(b); program != kMaterialPrograms) {
            take_stand_in(b, program);
            asks_stand_in_ = true;
            drawn = pipeline(frame_forward_key(b, samples)).valid();
            asks_stand_in_ = false;
        }
        if (!drawn) open.push_back(d.group);
    }
    const auto waits = [&](std::uint64_t group) { return std::ranges::find(open, group) != open.end(); };
    {
        const std::lock_guard lock(held_mutex_);
        std::erase_if(bound_groups_, [&](std::uint64_t group) { return std::ranges::find(asked_groups_, group) != asked_groups_.end() && !waits(group); });
    }
    for (const std::uint64_t group : asked_groups_) if (!waits(group)) release_entity_group(group);
}

bool Renderer::is_entity_held(std::uint64_t world_id, std::uint64_t entity_id) const noexcept {
    if (held_count_.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard lock(held_mutex_);
    const auto it = held_by_world_.find(world_id);
    return it != held_by_world_.end() && it->second.contains(entity_id);
}

void Renderer::hold_parts(std::uint64_t world_id, std::vector<HeldPart> parts) {
    std::ranges::sort(parts);
    if (parts == held_parts_ && (parts.empty() || world_id == held_parts_world_)) return;
    held_parts_ = std::move(parts);
    held_parts_world_ = world_id;
    hold_version_.fetch_add(1, std::memory_order_release);
}

bool Renderer::is_part_held(std::uint64_t world_id, std::uint64_t entity_id, std::size_t slot) const noexcept {
    return !held_parts_.empty() && world_id == held_parts_world_ && std::ranges::binary_search(held_parts_, HeldPart{entity_id, static_cast<std::uint32_t>(slot)});
}

bool Renderer::is_group_held(std::uint64_t group_id) const noexcept {
    if (group_id == 0 || held_count_.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard lock(held_mutex_);
    return held_by_group_.contains(group_id);
}

std::uint64_t Renderer::held_group_of(std::uint64_t world_id, std::uint64_t entity_id) const noexcept {
    if (held_count_.load(std::memory_order_acquire) == 0) return 0;
    const std::lock_guard lock(held_mutex_);
    const auto it = entity_to_group_.find(std::make_pair(world_id, entity_id));
    return it != entity_to_group_.end() ? it->second : 0;
}

void Renderer::on_entity_instantiated(std::uint64_t world_id, std::uint64_t source_id, std::uint64_t copy_id) {
    if (held_count_.load(std::memory_order_acquire) == 0) return;
    const std::uint64_t group = held_group_of(world_id, source_id);
    if (group != 0) hold_entity_group(world_id, copy_id, group);
}

void Renderer::on_entity_destroyed(std::uint64_t world_id, std::uint64_t entity_id) {
    if (held_count_.load(std::memory_order_acquire) == 0) return;
    const std::lock_guard lock(held_mutex_);
    const auto key = std::make_pair(world_id, entity_id);
    const auto it = entity_to_group_.find(key);
    if (it == entity_to_group_.end()) return;
    const std::uint64_t group = it->second;
    entity_to_group_.erase(it);
    if (const auto wit = held_by_world_.find(world_id); wit != held_by_world_.end()) {
        wit->second.erase(entity_id);
        if (wit->second.empty()) held_by_world_.erase(wit);
    }
    if (const auto git = held_by_group_.find(group); git != held_by_group_.end()) {
        std::erase(git->second, key);
        if (git->second.empty()) held_by_group_.erase(git);
    }
    held_count_.store(entity_to_group_.size(), std::memory_order_release);
    global_held_entities_.fetch_sub(1, std::memory_order_release);
    hold_version_.fetch_add(1, std::memory_order_release);
}

void Renderer::clear_held_world(std::uint64_t world_id) {
    if (held_count_.load(std::memory_order_acquire) == 0) return;
    const std::lock_guard lock(held_mutex_);
    const auto wit = held_by_world_.find(world_id);
    if (wit == held_by_world_.end()) return;
    std::size_t removed = 0;
    for (const std::uint64_t eid : wit->second) {
        const auto key = std::make_pair(world_id, eid);
        if (const auto it = entity_to_group_.find(key); it != entity_to_group_.end()) {
            const std::uint64_t group = it->second;
            entity_to_group_.erase(it);
            ++removed;
            if (const auto git = held_by_group_.find(group); git != held_by_group_.end()) {
                std::erase(git->second, key);
                if (git->second.empty()) held_by_group_.erase(git);
            }
        }
    }
    held_by_world_.erase(wit);
    held_count_.store(entity_to_group_.size(), std::memory_order_release);
    if (removed != 0) global_held_entities_.fetch_sub(removed, std::memory_order_release);
    hold_version_.fetch_add(1, std::memory_order_release);
}

void Renderer::bind_graph_material_asset(std::uint64_t asset_id, std::shared_ptr<const GraphMaterialSource> source, const core::json::Value& material, std::string_view key, std::uint32_t index, GraphMaterialLayout layout, std::uint64_t content) {
    std::string store_key(key);
    if (store_key.empty()) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(asset_id));
        store_key = hex;
    }
    std::shared_ptr<SharedAssetMaterial> shared;
    bool edited = false;
    RuntimeMaterial fresh(std::move(source), material);
    if (content == 0) content = material_content(fresh);
    SharedAssetRegistry& reg = shared_asset_registry();
    const std::lock_guard lock(reg.mutex);
    if (const auto it = reg.entries.find(asset_id); it != reg.entries.end()) shared = it->second.lock();
    if (shared && shared->is_graph) {
        edited = shared->material.version() != shared->initial_version;
        const bool same = content != 0 && shared->content == content;
        if (!same) { shared->original = std::move(fresh); shared->content = content; }
        if (!edited && !same) {
            shared->material = shared->original;
            dress_with_tool_slots(reg, asset_id, *shared);
            shared->initial_version = shared->material.version();
            ++shared->epoch;
        }
    } else {
        shared = std::make_shared<SharedAssetMaterial>(SharedAssetMaterial{fresh, fresh, fresh.version(), 1, true});
        dress_with_tool_slots(reg, asset_id, *shared);
        shared->initial_version = shared->material.version();
        shared->content = content;
        reg.entries[asset_id] = shared;
    }
    asset_materials_.erase(asset_id);
    if (edited) {
        auto& slot = graph_asset_materials_[asset_id];
        if (!key.empty() || slot.key.empty()) slot.key = std::move(store_key);
        slot.shared = std::move(shared);
        if (index != 0xFFFFFFFFu) { slot.index = index; slot.layout = std::move(layout); }
        slot.uploaded = 0;
        slot.uploaded_epoch = 0;
        slot.recorded = 0;
        slot.values_only = false;
        return;
    }
    const bool dressed = reg.tool_slots.contains(asset_id);
    const std::uint64_t v = dressed ? 0 : shared->material.version(), ep = shared->epoch, r = dressed ? 0 : shared->material.record_version();
    graph_asset_materials_.insert_or_assign(asset_id, GraphAssetMaterialSlot{std::move(store_key), std::move(shared), v, ep, index, r, std::move(layout)});
}

const RuntimeMaterial* Renderer::graph_material_asset(std::uint64_t asset_id) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = graph_asset_materials_.find(asset_id);
    return it == graph_asset_materials_.end() ? nullptr : &it->second.shared->material;
}

RuntimeMaterial* Renderer::asset_material_editable(std::uint64_t asset_id) noexcept JAGE_LIFETIMEBOUND {
    if (const auto it = asset_materials_.find(asset_id); it != asset_materials_.end()) return &it->second.shared->material;
    if (const auto it = graph_asset_materials_.find(asset_id); it != graph_asset_materials_.end()) return &it->second.shared->material;
    return nullptr;
}

void Renderer::restore_all_asset_materials() {
    SharedAssetRegistry& reg = shared_asset_registry();
    const std::lock_guard lock(reg.mutex);
    for (auto it = reg.entries.begin(); it != reg.entries.end();) {
        std::shared_ptr<SharedAssetMaterial> shared = it->second.lock();
        if (!shared) { it = reg.entries.erase(it); continue; }
        if (shared->material.version() != shared->initial_version) {
            shared->material = shared->original;
            dress_with_tool_slots(reg, it->first, *shared);
            shared->initial_version = shared->material.version();
            ++shared->epoch;
        }
        ++it;
    }
}

void Renderer::restore_asset_materials() {
    restore_all_asset_materials();
    sync_runtime_assets();
}

bool Renderer::adopt_mesh(std::uint64_t id, std::string_view name, DynamicMesh mesh) {
    if (id == 0 || runtime_meshes_.contains(id)) return false;
    RuntimeMeshSlot& s = runtime_meshes_[id];
    s.mesh = std::move(mesh);
    s.name = std::string(name);
    note_run_time_id(id, true);
    return true;
}

bool Renderer::adopt_texture(std::uint64_t id, RuntimeTexture texture, bool mip_chain) {
    if (id == 0 || runtime_textures_.contains(id) || texture.width() == 0 || texture.height() == 0) return false;
    RuntimeTextureSlot& s = runtime_textures_[id];
    s.texture = std::move(texture);
    s.mip_chain = mip_chain;
    if (!apply_texture(id)) { runtime_textures_.erase(id); return false; }
    return true;
}

bool Renderer::adopt_material(std::uint64_t id, const RuntimeMaterial& material) {
    if (id == 0 || runtime_materials_.contains(id)) return false;
    runtime_materials_.emplace(id, RuntimeMaterialSlot{material, 0, 0xFFFFFFFFu});
    note_run_time_id(id, true);
    return true;
}

bool Renderer::adopt_property_block(std::uint64_t id, PropertyBlock block) {
    if (id == 0 || property_blocks_.contains(id)) return false;
    property_blocks_.emplace(id, std::move(block));
    return true;
}

bool Renderer::texture_mip_chain(std::uint64_t id) const noexcept {
    const auto it = runtime_textures_.find(id);
    return it != runtime_textures_.end() && it->second.mip_chain;
}

bool Renderer::destroy_texture(std::uint64_t id) {
    apply_staged_texture_draws();
    const std::string key = texture_reference(id);
    // the runtime sprites over it bind nothing from here on
    if (runtime_textures_.erase(id) != 0) { (void)textures_->remove(key); object_names_.erase(id); sync_runtime_sprites(); return true; }
    if (const auto st = storage_textures_.find(id); st != storage_textures_.end()) {
        (void)textures_->remove(st->second.key);
        storage_textures_.erase(st);
        object_names_.erase(id);
        sync_runtime_sprites();
        return true;
    }
    const auto rt = render_textures_.find(id);
    if (rt == render_textures_.end()) return false;
    (void)textures_->remove(rt->second.key);
    render_textures_.erase(rt);
    object_names_.erase(id);
    sync_runtime_sprites();
    return true;
}

bool Renderer::destroy_material(std::uint64_t id) {
    const auto it = runtime_materials_.find(id);
    if (it == runtime_materials_.end()) return false;
    // the store record goes with the material, so the next one takes its slot
    if (it->second.index != 0xFFFFFFFFu || it->second.material.shader() == kJageWater) (void)materials_->remove(runtime_material_key(id));
    if (it->second.waits_on != 0) end_copy_wait(id);
    runtime_materials_.erase(it);
    note_run_time_id(id, false);
    binding_serial_ += erase_material_binding(id);
    if (skyboxes_.erase(id) != 0) env_dirty_ = true;
    instanced_.erase(id);
    object_names_.erase(id);
    return true;
}

bool Renderer::mesh_bounds(std::uint64_t mesh, schema::Vec3& min, schema::Vec3& max) const noexcept {
    if (const auto it = runtime_meshes_.find(mesh); it != runtime_meshes_.end()) {
        min = it->second.mesh.bounds_min();
        max = it->second.mesh.bounds_max();
        return true;
    }
    // a model mesh: the bounds of every primitive
    bool any = false;
    for (std::uint32_t p = 0; p < mesh_part_count(mesh); ++p) {
        const auto mb = mesh_binding_.find(mesh_part_key(mesh, p));
        const GpuMesh* m = mb != mesh_binding_.end() ? meshes_->mesh(mb->second) : nullptr;
        if (m == nullptr) continue;
        if (!any) { min = m->bounds_min; max = m->bounds_max; any = true; continue; }
        min = {std::min(min.x, m->bounds_min.x), std::min(min.y, m->bounds_min.y), std::min(min.z, m->bounds_min.z)};
        max = {std::max(max.x, m->bounds_max.x), std::max(max.y, m->bounds_max.y), std::max(max.z, m->bounds_max.z)};
    }
    if (!any && mesh_bounds_hurry_ && mesh_bounds_hurry_(mesh, min, max)) return true;
    return any;
}

std::uint64_t Renderer::drawable_texture_revision(std::uint64_t id) const noexcept {
    if (const auto it = render_textures_.find(id); it != render_textures_.end()) return it->second.texture.valid() ? it->second.revision : 0;
    const auto it = runtime_textures_.find(id);
    return it != runtime_textures_.end() && it->second.drawable ? it->second.draw_revision : 0;
}

bool Renderer::render_texture_mips_ready(r::Format format) {
    std::string error;
    const auto* program = fullscreen_program("scene_copy.slang", "fsPanelMip", format, 1, Blend::None, error);
    return program && program_ready_off_frame(*program);
}

void Renderer::record_render_texture_mips(rg::Graph& graph, rg::TextureId target) {
    auto desc = graph.texture_desc(target);
    if (desc.mips <= 1) return;
    std::string error;
    auto* program = fullscreen_program("scene_copy.slang", "fsPanelMip", desc.format, 1, Blend::None, error);
    if (!program || !program_ready_off_frame(*program)) return;
    const auto count = desc.mips;
    desc.mips = 1;
    desc.name = "panel-level";
    desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    rg::TextureId source = target;
    rg::PassDesc copy;
    copy.name = "panel-store-levels";
    copy.writes = {{target, rg::Access::CopyDest, {1, count - 1}}};
    for (std::uint32_t mip = 1; mip < count; ++mip) {
        const auto w = desc.width, h = desc.height;
        desc.width = std::max(1u, w / 2);
        desc.height = std::max(1u, h / 2);
        const auto level = graph.create_texture(desc);
        add_fullscreen_pass(graph, "panel-filter", program, {source}, level, desc.width, desc.height,
            [this, w, h](const std::uint32_t* indices, std::uint32_t, std::uint8_t* push) {
                struct P { std::uint32_t source, sampler; float size[2], pad[4]; };
                const P p{indices[0], sampler_index(true, false), {static_cast<float>(w), static_cast<float>(h)}, {}};
                std::memcpy(push, &p, sizeof p);
                return sizeof p;
            });
        post_pass_names_.pop_back();  // This graph runs even when no camera begins a new post stack.
        copy.reads.push_back({level, rg::Access::CopySource});
        source = level;
    }
    copy.execute = [levels = copy.reads, target](rg::PassContext& ctx) {
        std::uint32_t mip = 1;
        for (const auto& level : levels) ctx.list.copy_texture(ctx.texture(level.resource), {}, ctx.texture(target), r::TextureRegion{mip++});
    };
    (void)graph.add_pass(std::move(copy));
}

bool Renderer::replace_panel_texture(std::uint64_t id, rhi::TextureHandle texture) {
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end() || !it->second.texture.valid() || !texture.valid()) return false;
    auto& slot = it->second;
    const auto desc = device_.texture_desc(texture);
    if (desc.width != slot.width || desc.height != slot.height || desc.format != device_.texture_desc(slot.texture).format) return false;
    const auto index = textures_->replace_with_render_target(slot.key, texture, desc);
    if (!index) return false;
    slot.texture = texture;
    slot.index = index;
    slot.state = rhi::ResourceState::ShaderRead;
    if (!slot.sampler_override) slot.sampler.filter = desc.mips > 1 ? assets::TextureFilter::Trilinear : assets::TextureFilter::Bilinear;
    textures_->set_sampler_settings(slot.key, slot.sampler);
    for (const auto& alias : slot.aliases) textures_->set_sampler_settings(alias, slot.sampler);
    rerecord_materials_of(slot);
    refresh_texture_users(slot.key, index, true, false, slot.width, slot.height);
    for (const auto& alias : slot.aliases) refresh_texture_users(alias, index, true, false, slot.width, slot.height);
    return true;
}

void Renderer::render_texture_written(std::uint64_t id) noexcept {
    if (const auto it = render_textures_.find(id); it != render_textures_.end()) it->second.revision = ++draw_revision_;
}

Renderer::RenderTarget Renderer::render_texture_target(std::uint64_t id) noexcept {
    const auto it = render_textures_.find(id);
    if (it == render_textures_.end() || !it->second.texture.valid()) return {};
    return RenderTarget{it->second.texture, &it->second.state, it->second.width, it->second.height};
}

std::uint64_t Renderer::instance_material(ecs::World& world, ecs::Entity entity, std::uint64_t id) {
    const MeshRenderer* read = world.get_read<MeshRenderer>(entity);
    if (read == nullptr) return 0;
    if (instanced_.contains(read->material.id)) return read->material.id;
    const std::uint64_t src_mat = read->material.id;
    if (src_mat != 0 && runtime_material(src_mat) == nullptr && material_asset(src_mat) == nullptr && graph_material_asset(src_mat) == nullptr && material_hurry_) {
        (void)material_hurry_(src_mat);
    }
    const RuntimeMaterial copy(*this, world, entity);
    id = create_material("instance", copy, id);
    if (const std::uint64_t grp = held_group_of(world.id(), entity.id()); grp != 0) {
        if (const auto it = runtime_materials_.find(id); it != runtime_materials_.end()) it->second.pending_group = grp;
    }
    record_copy_after(id, src_mat);
    instanced_.insert(id);
    world.get<MeshRenderer>(entity)->material.id = id;
    return id;
}

RuntimeMaterial::RuntimeMaterial(const Renderer& renderer, ecs::World& world, ecs::Entity entity) {
    const MeshRenderer* mr = world.get_read<MeshRenderer>(entity);
    const std::uint64_t id = mr != nullptr ? mr->material.id : 0;
    if (const RuntimeMaterial* m = renderer.runtime_material(id)) { *this = *m; return; }
    if (const MaterialAsset* a = renderer.material_asset(id)) { asset_ = *a; return; }
    if (const RuntimeMaterial* g = renderer.graph_material_asset(id)) { *this = *g; return; }
    asset_.shader = "Lit";
    core::emit(core::Severity::Error, "renderer", "runtime material: the entity's material " + std::to_string(id) + " is neither a runtime material nor bound with bind_material_asset; Lit with its defaults");
}

std::uint64_t Renderer::create_property_block() {
    const std::uint64_t id = runtime_id("property-block", "");
    property_blocks_[id] = PropertyBlock{};
    return id;
}

PropertyBlock* Renderer::property_block(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND {
    const auto it = property_blocks_.find(id);
    return it == property_blocks_.end() ? nullptr : &it->second;
}

void Renderer::free_graph_instance_slot(const GraphInstanceOverride& o) {
    if (o.slots == 0) return;
    graph_instance_free_[o.slots].push_back(o.slot);
    graph_instance_dirty_ = true;
}

r::BufferHandle Renderer::prepare_graph_property_buffer() {
    if (graph_instance_overrides_.empty() || graph_instance_words_.empty()) {
        graph_instance_base_ = kNoGraphInstanceBase;
        graph_combined_error_emitted_ = false;
        return materials_->graph_property_buffer();
    }
    const std::span<const std::uint32_t> mat_words = materials_->graph_upload_words();
    const std::uint32_t mat_slots = static_cast<std::uint32_t>(mat_words.size() / 4);
    const std::uint64_t mat_ver = materials_->graph_version();
    const std::uint64_t frame = device_.frame_index();
    if (!graph_instance_dirty_ && graph_combined_material_version_ == mat_ver && !graph_combined_ring_.empty()) {
        GraphPropertySlot& current = graph_combined_ring_[graph_combined_current_];
        current.last_bound = frame;
        graph_instance_base_ = mat_slots;
        return current.buffer;
    }
    const std::uint64_t mat_bytes = mat_words.size_bytes();
    const std::uint64_t inst_bytes = static_cast<std::uint64_t>(graph_instance_words_.size()) * 4;
    const std::uint64_t total_bytes = std::max<std::uint64_t>(16, mat_bytes + inst_bytes);
    // Outside a device frame the next begin_frame has not retired its oldest reader yet.
    const std::uint64_t flight = std::uint64_t{device_.frames_in_flight()} + (device_.in_frame() ? 0u : 1u);
    std::size_t pick = graph_combined_ring_.size();
    for (std::size_t i = 0; i < graph_combined_ring_.size(); ++i) {
        const GraphPropertySlot& candidate = graph_combined_ring_[i];
        if (candidate.last_bound && frame - *candidate.last_bound < flight) continue;
        pick = i;
        if (candidate.capacity >= total_bytes) break;
    }
    if (pick == graph_combined_ring_.size()) graph_combined_ring_.emplace_back();
    GraphPropertySlot& slot = graph_combined_ring_[pick];
    if (slot.capacity < total_bytes) {
        if (slot.buffer.valid()) device_.destroy(slot.buffer);
        std::uint64_t cap = 4096;
        while (cap < total_bytes) cap *= 2;
        r::BufferDesc bd;
        bd.size = cap;
        bd.usage = r::BufferUsage::Storage;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "graph-properties-instanced";
        slot.buffer = device_.create_buffer(bd);
        slot.capacity = slot.buffer.valid() ? cap : 0;
    }
    void* mapped = slot.buffer.valid() ? device_.map(slot.buffer) : nullptr;
    if (mapped == nullptr) {
        graph_instance_base_ = kNoGraphInstanceBase;
        graph_instance_dirty_ = true;
        if (!graph_combined_error_emitted_) {
            graph_combined_error_emitted_ = true;
            core::emit(core::Severity::Error, "renderer",
                       "failed to allocate or map per-instance ShaderGraph property buffer (" + std::to_string(total_bytes) +
                           " bytes); falling back to base material values");
        }
        return materials_->graph_property_buffer();
    }
    auto* dst = static_cast<std::uint8_t*>(mapped);
    if (mat_bytes > 0) std::memcpy(dst, mat_words.data(), static_cast<std::size_t>(mat_bytes));
    if (inst_bytes > 0) std::memcpy(dst + mat_bytes, graph_instance_words_.data(), static_cast<std::size_t>(inst_bytes));
    if (materials_->window_registry()->per_set()) {
        for (const auto& [key, instance] : graph_instance_overrides_) {
            const GpuMaterial* record = materials_->record(key.first);
            if (record == nullptr || instance.slots == 0) continue;
            for (const std::uint32_t word : materials_->graph_sampler_state_words(key.first)) {
                const auto source = std::size_t{record->graph_properties} * 4 + word;
                const auto target = std::size_t{instance.slot} * 4 + word;
                if (word < instance.slots * 4 && source < mat_words.size() && target < graph_instance_words_.size())
                    std::memcpy(dst + mat_bytes + target * 4, &mat_words[source], sizeof(std::uint32_t));
            }
        }
    }
    device_.unmap(slot.buffer);
    slot.last_bound = frame;
    graph_instance_base_ = mat_slots;
    graph_combined_current_ = pick;
    graph_combined_material_version_ = mat_ver;
    graph_instance_dirty_ = false;
    graph_combined_error_emitted_ = false;
    return slot.buffer;
}

bool Renderer::destroy_property_block(std::uint64_t id) {
    if (property_blocks_.erase(id) == 0) return false;
    for (auto it = derived_materials_.begin(); it != derived_materials_.end();) {
        if (it->first.second != id) { ++it; continue; }
        if (!it->second.key.empty()) free_derived_keys_.push_back(it->second.key);  // the record slot is reused by the next derived material
        unflagged_flipped_warned_.erase(it->second.index);
        census_flipped_indices_.erase(it->second.index);
        it = derived_materials_.erase(it);
    }
    for (auto it = graph_instance_overrides_.begin(); it != graph_instance_overrides_.end();) {
        if (it->first.second != id) { ++it; continue; }
        free_graph_instance_slot(it->second);
        it = graph_instance_overrides_.erase(it);
    }
    if (graph_instance_overrides_.empty()) { graph_instance_words_.clear(); graph_instance_free_.clear(); graph_instance_dirty_ = true; }
    return true;
}

std::uint32_t Renderer::resolve_material(std::uint32_t material, std::uint64_t block) {
    std::uint32_t unused = 0;
    return resolve_material_override(material, block, unused);
}

std::uint32_t Renderer::resolve_material_override(std::uint32_t material, std::uint64_t block, std::uint32_t& graph_override) {
    graph_override = 0;
    const auto bit = property_blocks_.find(block);
    if (bit == property_blocks_.end() || bit->second.empty()) return material;
    const GpuMaterial* base = materials_->record(material);
    if (base == nullptr) return material;
    const std::uint64_t revision = materials_->revision(material);
    if (const GraphMaterialLayout* layout = materials_->graph_layout(material); layout != nullptr && !bit->second.has_graph_texture_override(*layout)) {
        // value-only overrides on a graph material travel per instance so renderers sharing mesh and base material stay one batch
        if (const auto dit = derived_materials_.find({material, block}); dit != derived_materials_.end()) {
            if (!dit->second.key.empty()) free_derived_keys_.push_back(dit->second.key);
            unflagged_flipped_warned_.erase(dit->second.index);
            census_flipped_indices_.erase(dit->second.index);
            derived_materials_.erase(dit);
        }
        GraphInstanceOverride& o = graph_instance_overrides_[{material, block}];
        if (o.version == bit->second.version() && o.base_revision == revision) {
            graph_override = o.slots > 0 ? o.slot + 1u : 0u;
            return material;
        }
        const std::span<const std::uint32_t> base_words = materials_->graph_block_words(material);
        std::vector<std::uint32_t> words(base_words.begin(), base_words.end());
        while (words.size() % 4 != 0) words.push_back(0u);
        std::vector<std::string> unknown;
        bit->second.apply_graph(words, *layout, *textures_, unknown);
        if (!unknown.empty()) {
            std::string list;
            for (const std::string& u : unknown) list += (list.empty() ? "" : ", ") + u;
            core::emit(core::Severity::Warning, "renderer", "property block " + std::to_string(block) + ": no record field for " + list);
        }
        const std::uint32_t need_slots = static_cast<std::uint32_t>(words.size() / 4);
        if (o.slots != need_slots) {
            free_graph_instance_slot(o);
            o.slot = 0;
            o.slots = need_slots;
            if (need_slots > 0) {
                auto& pool = graph_instance_free_[need_slots];
                if (!pool.empty()) {
                    o.slot = pool.back();
                    pool.pop_back();
                } else {
                    o.slot = static_cast<std::uint32_t>(graph_instance_words_.size() / 4);
                    graph_instance_words_.resize(graph_instance_words_.size() + words.size(), 0u);
                }
            }
        }
        if (need_slots > 0) {
            const std::size_t off = static_cast<std::size_t>(o.slot) * 4;
            if (!std::equal(words.begin(), words.end(), graph_instance_words_.begin() + static_cast<std::ptrdiff_t>(off))) {
                std::copy(words.begin(), words.end(), graph_instance_words_.begin() + static_cast<std::ptrdiff_t>(off));
                graph_instance_dirty_ = true;
            }
        }
        o.version = bit->second.version();
        o.base_revision = revision;
        o.pass = resolve_pass_;
        graph_override = need_slots > 0 ? o.slot + 1u : 0u;
        return material;
    }
    if (const auto git = graph_instance_overrides_.find({material, block}); git != graph_instance_overrides_.end()) {
        free_graph_instance_slot(git->second);
        graph_instance_overrides_.erase(git);
        if (graph_instance_overrides_.empty()) { graph_instance_words_.clear(); graph_instance_free_.clear(); graph_instance_dirty_ = true; }
    }
    DerivedMaterial& d = derived_materials_[{material, block}];
    if (d.version == bit->second.version() && d.base_revision == revision) return d.index;
    if ((base->flags & kTerrain) != 0) {
        core::emit(core::Severity::Warning, "renderer", "property block " + std::to_string(block) + ": Terrain Lit materials take no per-instance overrides");
        d.version = bit->second.version(); d.base_revision = revision; d.index = material;
        return material;
    }
    // re-derived only when the block or the base record changed
    GpuMaterial record = *base;
    const std::string shader(materials_->shader_of(material));
    std::vector<std::string> unknown;
    if (d.key.empty()) {
        if (!free_derived_keys_.empty()) { d.key = free_derived_keys_.back(); free_derived_keys_.pop_back(); }
        else d.key = "jage/property-block/" + std::to_string(++next_derived_);
    }
    if (const GraphMaterialLayout* layout = materials_->graph_layout(material)) {
        const std::span<const std::uint32_t> base_words = materials_->graph_block_words(material);
        std::vector<std::uint32_t> words(base_words.begin(), base_words.end());
        bit->second.apply_graph(words, *layout, *textures_, unknown);
        if (!unknown.empty()) {
            std::string list;
            for (const std::string& u : unknown) list += (list.empty() ? "" : ", ") + u;
            core::emit(core::Severity::Warning, "renderer", "property block " + std::to_string(block) + ": no record field for " + list);
        }
        d.index = materials_->add_graph(d.key, record, shader, materials_->transparent(material), materials_->double_sided(material), words, materials_->graph_texture_words(material), {}, MaterialStore::kAnyWindow, materials_->graph_sampler_state_words(material));
        if (d.index == MaterialStore::kNoMaterial) { d.version = bit->second.version(); d.base_revision = revision; d.index = material; return material; }  // the store is full
        materials_->set_order(d.index, core::hash_combine(materials_->order_of(material), bit->second.content_hash()));
        materials_->copy_graph_variants(material, d.index);
        if (census_flipped_configured_) {
            if (material_is_flipped_in_census(material)) census_flipped_indices_.insert(d.index);
            else census_flipped_indices_.erase(d.index);
        }
        d.version = bit->second.version();
        d.base_revision = materials_->revision(material);
        return d.index;
    }
    bit->second.apply(record, *textures_, unknown);
    if (!unknown.empty()) {
        std::string list;
        for (const std::string& u : unknown) list += (list.empty() ? "" : ", ") + u;
        core::emit(core::Severity::Warning, "renderer", "property block " + std::to_string(block) + ": no record field for " + list);
    }
    d.index = materials_->add(d.key, record, shader, materials_->transparent(material), materials_->double_sided(material), materials_->window(material));
    if (d.index == MaterialStore::kNoMaterial) { d.version = bit->second.version(); d.base_revision = revision; d.index = material; return material; }  // the store is full
    materials_->set_order(d.index, core::hash_combine(materials_->order_of(material), bit->second.content_hash()));
    if (census_flipped_configured_) {
        if (material_is_flipped_in_census(material)) census_flipped_indices_.insert(d.index);
        else census_flipped_indices_.erase(d.index);
    }
    d.version = bit->second.version();
    d.base_revision = materials_->revision(material);
    return d.index;
}

namespace {
// The RHI format of a packed element; vertex_element_size has refused what has none.
r::VertexFormat rhi_format(const VertexElement& e) noexcept {
    switch (e.format) {
        case VertexFormat::Float32: return e.dimension == 1 ? r::VertexFormat::Float : e.dimension == 2 ? r::VertexFormat::Float2 : e.dimension == 3 ? r::VertexFormat::Float3 : r::VertexFormat::Float4;
        case VertexFormat::Float16: return e.dimension == 2 ? r::VertexFormat::Half2 : r::VertexFormat::Half4;
        case VertexFormat::UNorm8: return r::VertexFormat::UByte4Norm;
        case VertexFormat::SNorm8: return r::VertexFormat::Byte4Norm;
        case VertexFormat::UNorm16: return e.dimension == 2 ? r::VertexFormat::UShort2Norm : r::VertexFormat::UShort4Norm;
        case VertexFormat::SNorm16: return e.dimension == 2 ? r::VertexFormat::Short2Norm : r::VertexFormat::Short4Norm;
    }
    return r::VertexFormat::Float3;
}
}  // namespace

// A packed mesh uploads its stream as it is: no widened vertex, no second stream, no shadow stream; the pipelines take its layout.
void Renderer::upload_packed_mesh(std::uint64_t id, RuntimeMeshSlot& s) {
    DynamicMesh& m = s.mesh;
    GpuVertexLayout layout;
    layout.stride = m.vertex_stride();
    std::uint32_t offset = 0;
    for (const VertexElement& e : m.vertex_layout()) {
        GpuVertexAttribute* a = e.attribute == VertexAttribute::Position ? &layout.position : e.attribute == VertexAttribute::Normal ? &layout.normal : e.attribute == VertexAttribute::Tangent ? &layout.tangent
                              : e.attribute == VertexAttribute::Color ? &layout.color : e.attribute == VertexAttribute::TexCoord0 ? &layout.uv0 : e.attribute == VertexAttribute::TexCoord1 ? &layout.uv1
                              : e.attribute == VertexAttribute::TexCoord2 ? &layout.uv2 : e.attribute == VertexAttribute::TexCoord3 ? &layout.uv3 : nullptr;
        if (a != nullptr) { a->format = rhi_format(e); a->offset = offset; a->present = true; }
        offset += vertex_element_size(e);
    }
    const std::uint32_t layout_id = meshes_->add_layout(layout);
    const r::BufferHandle vertices = m.vertex_count() == 0 ? r::BufferHandle{} : meshes_->upload_stream(m.vertex_bytes());
    const std::uint32_t count = m.submesh_count();
    for (std::uint32_t i = 0; i < std::max<std::uint32_t>(count, static_cast<std::uint32_t>(s.store.size())); ++i) {
        const std::uint64_t sid = submesh_id(id, i);
        const std::span<const std::uint32_t> indices = m.indices(i);
        if (i >= count || !vertices.valid() || indices.empty()) {
            binding_serial_ += mesh_binding_.erase(sid);
            if (i < s.store.size()) { meshes_->release(s.store[i]); s.store[i] = 0; }
            continue;
        }
        if (s.store.size() <= i) s.store.resize(i + 1, 0);
        std::vector<MeshStore::RuntimeLod> lods;
        for (std::uint32_t l = 0; l < m.lods(i).size(); ++l) lods.push_back({indices.subspan(m.lods(i)[l].start, m.lods(i)[l].count), m.lod_fraction(l)});
        if (lods.empty()) lods.push_back({indices, 1});
        s.store[i] = meshes_->set_runtime(s.store[i], "runtime-mesh/" + s.name + "/" + std::to_string(i), vertices, m.vertex_count(), lods, m.bounds_min(), m.bounds_max());
        meshes_->set_runtime_extra(s.store[i], r::BufferHandle{}, 0, ExtraStreamKind::None);
        meshes_->set_runtime_shadow(s.store[i], r::BufferHandle{});
        meshes_->set_runtime_layout(s.store[i], layout_id);
        mesh_binding_[sid] = s.store[i];  // a run-time mesh: never in the guarded copies
        note_binding(sid, true);
    }
    if (s.vertices.valid()) device_.destroy(s.vertices);  // deferred: frames in flight still read it
    s.vertices = vertices;
    if (s.splat.valid()) device_.destroy(s.splat);
    s.splat = r::BufferHandle{};
    if (s.shadow.valid()) device_.destroy(s.shadow);
    s.shadow = r::BufferHandle{};
    if (m.releases_after_upload()) m.release_cpu_copy();
}

namespace {
// level 0's positions and triangles for the clipmap
std::shared_ptr<const MeshGeometry> runtime_geometry(const DynamicMesh& m, std::span<const std::uint32_t> indices, std::span<const LodRange> lods) {
    const std::span<const std::uint32_t> first = lods.empty() ? indices : indices.subspan(lods[0].start, lods[0].count);
    auto g = std::make_shared<MeshGeometry>();
    g->positions.reserve(static_cast<std::size_t>(m.vertex_count()) * 3);
    for (std::uint32_t i = 0; i < m.vertex_count(); ++i) { const schema::Vec3 p = m.positions()[i]; g->positions.insert(g->positions.end(), {p.x, p.y, p.z}); }
    g->indices.assign(first.begin(), first.end());
    g->count();
    return g;
}
// A graph material with the queue set in code, as the store records it.
const core::json::Value& graph_values(const RuntimeMaterial& m, core::json::Value& queued) {
    if (!m.has_render_queue()) return m.graph_material();
    queued = m.graph_material();
    queued.set("render_queue", core::json::Value(static_cast<std::int64_t>(m.render_queue())));
    return queued;
}

using GraphKeywords = std::vector<std::pair<std::string, int>>;
bool keywords_current(const GraphKeywords& values, const GraphMaterialSource& source, const MaterialStore& materials) {
    for (const auto& [name, value] : values) {
        const auto* keyword = source.graph.find_keyword(name);
        if (!keyword || materials.global_keyword(name, keyword->value) != value) return false;
    }
    return true;
}
}  // namespace

struct Renderer::GraphRead {
    std::atomic<bool> done{false};
    std::uint64_t record = 0;
    GraphKeywords keywords;
    PreparedGraphMaterial prepared;
    std::map<std::string, std::vector<assets::Image>> images;
    std::map<std::string, assets::TextureFile> files;

    void prepare(const std::string& key, const RuntimeMaterial& snapshot) {
        JAGE_PROFILE_ZONE("runtime-graph-prepare", "renderer");
        const core::LoadWait loading("runtime graph", key);
        const auto* source = snapshot.graph();
        const auto lookup = [this](std::string_view name, int fallback) {
            for (const auto& entry : keywords) if (entry.first == name) return entry.second;
            return fallback;
        };
        core::json::Value queued;
        if (!prepare_graph_material(key, graph_values(snapshot, queued), source->assets_dir, lookup, prepared, {}, source->guids, source)) return;
        const std::shared_ptr<const GraphGuidMap> guids = source->guids ? source->guids : project_graph_guids(source->assets_dir);
        for (const auto& slot : prepared.textures) {
            const auto& ref = slot.reference;
            std::string path, error;
            if (images.contains(ref) || files.contains(ref) || !resolve_material_graph_path(source->assets_dir, ref, path, error)) continue;
            assets::Image image;
            if (ref.ends_with(".texture")) {
                assets::TextureFile texture;
                if (!load_texture_file(path, texture)) continue;
                if (texture.packed() || texture.kind != assets::TextureFile::Kind::Texture2D) { files.emplace(ref, std::move(texture)); continue; }
                image = assets::texture_file_image(texture);
            } else {
                if (slot.type != shadergraph::PropertyType::Texture2D || !read_graph_picture(*guids, ref, path, image, error)) continue;
            }
            const auto srgb = slot.srgb_given ? std::optional<bool>(slot.srgb) : std::nullopt;
            const auto spec = resolve_material_texture_spec(MaterialFamily::Surface, slot.property, nullptr, srgb, true, slot.texture_default, slot.linear);
            const bool normal = spec.role == assets::TextureRole::Normal;
            if (!prepare_material_image(image, spec.srgb, spec.role, assets::TextureCompression::Normal, slot.property, ref, error, normal)) {
                prepared.issues.push_back(std::move(error));
                continue;
            }
            const assets::MipBuildScope mips(assets::MipBuildCause::AssetBind);
            images.emplace(ref, assets::build_mips(image, normal ? assets::TextureRole::Normal : assets::TextureRole::Color, 0));
        }
    }

    static std::shared_ptr<GraphRead> request(const std::string& key, const RuntimeMaterial& material, const MaterialStore& store) {
        auto result = std::make_shared<GraphRead>();
        result->record = material.record_version();
        for (const auto& k : material.graph()->graph.keywords)
            if (k.scope == shadergraph::KeywordScope::Global || k.definition == shadergraph::KeywordDefinition::Predefined)
                result->keywords.emplace_back(k.reference, store.global_keyword(k.reference, k.value));
        auto read = [weak = std::weak_ptr<GraphRead>(result), key, snapshot = material] {
            if (const auto out = weak.lock()) {
                out->prepare(key, snapshot);
                out->done.store(true, std::memory_order_release);
            }
        };
        if (!core::on_frame_thread()) read();
        else if (jobs::worker_count() > 1) {
            jobs::run(jobs::JobDesc{.name = "renderer.graph-material", .subsystem = "renderer", .fn = std::move(read), .top_level = true, .background = true});
        } else {
            static BackgroundReader reader;
            if (!reader.submit(std::move(read))) {
                result->prepared.issues.emplace_back("could not start the shader graph reader");
                result->done.store(true, std::memory_order_release);
            }
        }
        return result;
    }

    std::uint32_t commit(MaterialStore& store, TextureStore& textures, const RuntimeMaterial& current, const MaterialTextureImportLoader& imports,
                         GraphMaterialLayout& layout, std::vector<std::string>& issues) {
        // Value edits during generation use the same record and must not starve the first draw.
        core::json::Value queued;
        prepared.material = graph_values(current, queued);
        for (const auto& [reference, chain] : images) {
            std::string key;
            if (find_material_texture(textures, reference, 4, key) == 0) (void)textures.add_mips(key, chain);
        }
        const auto asset = [this](const std::string& reference, assets::TextureFile& texture) {
            const auto it = files.find(reference);
            if (it == files.end()) return false;
            texture = std::move(it->second);
            files.erase(it);
            return true;
        };
        if (prepared.ok) (void)shadergraph::register_material_schema(current.graph()->graph, prepared.graph_reference);
        return commit_graph_material(store, textures, prepared, {}, issues, imports, &layout, {}, asset);
    }
};

void Renderer::sync_runtime_assets() {
    JAGE_PROFILE_ZONE("runtime-assets-sync", "renderer");
    take_tool_textures();
    for (auto& [id, s] : runtime_meshes_) {
        DynamicMesh& m = s.mesh;
        const bool indices_changed = s.uploaded_indices != m.index_version();
        if (!indices_changed && s.uploaded_vertices == m.vertex_version()) { if (m.releases_after_upload()) m.release_cpu_copy(); continue; }
        s.uploaded_vertices = m.vertex_version();
        s.uploaded_indices = m.index_version();
        if (!m.readable()) {
            // a released mesh has nothing to upload again: only its bounds can change
            for (const std::uint32_t entry : s.store) meshes_->set_runtime_bounds(entry, m.bounds_min(), m.bounds_max());
            continue;
        }
        if (m.packed()) { upload_packed_mesh(id, s); continue; }
        std::vector<GpuVertex> verts(m.vertex_count());
        for (std::uint32_t i = 0; i < m.vertex_count(); ++i) {
            GpuVertex& v = verts[i];
            const schema::Vec3 p = m.positions()[i];
            const schema::Vec3 n = i < m.normals().size() ? m.normals()[i] : schema::Vec3{0, 0, 1};
            const schema::Vec4 t = i < m.tangents().size() ? m.tangents()[i] : schema::Vec4{1, 0, 0, 1};
            const schema::Vec2 uv0 = i < m.uvs(0).size() ? m.uvs(0)[i] : schema::Vec2{}, uv1 = i < m.uvs(1).size() ? m.uvs(1)[i] : schema::Vec2{};
            v.px = p.x; v.py = p.y; v.pz = p.z;
            v.nx = n.x; v.ny = n.y; v.nz = n.z;
            v.tx = t.x; v.ty = t.y; v.tz = t.z; v.tw = t.w;
            v.u0 = uv0.x; v.v0 = uv0.y; v.u1 = uv1.x; v.v1 = uv1.y;
            v.color = pack_unorm(i < m.colors().size() ? m.colors()[i] : schema::Color{1, 1, 1, 1});  // white leaves the material colour unchanged
            v.anim_blend = 0;
        }
        const r::BufferHandle vertices = verts.empty() ? r::BufferHandle{} : meshes_->upload_vertices(verts);
        // uv channel 3 with four components (Lit/GroundSplat TEXCOORD3), else optional 16-byte UV2/UV3 stream when either channel is present
        r::BufferHandle splat;
        ExtraStreamKind extra_kind = ExtraStreamKind::None;
        if (!verts.empty() && m.uvs4(3).size() == m.vertex_count()) {
            splat = meshes_->upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(m.uvs4(3).data()), m.uvs4(3).size_bytes()));
            extra_kind = ExtraStreamKind::Splat;
        } else if (!verts.empty() && (!m.uvs(2).empty() || !m.uvs(3).empty())) {
            std::vector<GpuUv23> uv23(m.vertex_count(), GpuUv23{0, 0, 0, 0});
            for (std::uint32_t i = 0; i < m.vertex_count(); ++i) {
                if (i < m.uvs(2).size()) { uv23[i].u2 = m.uvs(2)[i].x; uv23[i].v2 = m.uvs(2)[i].y; }
                if (i < m.uvs(3).size()) { uv23[i].u3 = m.uvs(3)[i].x; uv23[i].v3 = m.uvs(3)[i].y; }
            }
            splat = meshes_->upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(uv23.data()), uv23.size() * sizeof(GpuUv23)));
            extra_kind = ExtraStreamKind::Uv23;
        }
        // the shadow pass's stream: position, the normal in four bytes (for the normal bias) and uv0, 24 bytes of the 64 the casters would otherwise fetch
        r::BufferHandle shadow;
        if (!verts.empty()) {
            std::vector<float> packed(static_cast<std::size_t>(verts.size()) * 6);
            auto unorm8 = [](float n) { return static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(std::clamp(n * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f))); };
            for (std::size_t i = 0; i < verts.size(); ++i) {
                float* q = &packed[i * 6];
                const std::uint32_t n = unorm8(verts[i].nx) | unorm8(verts[i].ny) << 8 | unorm8(verts[i].nz) << 16;
                q[0] = verts[i].px; q[1] = verts[i].py; q[2] = verts[i].pz; std::memcpy(&q[3], &n, 4); q[4] = verts[i].u0; q[5] = verts[i].v0;
            }
            shadow = meshes_->upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(packed.data()), packed.size() * sizeof(float)));
        }
        const std::uint32_t count = m.submesh_count();
        for (std::uint32_t i = 0; i < std::max<std::uint32_t>(count, static_cast<std::uint32_t>(s.store.size())); ++i) {
            const std::uint64_t sid = submesh_id(id, i);
            const std::span<const std::uint32_t> indices = m.indices(i);
            if (i >= count || !vertices.valid() || indices.empty()) {
                binding_serial_ += mesh_binding_.erase(sid);
                if (i < s.store.size()) { meshes_->release(s.store[i]); s.store[i] = 0; }
                continue;
            }
            if (s.store.size() <= i) s.store.resize(i + 1, 0);
            // a vertex-only change keeps the submesh's index buffer
            if (!indices_changed && s.store[i] != 0 && meshes_->mesh(s.store[i]) != nullptr && !meshes_->mesh(s.store[i])->lods.empty()) meshes_->set_runtime_vertices(s.store[i], vertices, m.vertex_count(), m.bounds_min(), m.bounds_max());
            else {
                std::vector<MeshStore::RuntimeLod> lods;
                for (std::uint32_t l = 0; l < m.lods(i).size(); ++l) lods.push_back({indices.subspan(m.lods(i)[l].start, m.lods(i)[l].count), m.lod_fraction(l)});
                if (lods.empty()) lods.push_back({indices, 1});
                s.store[i] = meshes_->set_runtime(s.store[i], "runtime-mesh/" + s.name + "/" + std::to_string(i), vertices, m.vertex_count(), lods, m.bounds_min(), m.bounds_max());
            }
            meshes_->set_runtime_extra(s.store[i], splat, splat.valid() ? 16u : 0u, extra_kind);
            meshes_->set_runtime_shadow(s.store[i], shadow);
            meshes_->set_runtime_layout(s.store[i], 0);
            meshes_->set_geometry(s.store[i], runtime_geometry(m, indices, m.lods(i)));
            // a run-time mesh: never in the guarded copies; a rewrite under the same entry is no other binding
            if (std::uint32_t& bound = mesh_binding_[sid]; bound != s.store[i]) { bound = s.store[i]; note_binding(sid, true); }
        }
        if (s.vertices.valid()) device_.destroy(s.vertices);  // deferred: frames in flight still read it
        s.vertices = vertices;
        if (s.splat.valid()) device_.destroy(s.splat);
        s.splat = splat;
        if (s.shadow.valid()) device_.destroy(s.shadow);
        s.shadow = shadow;
        if (m.releases_after_upload()) m.release_cpu_copy();
    }
    for (auto& [id, s] : runtime_materials_) {
        const auto* graph = s.material.graph();
        const bool named = graph && graph->by_name;
        if (named && !keywords_current(s.keywords, *graph, *materials_)) s.uploaded = 0;
        if (s.uploaded == s.material.version() && s.recorded == s.material.record_version()) { s.reading.reset(); continue; }
        if (!named) { s.reading.reset(); s.keywords.clear(); }
        if (s.pending_group != 0 && is_group_held(s.pending_group)) continue;
        s.pending_group = 0;
        if (s.waits_on != 0) {
            if (material_waits(s.waits_on)) continue;
            s.waits_on = 0;
            end_copy_wait(id);
        }
        if (s.material.is_skybox()) {
            s.uploaded = s.material.version();
            s.recorded = s.material.record_version();
            binding_serial_ += erase_material_binding(id);
            bind_skybox(id, s.material.skybox());
            continue;
        }
        if (skyboxes_.erase(id) != 0) env_dirty_ = true;
        // a shader graph copy whose values alone changed keeps its record: the values go into its property block
        const bool values_only = s.uploaded != 0 && s.material.is_graph() && s.index != 0xFFFFFFFFu && s.recorded == s.material.record_version();
        if (values_only && update_graph_material_values(*materials_, s.index, graph->graph, s.material.graph_material(), s.layout)) {
            s.uploaded = s.material.version();
            ++runtime_material_value_updates_;
            continue;
        }
        const std::string key = runtime_material_key(id);
        if (named) {
            if (s.reading && !s.reading->done.load(std::memory_order_acquire)) continue;
            if (!s.reading || s.reading->record != s.material.record_version() || !keywords_current(s.reading->keywords, *graph, *materials_)) {
                s.reading = GraphRead::request(key, s.material, *materials_);
                if (!s.reading->done.load(std::memory_order_acquire)) continue;
            }
            s.keywords = std::move(s.reading->keywords);
        }
        s.uploaded = s.material.version();
        s.recorded = s.material.record_version();
        ++runtime_material_records_;
        std::vector<std::string> issues;
        // the textures are in the store by reference (runtime textures, render textures, loaded assets)
        const MaterialTextureLoader load = [](const std::string&, assets::Image&) { return false; };
        const MaterialTextureImportLoader load_import = [this](const std::string& reference, MaterialTextureImport& out) {
            if (!textures_->has_sampler_settings(reference)) return false;
            out.sampler = textures_->sampler_settings(reference);
            return true;
        };
        std::uint32_t index;
        if (named) {
            index = s.reading->commit(*materials_, *textures_, s.material, load_import, s.layout, issues);
            s.reading.reset();
        } else if (graph) {
            core::json::Value queued;
            index = load_graph_material(*materials_, *textures_, key, graph_values(s.material, queued), graph->assets_dir, load, issues, load_import, &s.layout, {}, MaterialStore::kAnyWindow, {}, graph->guids);
        } else index = add_material_asset(*materials_, *textures_, key, s.material.resolved(), load, issues, {}, load_import);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "runtime material " + key + ": " + i);
        if (index == 0xFFFFFFFFu) continue;
        if (s.material.has_render_queue()) materials_->set_queue(index, static_cast<std::uint32_t>(s.material.render_queue()));
        s.index = index;
        set_material_binding(id, index);  // a run-time material: never in the bound ids
        note_binding(id, false);
    }
    const MaterialTextureLoader no_load = [](const std::string&, assets::Image&) { return false; };
    const MaterialTextureImportLoader stored_import = [this](const std::string& reference, MaterialTextureImport& out) {
        if (!textures_->has_sampler_settings(reference)) return false;
        out.sampler = textures_->sampler_settings(reference);
        return true;
    };
    for (auto& [id, a] : asset_materials_) {
        const RuntimeMaterial& mat = a.shared->material;
        if (a.uploaded == mat.version() && a.uploaded_epoch == a.shared->epoch) continue;
        // an edit before the bind: a record made now would hold no textures
        if (a.values_only && material_waits(id)) continue;
        a.values_only = false;
        a.uploaded = mat.version();
        a.uploaded_epoch = a.shared->epoch;
        ++runtime_material_records_;
        const auto prev_it = material_binding_.find(id);
        const std::uint32_t prev_index = prev_it != material_binding_.end() ? prev_it->second : 0xFFFFFFFFu;
        const std::uint64_t prev_rev = prev_index != 0xFFFFFFFFu ? materials_->revision(prev_index) : 0u;
        std::vector<std::string> issues;
        const std::uint32_t index = add_material_asset(*materials_, *textures_, a.key, mat.resolved(), no_load, issues, {}, stored_import);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "material " + a.key + ": " + i);
        if (index == 0xFFFFFFFFu) continue;
        if (mat.has_render_queue()) materials_->set_queue(index, static_cast<std::uint32_t>(mat.render_queue()));
        if (prev_index != index || materials_->revision(index) != prev_rev) bind_material(id, index);
    }
    for (auto& [id, s] : graph_asset_materials_) {
        const RuntimeMaterial& mat = s.shared->material;
        if (s.uploaded == mat.version() && s.uploaded_epoch == s.shared->epoch) continue;
        if (s.values_only && material_waits(id)) continue;
        s.values_only = false;
        const bool values_only = s.uploaded != 0 && s.index != 0xFFFFFFFFu && s.recorded == mat.record_version();
        s.uploaded = mat.version();
        s.uploaded_epoch = s.shared->epoch;
        if (values_only && update_graph_material_values(*materials_, s.index, mat.graph()->graph, mat.graph_material(), s.layout)) { ++runtime_material_value_updates_; continue; }
        s.recorded = mat.record_version();
        ++runtime_material_records_;
        const auto prev_it = material_binding_.find(id);
        const std::uint32_t prev_index = prev_it != material_binding_.end() ? prev_it->second : 0xFFFFFFFFu;
        const std::uint64_t prev_rev = prev_index != 0xFFFFFFFFu ? materials_->revision(prev_index) : 0u;
        std::vector<std::string> issues;
        core::json::Value queued;
        const std::uint32_t index = load_graph_material(*materials_, *textures_, s.key, graph_values(mat, queued), mat.graph()->assets_dir, no_load, issues, stored_import, &s.layout, {}, MaterialStore::kAnyWindow, {}, mat.graph()->guids);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "renderer", "material " + s.key + ": " + i);
        if (index == 0xFFFFFFFFu) continue;
        if (mat.has_render_queue()) materials_->set_queue(index, static_cast<std::uint32_t>(mat.render_queue()));
        s.index = index;
        if (prev_index != index || materials_->revision(index) != prev_rev) bind_material(id, index);
    }
}

}  // namespace jage::renderer
