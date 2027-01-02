// source: own, manual 15 "Assets code names"

// The asset ids a drawn component names that nothing bound, bound off the frame while it waits (manual 15, "Assets code names").
#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>
#include <cstdio>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/ids.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace {

constexpr std::uint8_t kMeshSlot = 1, kMaterialSlot = 2, kSpriteSlot = 4, kSkinSlot = 8;
constexpr std::size_t kMaxAsks = 4096;
// what counts as in the picture: near the camera and before it, or right beside it
constexpr float kPictureReach = 64.0f, kPictureBeside = 8.0f;
constexpr std::uint64_t kOrderFrames = 8;    // a running game orders what it waits for this often
constexpr std::size_t kOrdered = 1024;       // the ids of one order: more than the reader takes until the next

std::string hex_id(std::uint64_t id) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    return hex;
}

}  // namespace

void Renderer::bind_mesh(std::uint64_t asset_id, std::uint32_t mesh_index) {
    mesh_binding_[asset_id] = mesh_index;
    note_binding(asset_id, true);
    publish_bound(asset_id, true, true);
}

void Renderer::set_material_binding(std::uint64_t id, std::uint32_t index) {
    material_binding_[id] = index;
    const std::uint32_t slot = MaterialStore::gpu_index(index);
    const std::lock_guard lock(published_mutex_);
    const auto [it, added] = published_materials_.try_emplace(id, slot);
    if (!added && it->second == slot) return;
    it->second = slot;
    if (slot < published_programs_.size()) published_programs_[slot] = MaterialPrograms::NotDrawn;  // the last frame drew the slot's former material
}

std::size_t Renderer::erase_material_binding(std::uint64_t id) {
    const std::size_t erased = material_binding_.erase(id);
    if (erased == 0) return 0;
    const std::lock_guard lock(published_mutex_);
    published_materials_.erase(id);
    return erased;
}

void Renderer::bind_material(std::uint64_t asset_id, std::uint32_t material_index) {
    set_material_binding(asset_id, material_index);
    note_binding(asset_id, false);
    publish_bound(asset_id, false, true);
}

void Renderer::bind_decal_material(std::uint64_t asset_id, std::uint32_t index) {
    decal_material_binding_[asset_id] = index;
    ++binding_serial_;
    publish_bound(asset_id, false, true);
}

void Renderer::bind_skybox(std::uint64_t id, SkyboxMaterial material) {
    skyboxes_[id] = std::move(material);
    env_dirty_ = true;
    if (!run_time_object(id)) publish_bound(id, false, true);
}

void Renderer::publish_bound(std::uint64_t id, bool mesh, bool bound) {
    if (id == 0 || core::is_script_local_id(id)) return;
    const std::lock_guard lock(await_mutex_);
    std::unordered_set<std::uint64_t>& ids = mesh ? bound_mesh_ids_ : bound_material_ids_;
    if (bound) ids.insert(id);
    else ids.erase(id);
}

void Renderer::note_run_time_id(std::uint64_t id, bool alive) {
    if (id == 0 || core::is_script_local_id(id)) return;
    const std::lock_guard lock(await_mutex_);
    if (alive) run_time_ids_.insert(id);
    else run_time_ids_.erase(id);
}

std::size_t Renderer::run_time_ids_passed() const {
    const std::lock_guard lock(await_mutex_);
    return run_time_ids_.size();
}

void Renderer::pin_asset(std::uint64_t id) {
    if (id == 0 || core::is_script_local_id(id)) return;
    ++pins_[id];
    if (const auto it = std::lower_bound(release_unused_.begin(), release_unused_.end(), id); it != release_unused_.end() && *it == id) release_unused_.erase(it);
}

void Renderer::unpin_asset(std::uint64_t id) {
    const auto it = pins_.find(id);
    if (it == pins_.end()) return;
    if (--it->second == 0) pins_.erase(it);
}

bool Renderer::own_bound_for_scenes(std::uint64_t id) {
    const std::string key = hex_id(id);
    if (mesh_parts_bound(id) || mesh_binding_.contains(id)) {
        std::vector<std::string> part_keys;
        for (std::uint32_t p = 0; p < mesh_part_count(id); ++p) part_keys.push_back(p == 0 ? key : key + "#" + std::to_string(p));
        own_asset(id, AssetOwner::Scenes, std::move(part_keys));
        return true;
    }
    if (skybox_bound(id) || materials_->find(key) != 0xFFFFFFFFu || decal_materials_->find(key) != 0xFFFFFFFFu) {
        own_asset(id, AssetOwner::Scenes, {key});
        return true;
    }
    if (const auto sit = sprite_bindings_.find(id); sit != sprite_bindings_.end() && !runtime_sprite_pages_.contains(sit->second.page)) {
        own_asset(id, AssetOwner::Scenes);
        return true;
    }
    return false;
}

bool Renderer::asset_bound_now(std::uint64_t id) const {
    if (id == 0) return false;
    const std::lock_guard lock(await_mutex_);
    return bound_mesh_ids_.contains(id) || bound_material_ids_.contains(id) || bound_sprite_ids_.contains(id);
}

bool Renderer::material_bound_now(std::uint64_t id) const noexcept {
    return material_binding_.contains(id) || decal_material_binding_.contains(id) || skyboxes_.contains(id);
}

void Renderer::set_await_assets(bool on, bool awaiter_follows) noexcept {
    await_on_.store(on, std::memory_order_release);
    awaiter_due_ = on && awaiter_follows && !asset_awaiter_;
    if (on) return;
    await_version_.fetch_add(1, std::memory_order_acq_rel);  // a row that waited names its ids again
    await_.clear();
    new_awaits_.clear();
    awaited_pending_.store(0, std::memory_order_relaxed);
    if (open_documents_.empty()) return;
    // nobody ends them any more, and what they expect would wait without end
    open_documents_.clear();
    new_documents_.clear();
    documents_pending_.store(0, std::memory_order_relaxed);
    ++documents_due_;
}

void Renderer::set_asset_awaiter(std::function<void(std::span<const std::uint64_t>)> awaiter, std::function<void(AwaitedDocument&&)> documents) {
    asset_awaiter_ = std::move(awaiter);
    document_awaiter_ = std::move(documents);
    if (asset_awaiter_) awaiter_due_ = false;
    // what another awaiter had not ended goes to this one
    new_documents_.clear();
    for (const AwaitedDocument& d : open_documents_) new_documents_.push_back(d.serial);
    for (const auto& [id, e] : await_)
        if (e.state == Await::Awaited && std::find(new_awaits_.begin(), new_awaits_.end(), id) == new_awaits_.end()) new_awaits_.push_back(id);
}

void Renderer::await_document(AwaitedDocument document) {
    document.profiles = volumes_.given_serial();
    document.serial = ++document_serial_;
    // a newer one of a scene takes the place of one nobody was handed yet
    std::erase_if(open_documents_, [&](const AwaitedDocument& d) {
        return !document.scene.empty() && d.scene == document.scene && std::erase(new_documents_, d.serial) != 0;
    });
    new_documents_.push_back(document.serial);
    open_documents_.push_back(std::move(document));
    documents_pending_.store(open_documents_.size(), std::memory_order_relaxed);
}

void Renderer::finish_awaited_document(AwaitedDocumentEnd end) {
    const std::lock_guard lock(await_mutex_);
    documents_ended_.push_back(std::move(end));
}

void Renderer::note_document_assets(std::string_view scene, std::vector<std::uint64_t> ids) {
    if (scene.empty()) return;
    if (!ids.empty()) document_assets_.insert_or_assign(std::string(scene), std::move(ids));
    else if (const auto it = document_assets_.find(scene); it != document_assets_.end()) document_assets_.erase(it);
}

bool Renderer::document_names_profile(std::uint64_t id) const noexcept {
    return std::any_of(document_profiles_.begin(), document_profiles_.end(), [id](const auto& d) { return std::find(d.second.begin(), d.second.end(), id) != d.second.end(); });
}

std::span<const std::uint64_t> Renderer::document_assets(std::string_view scene) const noexcept {
    const auto it = document_assets_.find(scene);
    return it == document_assets_.end() ? std::span<const std::uint64_t>{} : std::span<const std::uint64_t>(it->second);
}

void Renderer::set_levels_beside(bool on) {
    levels_beside_.store(on, std::memory_order_release);
    if (on) return;
    const std::lock_guard lock(await_mutex_);
    wanted_levels_.clear();
}

void Renderer::want_levels(WantedLevels wanted) {
    const std::lock_guard lock(await_mutex_);
    if (levels_beside()) wanted_levels_.push_back(std::move(wanted));
}

std::vector<Renderer::WantedLevels> Renderer::take_wanted_levels() {
    const std::lock_guard lock(await_mutex_);
    levels_taken_ += wanted_levels_.size();
    return std::exchange(wanted_levels_, {});
}

void Renderer::end_levels(std::size_t count) {
    const std::lock_guard lock(await_mutex_);
    levels_taken_ -= std::min(levels_taken_, count);
}

std::size_t Renderer::levels_left() const {
    const std::lock_guard lock(await_mutex_);
    return wanted_levels_.size() + levels_taken_;
}

void Renderer::await_world(ecs::World& world) {
    if (!awaits_now()) return;
    note_run_time_parts();
    ecs::Query renderers(world, ecs::QueryDesc{{ecs::type_id<MeshRenderer>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : renderers.chunks()) {
        const std::span<const MeshRenderer> mrs = v.get_read<MeshRenderer>();
        for (const MeshRenderer& mr : mrs) {
            (void)await_settled(mr.mesh.id, true);
            const std::size_t slots = std::max<std::size_t>(1, material_count(mr));
            for (std::size_t s = 0; s < slots; ++s) (void)await_settled(material_of(mr, s), false);
        }
        if (v.column_read(ecs::type_id<SkinnedMesh>()) != nullptr) for (const MeshRenderer& mr : mrs) (void)await_skin_settled(mr.mesh.id);
    }
    const auto each = [&world]<class T>(auto&& ask) {
        ecs::Query rows(world, ecs::QueryDesc{{ecs::type_id<T>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : rows.chunks()) for (const T& row : v.get_read<T>()) ask(row);
    };
    each.template operator()<DecalProjector>([this](const DecalProjector& d) { (void)await_settled(d.material.id, false); });
    each.template operator()<SpriteRenderer>([this](const SpriteRenderer& s) { (void)await_sprite_settled(s.sprite.id); (void)await_settled(s.material.id, false); });
    each.template operator()<SpriteMask>([this](const SpriteMask& s) { (void)await_sprite_settled(s.sprite.id); });
    each.template operator()<Environment>([this](const Environment& e) { ask_skies(e); });
    for (ProceduralSource* s : procedural_sources_) s->await_assets(*this, world);
    hand_new_awaits();
}

void Renderer::finish_awaited_asset(std::uint64_t id, bool read) {
    {
        const std::lock_guard lock(await_mutex_);
        await_finishes_.emplace_back(id, read);
    }
    await_version_.fetch_add(1, std::memory_order_acq_rel);
}

bool Renderer::assets_visual_ready(std::uint64_t mesh, std::span<const std::uint64_t> materials) {
    if (!await_on_.load(std::memory_order_acquire)) return true;
    bool ready = true;
    const std::lock_guard lock(await_mutex_);
    const auto check = [&](std::uint64_t id, bool is_mesh) {
        if (!is_mesh && waiting_copies_.contains(id)) { ready = false; return; }
        if (id == 0 || core::is_script_local_id(id) || ended_ids_.contains(id) || run_time_ids_.contains(id)) return;
        if ((is_mesh ? bound_mesh_ids_ : bound_material_ids_).contains(id)) return;
        ready = false;
        if (await_asks_.size() < kMaxAsks) await_asks_.emplace_back(id, is_mesh);
    };
    check(mesh, true);
    for (const std::uint64_t m : materials) check(m, false);
    return ready;
}

bool Renderer::material_waits(std::uint64_t id) {
    if (id == 0 || material_bound_now(id) || unbindable_.contains(id)) return false;
    return awaits_now() ? !await_settled(id, false) : static_cast<bool>(asset_binder_);
}

void Renderer::note_unbound_sources() {
    std::erase_if(values_only_ids_, [this](std::uint64_t id) { return material_bound_now(id); });
    if (awaits_now()) return;
    for (const std::uint64_t id : values_only_ids_) {
        const auto lib = asset_materials_.find(id);
        const auto graph = graph_asset_materials_.find(id);
        if ((lib != asset_materials_.end() && lib->second.uploaded != lib->second.shared->material.version()) ||
            (graph != graph_asset_materials_.end() && graph->second.uploaded != graph->second.shared->material.version())) note_missed(id, MissedAsset::Material);
    }
    const std::lock_guard lock(await_mutex_);
    for (const std::uint64_t copy : waiting_copies_)
        if (const auto it = runtime_materials_.find(copy); it != runtime_materials_.end()) note_missed(it->second.waits_on, MissedAsset::Material);
}

void Renderer::note_material_values(std::uint64_t id) {
    const bool only = !material_bound_now(id);
    if (only) values_only_ids_.push_back(id);
    if (const auto it = asset_materials_.find(id); it != asset_materials_.end()) it->second.values_only = only;
    if (const auto it = graph_asset_materials_.find(id); it != graph_asset_materials_.end()) it->second.values_only = only;
}

void Renderer::record_copy_after(std::uint64_t id, std::uint64_t source) {
    const auto it = runtime_materials_.find(id);
    if (it == runtime_materials_.end()) return;
    if (const auto from = runtime_materials_.find(source); from != runtime_materials_.end()) source = from->second.waits_on;
    if (source == 0 || core::is_script_local_id(source) || material_bound_now(source)) return;
    it->second.waits_on = source;
    const std::lock_guard lock(await_mutex_);
    waiting_copies_.insert(id);
}

std::uint64_t Renderer::unbound_source(std::uint64_t id) const noexcept {
    if (const auto it = runtime_materials_.find(id); it != runtime_materials_.end()) id = it->second.waits_on;
    return id == 0 || core::is_script_local_id(id) || material_bound_now(id) ? 0 : id;
}

void Renderer::end_copy_wait(std::uint64_t id) {
    const std::lock_guard lock(await_mutex_);
    waiting_copies_.erase(id);
}

void Renderer::forget_ended_assets() {
    for (auto it = await_.begin(); it != await_.end();) {
        if (it->second.state == Await::Awaited) ++it;
        else it = await_.erase(it);
    }
    unbindable_.clear();
    skinless_.clear();
    {
        const std::lock_guard lock(await_mutex_);
        ended_ids_.clear();
    }
    await_version_.fetch_add(1, std::memory_order_acq_rel);
}

void Renderer::take_new_index() {
    forget_ended_assets();
    for (auto& [id, entry] : await_) entry.earlier_index = true;
    {
        const std::lock_guard lock(await_mutex_);
        for (const AwaitedDocumentEnd& end : documents_ended_) documents_lack_ = documents_lack_ || end.lacking;
    }
    if (std::exchange(documents_lack_, false) || !open_documents_.empty()) ++documents_due_;
}

void Renderer::note_synchronous_bind(std::uint64_t id, std::string_view by, bool ahead_pending) {
    if (!rebind_warnings_ || id == 0) return;
    ++rebound_;
    if (!rebind_warned_.insert(id).second) return;
    core::emit(core::Severity::Warning, "renderer", "material asset " + hex_id(id) + " was bound on a frame of play by " + std::string(by) +
        (ahead_pending ? " before its Assets.Bind finished" : ": Assets.Bind binds it off the frame ahead of its first use"));
}

Renderer::AwaitCounts Renderer::await_counts() const {
    AwaitCounts c;
    c.awaited = awaited_total_;
    c.frames_peak = awaited_frames_peak_;
    const std::size_t ids = awaited_pending_.load(std::memory_order_relaxed), documents = documents_awaited();
    c.pending = ids + documents;
    c.in_picture = std::min(in_picture_, ids) + documents;  // a scene's sky and probes show wherever the camera stands
    c.entries = await_.size();
    const std::lock_guard lock(await_mutex_);
    c.guarded = bound_mesh_ids_.size() + bound_material_ids_.size() + bound_sprite_ids_.size() + ended_ids_.size() + run_time_ids_.size();
    return c;
}

void Renderer::note_run_time_parts() {
    std::vector<std::pair<std::uint64_t, bool>> changed;
    for (const auto& [mesh, slot] : runtime_meshes_) {
        const std::uint32_t parts = std::max<std::uint32_t>(slot.mesh.submesh_count(), static_cast<std::uint32_t>(slot.store.size()));
        std::uint32_t& noted = run_time_part_counts_[mesh];
        if (noted == parts) continue;
        for (std::uint32_t i = std::max<std::uint32_t>(1, parts); i < noted; ++i) {
            run_time_parts_.erase(submesh_id(mesh, i));
            changed.emplace_back(submesh_id(mesh, i), false);
        }
        for (std::uint32_t i = std::max<std::uint32_t>(1, noted); i < parts; ++i) {
            run_time_parts_.emplace(submesh_id(mesh, i), std::pair{mesh, i});
            changed.emplace_back(submesh_id(mesh, i), true);
        }
        noted = parts;
    }
    if (changed.empty()) return;
    const std::lock_guard lock(await_mutex_);
    for (const auto& [id, alive] : changed) {
        if (alive) run_time_ids_.insert(id);
        else run_time_ids_.erase(id);
    }
}

void Renderer::forget_run_time_parts(std::uint64_t mesh) {
    const auto it = run_time_part_counts_.find(mesh);
    if (it == run_time_part_counts_.end()) return;
    const std::uint32_t noted = it->second;
    run_time_part_counts_.erase(it);
    if (noted < 2) return;
    const std::lock_guard lock(await_mutex_);
    for (std::uint32_t i = 1; i < noted; ++i) {
        run_time_parts_.erase(submesh_id(mesh, i));
        run_time_ids_.erase(submesh_id(mesh, i));
    }
}

bool Renderer::await_settled(std::uint64_t id, bool mesh, const Mat4* at, bool shown) {
    if (id == 0 || (mesh ? mesh_binding_.contains(id) : material_binding_.contains(id))) return true;
    if (const auto copy = mesh ? runtime_materials_.end() : runtime_materials_.find(id); copy != runtime_materials_.end()) {
        if (copy->second.waits_on == 0) return true;
        (void)await_settled(copy->second.waits_on, false, at, shown);
        return false;  // until its record is made
    }
    if (core::is_script_local_id(id) || run_time_object(id) || (!mesh && material_bound_now(id)) || unbindable_.contains(id)) return true;
    // a run-time mesh's later submesh binds at the frame start's sync, or never while it is empty: it passes as the mesh does
    if (mesh && run_time_part(id)) return true;
    const auto [it, fresh] = await_.try_emplace(id);
    it->second.kinds |= mesh ? kMeshSlot : kMaterialSlot;
    if (fresh) {
        it->second.since = frame_;
        new_awaits_.push_back(id);
        ++awaited_total_;
        awaited_pending_.fetch_add(1, std::memory_order_relaxed);
    }
    AwaitEntry& e = it->second;
    if (e.state != Await::Awaited) return true;
    if (at == nullptr) return false;
    if (e.placed != frame_) {
        e.placed = frame_;
        e.distance2 = std::numeric_limits<float>::infinity();
        e.in_picture = false;
    }
    const Mat4& eye = await_view_;
    const float x = at->m[12] - eye.m[12], y = at->m[13] - eye.m[13], z = at->m[14] - eye.m[14], d2 = x * x + y * y + z * z;
    e.distance2 = std::min(e.distance2, d2);
    const bool before = -(x * eye.m[8] + y * eye.m[9] + z * eye.m[10]) > 0.0f;
    e.in_picture = e.in_picture || (shown && d2 <= (before ? kPictureReach * kPictureReach : kPictureBeside * kPictureBeside));
    return false;
}

bool Renderer::await_skin_settled(std::uint64_t mesh) {
    if (mesh == 0 || has_skin(mesh) || core::is_script_local_id(mesh) || run_time_object(mesh) || run_time_part(mesh) || skinless_.contains(mesh) || unbindable_.contains(mesh)) return true;
    const auto [it, fresh] = await_.try_emplace(mesh);
    it->second.kinds |= kMeshSlot | kSkinSlot;
    if (fresh) {
        it->second.since = frame_;
        new_awaits_.push_back(mesh);
        ++awaited_total_;
        awaited_pending_.fetch_add(1, std::memory_order_relaxed);
    }
    return it->second.state != Await::Awaited;
}

void Renderer::ask_skies(const Environment& e) {
    (void)await_settled(e.skybox.id, false);
    if (e.reflection_mode == ReflectionMode::Custom) (void)await_settled(e.custom_reflection.id, false);
}

void Renderer::ask_unbound_scenery() {
    if (!awaits_now()) return;
    for (const ExtractedDecal& d : extractor_.decals) (void)await_settled(d.projector.material.id, false);
    if (extractor_.environment.valid) ask_skies(extractor_.environment.environment);
}

bool Renderer::await_sprite_settled(std::uint64_t id) {
    if (id == 0 || sprite_bindings_.contains(id) || sprite_pages_.contains(id) || core::is_script_local_id(id) || unbindable_.contains(id)) return true;
    const auto [it, fresh] = await_.try_emplace(id);
    it->second.kinds |= kSpriteSlot;
    // a sprite's place is not asked for: it is read first and the first picture waits for it
    it->second.in_picture = true;
    it->second.distance2 = 0;
    if (fresh) {
        it->second.since = frame_;
        new_awaits_.push_back(id);
        ++awaited_total_;
        awaited_pending_.fetch_add(1, std::memory_order_relaxed);
    }
    return it->second.state != Await::Awaited;
}

void Renderer::ask_unbound_sprites(bool awaiting) {
    for (const std::uint64_t id : extractor_.unbound_sprites) {
        if (awaiting) (void)await_sprite_settled(id);
        else note_missed(id, MissedAsset::Sprite);
    }
}

// In a running game every few frames, for a picture that waits every one: it ends by the count.
void Renderer::order_awaited() {
    const float* now = camera_.world.m;
    const float* then = await_view_.m;
    const float x = now[12] - then[12], y = now[13] - then[13], z = now[14] - then[14];
    const bool measured = await_viewed_ && x * x + y * y + z * z <= kPictureBeside * kPictureBeside && now[8] * then[8] + now[9] * then[9] + now[10] * then[10] > 0.9f;
    await_view_ = camera_.world;
    await_viewed_ = true;
    if (awaited_pending_.load(std::memory_order_relaxed) == 0) { in_picture_ = 0; return; }
    // the camera is new or elsewhere: the rows that wait are measured again, and until then one may stand in the picture
    if (!measured) {
        in_picture_ = 1;
        await_version_.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    if (!picture_waits_ && frame_ < next_order_) return;
    next_order_ = frame_ + kOrderFrames;
    in_picture_ = 0;
    order_scratch_.clear();
    for (const auto& [id, e] : await_) {
        if (e.state != Await::Awaited) continue;
        in_picture_ += e.in_picture ? 1u : 0u;
        order_scratch_.emplace_back(!e.in_picture, e.distance2, id);
    }
    const std::size_t n = std::min(order_scratch_.size(), kOrdered);
    std::partial_sort(order_scratch_.begin(), order_scratch_.begin() + static_cast<std::ptrdiff_t>(n), order_scratch_.end());
    const std::lock_guard lock(await_mutex_);
    awaited_order_.clear();
    for (std::size_t i = 0; i < n; ++i) awaited_order_.push_back(std::get<2>(order_scratch_[i]));
    ++awaited_order_version_;
}

bool Renderer::awaited_order(std::uint64_t& seen, std::vector<std::uint64_t>& ids) const {
    const std::lock_guard lock(await_mutex_);
    if (seen == awaited_order_version_) return false;
    seen = awaited_order_version_;
    ids = awaited_order_;
    return true;
}

bool Renderer::AwaitGate::settled(std::uint64_t id, bool mesh) { return r_.await_settled(id, mesh, at_, shown_); }
bool Renderer::AwaitGate::skin_settled(std::uint64_t mesh) { return r_.await_skin_settled(mesh); }

bool Renderer::AwaitGate::still_bound(std::uint64_t id, bool mesh) const {
    if (id == 0 || (mesh ? r_.mesh_binding_.contains(id) : r_.material_binding_.contains(id))) return true;
    return core::is_script_local_id(id) || r_.run_time_object(id) || (mesh && r_.run_time_part(id)) || (!mesh && r_.material_bound_now(id));
}

// The ids the extract and IsVisualReady found unbound and the documents asked for, to the streamer under the same gate as a prefab's.
void Renderer::hand_new_awaits() {
    if ((new_awaits_.empty() && new_documents_.empty()) || awaiter_due_) return;
    const bool on = await_on_.load(std::memory_order_acquire);
    const std::vector<std::uint64_t> ids = std::move(new_awaits_);
    const std::vector<std::uint64_t> documents = std::move(new_documents_);
    new_awaits_.clear();
    new_documents_.clear();
    for (const std::uint64_t id : ids)
        if (const auto it = await_.find(id); it != await_.end() && (it->second.kinds & kSkinSlot) != 0) it->second.skin_asked = true;
    if (on && asset_awaiter_ && !ids.empty()) asset_awaiter_(ids);
    for (const std::uint64_t serial : documents) {
        const auto d = std::find_if(open_documents_.begin(), open_documents_.end(), [&](const AwaitedDocument& o) { return o.serial == serial; });
        if (d == open_documents_.end()) continue;
        if (on && document_awaiter_) document_awaiter_(AwaitedDocument(*d));
        else new_documents_.push_back(serial);
    }
}

void Renderer::drain_awaited() {
    note_run_time_parts();
    std::vector<std::pair<std::uint64_t, bool>> finishes, asks;
    std::vector<AwaitedDocumentEnd> documents;
    {
        const std::lock_guard lock(await_mutex_);
        finishes.swap(await_finishes_);
        asks.swap(await_asks_);
        documents.swap(documents_ended_);
    }
    for (AwaitedDocumentEnd& end : documents) {
        const auto d = std::find_if(open_documents_.begin(), open_documents_.end(), [&](const AwaitedDocument& o) { return o.serial == end.serial; });
        if (d == open_documents_.end()) continue;
        if (d->effects) note_document_assets(d->scene, std::move(end.named));
        documents_lack_ = documents_lack_ || end.lacking;
        open_documents_.erase(d);
    }
    // what a document brought may start in the next frame and name ids of its own: it counts for this frame yet
    documents_pending_.store(open_documents_.size() + documents.size(), std::memory_order_relaxed);
    for (const auto& [id, read] : finishes) {
        const auto it = await_.find(id);
        if (it == await_.end() || it->second.state != Await::Awaited) continue;
        const bool skin_missing = read && (it->second.kinds & kSkinSlot) != 0 && !has_skin(id);
        // named by a SkinnedMesh only after it was asked for: asked once more, with its skin
        if (skin_missing && !it->second.skin_asked) { new_awaits_.push_back(id); continue; }
        if (skin_missing) skinless_.insert(id);
        const bool sprite_missing = (it->second.kinds & kSpriteSlot) != 0 && !sprite_bindings_.contains(id) && !sprite_pages_.contains(id);
        // The texture's answer crossed the new index. Keep this request pending for the sprite.
        if (sprite_missing && std::exchange(it->second.earlier_index, false)) { new_awaits_.push_back(id); continue; }
        awaited_frames_peak_ = std::max(awaited_frames_peak_, frame_ - it->second.since);
        awaited_pending_.fetch_sub(1, std::memory_order_relaxed);
        if (read) {
            const bool mesh_wrong = (it->second.kinds & kMeshSlot) != 0 && !mesh_binding_.contains(id);
            const bool material_wrong = (it->second.kinds & kMaterialSlot) != 0 && !material_bound_now(id);
            if (!mesh_wrong && !material_wrong && !sprite_missing) {
                await_.erase(it);
                continue;
            }
            const auto part = mesh_wrong ? MissedAsset::Mesh : material_wrong ? MissedAsset::Material : MissedAsset::Sprite;
            const std::optional<std::string> path = slot_source_ ? slot_source_(id, part) : std::string{};
            if (!path) {
                // A new import replaces this read. Leave the slot eligible for its binding.
                it->second.state = Await::Failed;
            } else {
                // the read is done and the slot's table still lacks it: it is another kind of asset, never read again for this slot
                it->second.state = Await::WrongKind;
                unbindable_.insert(id);
                const char* slot = mesh_wrong ? "a mesh" : material_wrong ? "a material" : "a sprite";
                const char* kind = mesh_wrong ? "mesh" : material_wrong ? "material" : "sprite";
                core::emit(core::Severity::Error, "renderer", "asset " + (path->empty() ? hex_id(id) : *path) + " in " + slot + " slot did not bind as a " + kind + " (another kind of asset, or its binding failed): the slot draws without it");
            }
        } else {
            it->second.state = Await::Failed;
        }
        if ((it->second.kinds & kMeshSlot) != 0) note_binding(id, true);
        if ((it->second.kinds & kMaterialSlot) != 0) note_binding(id, false);
        const std::lock_guard lock(await_mutex_);
        ended_ids_.insert(id);
    }
    if (!awaits_now()) return;
    for (const auto& [id, mesh] : asks) (void)await_settled(id, mesh);
}

}  // namespace jage::renderer
