// source: own, manual 15 "Releasing assets"

// The scenes' assets freed once no user names them, and the missed ones bound again (manual 15, "Releasing assets").
#include <algorithm>
#include <cstdio>
#include <ranges>
#include <string>
#include <variant>

#include "jage/assets/model_reads.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace {

void visit_strings(const core::json::Value& v, const auto& visit) {
    switch (v.type()) {
        case core::json::Type::String: visit(v.as_string()); break;
        case core::json::Type::Array: for (const core::json::Value& e : v.as_array()) visit_strings(e, visit); break;
        case core::json::Type::Object: for (const auto& [key, e] : v.as_object()) visit_strings(e, visit); break;
        default: break;
    }
}

void profile_textures(const VolumeProfile& p, std::set<std::string, std::less<>>& out) {
    for (const std::string* k : {&p.settings.bloom.dirt_texture.value, &p.settings.color_lookup.texture.value, &p.settings.film_grain.texture.value})
        if (!k->empty()) out.insert(*k);
}

const Renderer::StoreName* store_name(std::span<const Renderer::StoreName> names, std::string_view key) {
    key = key.substr(0, key.find('#'));
    const auto it = std::ranges::lower_bound(names, key, std::less<>{}, [](const Renderer::StoreName& n) -> std::string_view { return n.key; });
    return it != names.end() && it->key == key ? &*it : nullptr;
}

}  // namespace

void Renderer::own_asset(std::uint64_t asset_id, AssetOwner owner, std::vector<std::string> store_keys) {
    if (asset_id == 0) return;
    // bound again before the frame start that frees it: it stays
    if (release_pending_) if (const auto it = std::lower_bound(release_unused_.begin(), release_unused_.end(), asset_id); it != release_unused_.end() && *it == asset_id) release_unused_.erase(it);
    if (owner == AssetOwner::Streamed) {
        if (caller_assets_.contains(asset_id) || scene_assets_.contains(asset_id)) return;
        std::vector<std::string>& keys = streamed_assets_[asset_id];
        for (std::string& k : store_keys) if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(std::move(k));
        return;
    }
    if (owner == AssetOwner::Caller) {
        caller_assets_.insert(asset_id);
        scene_assets_.erase(asset_id);
        if (const auto it = asset_textures_.find(asset_id); it != asset_textures_.end())
            for (const std::string& k : it->second) { caller_textures_.insert(k); scene_textures_.erase(k); }
        return;
    }
    if (caller_assets_.contains(asset_id)) return;
    std::vector<std::string>& keys = scene_assets_[asset_id];
    for (std::string& k : store_keys) if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(std::move(k));
}

void Renderer::own_asset_textures(std::uint64_t asset_id, const TextureStore::TouchLog& log, AssetOwner owner) {
    std::vector<std::string>& read = asset_textures_[asset_id];
    for (const std::string& k : log.read) if (std::find(read.begin(), read.end(), k) == read.end()) {
        read.push_back(k);
        texture_users_[k].insert(asset_id);
    }
    if (owner == AssetOwner::Caller || caller_assets_.contains(asset_id)) {
        for (const std::string& k : read) { caller_textures_.insert(k); scene_textures_.erase(k); }
        return;
    }
    for (const std::string& k : log.added) if (!caller_textures_.contains(k)) scene_textures_.insert(k);
}

std::vector<std::string> Renderer::forget_asset_textures(std::uint64_t id) {
    auto node = asset_textures_.extract(id);
    if (node.empty()) return {};
    for (const std::string& key : node.mapped()) {
        const auto it = texture_users_.find(key);
        it->second.erase(id);
        if (it->second.empty()) texture_users_.erase(it);
    }
    return std::move(node.mapped());
}

void Renderer::own_impostor(std::uint64_t mesh_asset, std::uint64_t impostor_key, std::string material_key, AssetOwner owner) {
    if (mesh_asset == 0 || owner == AssetOwner::Caller || caller_assets_.contains(mesh_asset)) return;
    own_asset(mesh_asset, owner);
    auto& list = scene_impostors_[mesh_asset];
    const auto same = [&](const auto& p) { return p.first == impostor_key; };
    if (const auto it = std::find_if(list.begin(), list.end(), same); it != list.end()) it->second = std::move(material_key);
    else list.emplace_back(impostor_key, std::move(material_key));
}

void Renderer::free_impostor(std::string_view key) {
    const std::uint32_t material = materials_->find(key);
    for (const auto& [impostor, bound] : impostor_binding_) if (material != 0xFFFFFFFFu && bound == material) return;
    (void)materials_->remove(key);
    for (const char* array : {"#albedo", "#normal", "#surface", "#depth"}) if (textures_->remove(std::string(key) + array)) ++freed_textures_;
}

void Renderer::own_hlod_set(std::string_view scene_name, std::string set_key, AssetOwner owner) {
    const std::uint64_t id = scene::scene_asset_id(scene_name);
    own_asset(id, owner);
    if (owner == AssetOwner::Caller || caller_assets_.contains(id)) scene_hlod_sets_.erase(id);
    else scene_hlod_sets_[id] = std::move(set_key);
}

void Renderer::pin_texture(std::string_view key) {
    caller_textures_.insert(std::string(key));
    if (const auto it = scene_textures_.find(key); it != scene_textures_.end()) scene_textures_.erase(it);
}

void Renderer::note_drawn(std::uint64_t mesh, std::uint64_t material) {
    if (scene_assets_.contains(mesh)) drawn_assets_.insert(mesh);
    if (scene_assets_.contains(material)) drawn_assets_.insert(material);
}

std::vector<std::uint64_t> Renderer::scene_asset_ids() const {
    std::vector<std::uint64_t> out;
    out.reserve(scene_assets_.size());
    for (const auto& [id, keys] : scene_assets_) out.push_back(id);
    return out;
}

void Renderer::release_unused_assets(const scene::AssetUsers& users) {
    release_unused_.clear();
    std::size_t kept_by_pins = 0;
    // a streamed chunk may hold an asset no live entity names yet (its rows enter at its activation): it stays; so does a pinned or a drawn one
    for (const auto& [id, keys] : scene_assets_) {
        if (!users.unused(id) || streamed_assets_.contains(id) || drawn_lately(id)) continue;
        if (kept_by_pin(id)) { ++kept_by_pins; continue; }
        release_unused_.push_back(id);
    }
    release_pending_ = true;
    if (kept_by_pins != 0)
        core::emit(core::Severity::Warning, "renderer", "the release keeps " + std::to_string(kept_by_pins) + " assets no entity names yet because Assets.Bind pins them for what comes next; each goes at the first release after its handle is disposed");
}

std::size_t Renderer::release_all_streamed() {
    while (!streamed_sets_.empty()) remove_streamed_hlod_set(std::string(streamed_sets_.begin()->first));
    streamed_sources_.clear();
    streamed_pending_.clear();
    std::vector<std::uint64_t> ids;
    ids.reserve(streamed_assets_.size());
    for (const auto& [id, keys] : streamed_assets_) ids.push_back(id);
    std::size_t freed = free_streamed_assets(ids);
    // a unit that leaves keeps the skies and impostors it brought, the world does not
    std::vector<std::uint64_t> left(streamed_skies_.begin(), streamed_skies_.end()), gone;
    for (const auto& [mesh, impostors] : scene_impostors_) left.push_back(mesh);
    for (const std::uint64_t id : left)
        if (!caller_assets_.contains(id) && !scene_assets_.contains(id) && !kept_by_pin(id) && free_environment_asset(id)) gone.push_back(id);
    std::erase_if(streamed_skies_, [this](std::uint64_t id) { return !skyboxes_.contains(id); });
    notify_freed(gone);
    freed_environment_ += gone.size();
    freed += gone.size();
    if (freed != 0 || sweep_due_) sweep_textures();
    return freed;
}

std::size_t Renderer::release_streamed_assets(std::span<const std::uint64_t> ids, bool sweep) {
    const std::size_t freed = free_streamed_assets(ids);
    if (freed != 0 && sweep) sweep_textures();
    else if (freed != 0) sweep_due_ = true;
    return freed;
}

std::size_t Renderer::free_streamed_assets(std::span<const std::uint64_t> ids) {
    JAGE_PROFILE_ZONE("renderer.release-streamed", "renderer");
    std::size_t freed = 0;
    std::vector<std::uint64_t> gone;
    // a sprite page's id releases the page's sprites the streamer bound with it
    std::vector<std::uint64_t> all(ids.begin(), ids.end());
    for (const std::uint64_t id : ids)
        if (const auto p = sprite_pages_.find(id); p != sprite_pages_.end() && p->second.owns_texture)
            for (const std::uint64_t s : sprite_page_members(id)) if (s != id && streamed_assets_.contains(s)) all.push_back(s);
    for (const std::uint64_t id : all) {
        const auto it = streamed_assets_.find(id);
        if (it == streamed_assets_.end()) continue;
        const std::vector<std::string> keys = std::move(it->second);
        streamed_assets_.erase(it);
        // a scene or the caller bound it as well: theirs now
        if (caller_assets_.contains(id) || scene_assets_.contains(id)) continue;
        if (kept_by_pin(id)) {
            // a pinned sprite goes to the scenes, so the first release after its unpin frees it and its page
            if (sprite_bindings_.contains(id) || sprite_pages_.contains(id)) own_asset(id, AssetOwner::Scenes);
            continue;
        }
        const bool mesh = free_mesh_asset(id, keys);
        const bool material = free_material_asset(id, keys);
        const bool sprite = free_sprite_asset(id);
        const bool parts = free_streamed_parts(id);
        if (mesh) { ++freed_meshes_; ++freed; }
        if (material) { ++freed_materials_; ++freed; }
        if (sprite) ++freed;
        if (parts) { ++freed_environment_; ++freed; }
        if (mesh || material || sprite || parts) gone.push_back(id);
        if (skyboxes_.contains(id)) streamed_skies_.insert(id);
        forget_asset_textures(id);
    }
    notify_freed(gone);
    return freed;
}

void Renderer::texture_replaced(std::string_view key) {
    const std::array<std::uint32_t, 2> size = textures_->size(key);
    const std::uint32_t index = textures_->find(key);
    refresh_texture_users(key, index, true, true, size[0], size[1]);
    // a post effect and a probe hold the texture's place, a sky's bake its texels
    if (const std::string name(key); post_textures_.contains(name)) {
        if (index != 0) bind_post_texture(name, index, size[0], size[1]);
        else unbind_post_texture(name);
    }
    for (const auto& [id, sky] : skyboxes_)
        env_dirty_ = env_dirty_ || std::ranges::any_of(sky.textures, [key](const auto& t) { return t.second == key; });
    std::vector<std::uint64_t> cubes;
    for (const auto& [id, cube] : probe_cubemaps_) if (cube == key) cubes.push_back(id);
    for (const std::uint64_t id : cubes) bind_reflection_cubemap(id, std::string(key));
}

std::vector<std::uint64_t> Renderer::texture_readers(std::string_view key) const {
    const auto it = texture_users_.find(std::string(key));
    if (it == texture_users_.end()) return {};
    return {it->second.begin(), it->second.end()};
}

bool Renderer::bound_for_caller(std::span<const std::uint64_t> ids, std::span<const StoreName> names) const {
    if (std::ranges::any_of(ids, [this](std::uint64_t id) { return caller_binds(id); })) return true;
    return std::ranges::any_of(asset_textures_, [&](const auto& a) {
        return caller_binds(a.first) && std::ranges::any_of(a.second, [&](const std::string& key) { return store_name(names, key) != nullptr; });
    });
}

std::vector<Renderer::BoundAsset> Renderer::bound_assets(std::span<const std::uint64_t> ids, std::span<const StoreName> names) const {
    std::map<std::uint64_t, std::uint8_t> found;
    const auto read = [names](std::string_view key) { return store_name(names, key) != nullptr; };
    const auto by_file = [&](std::uint64_t id) { if (!caller_binds(id)) found.try_emplace(id); };
    const auto texture = [this](std::string_view key) {
        const rhi::Format f = textures_->own_format(key);
        const bool linear = f == rhi::Format::RGBA8Unorm || (rhi::format_is_compressed(f) && !rhi::format_is_srgb(f));
        return static_cast<std::uint8_t>(linear ? kTexturePart | kLinearTexturePart : kTexturePart);
    };
    for (const std::uint64_t id : ids) {
        if (mesh_binding_.contains(id) || material_bound_now(id) || volumes_.profile(id) != nullptr || sprite_bindings_.contains(id) || sprite_pages_.contains(id)) by_file(id);
        std::uint8_t parts = 0;
        if (probe_faces_bound_.contains(id)) parts |= kProbeFacesPart;
        if (probe_cubemaps_.contains(id)) parts |= kProbeCubePart;
        if (light_cookies_.contains(id)) parts |= kLightCookiePart;
        if (light_profiles_.contains(id)) parts |= kLightProfilePart;
        if (const auto it = asset_texture_keys_.find(id); it != asset_texture_keys_.end() && textures_->find(it->second) != 0) parts |= texture(it->second);
        if (parts != 0) found[id] |= parts;
    }
    std::map<std::uint64_t, std::uint64_t> sets;
    for (const auto& [id, keys] : asset_textures_) {
        if (!material_bound_now(id) || std::ranges::none_of(keys, read)) continue;
        by_file(id);
        for (const auto& key : keys) if (const StoreName* n = store_name(names, key); n != nullptr && n->set != 0) { sets.emplace(id, n->set); break; }
    }
    for (const auto& [id, sky] : skyboxes_) if (std::ranges::any_of(sky.textures, [&](const auto& t) { return read(t.second); })) by_file(id);
    for (const auto& [id, profile] : volumes_.profiles()) {
        std::set<std::string, std::less<>> keys;
        profile_textures(profile, keys);
        if (std::ranges::any_of(keys, read)) by_file(id);
    }
    for (const std::string& key : caller_textures_)
        if (const StoreName* n = store_name(names, key); n != nullptr && n->asset != 0 && textures_->find(key) != 0) found[n->asset] |= texture(key);
    std::vector<BoundAsset> out;
    for (const auto& [id, parts] : found) { const auto set = sets.find(id); out.push_back({id, parts, set != sets.end() ? set->second : 0}); }
    return out;
}

void Renderer::note_missing_part(std::uint64_t id, AssetPart part) {
    if (id != 0 && !core::is_script_local_id(id) && missing_parts_.size() < 4096) missing_parts_[id] |= part;
}

std::vector<Renderer::BoundAsset> Renderer::take_missing_parts(const std::function<bool(std::uint64_t)>& in_chunk) {
    // The player has a frame-start binder too. Leave it just the lamps outside the stream.
    if (in_chunk) std::erase_if(missed_assets_, [&](const auto& missed) {
        const auto [id, kind] = missed;
        if ((kind != MissedAsset::LightCookie && kind != MissedAsset::LightProfile) || !in_chunk(id)) return false;
        note_missing_part(id, kind == MissedAsset::LightCookie ? kLightCookiePart : kLightProfilePart);
        return true;
    });
    std::vector<BoundAsset> out;
    for (const auto& [id, parts] : missing_parts_) out.push_back({id, parts});
    missing_parts_.clear();
    return out;
}

void Renderer::unbind_asset_part(std::uint64_t id, AssetPart part) {
    if (part == kProbeFacesPart && probe_faces_bound_.erase(id) != 0) probe_bound_at_[id] = ++probe_binding_generation_;
    if (part == kProbeCubePart && probe_cubemaps_.erase(id) != 0) probe_bound_at_[id] = ++probe_binding_generation_;
    if (part == kLightCookiePart) light_cookies_.erase(id);
    if (part == kLightProfilePart) light_profiles_.erase(id);
}

bool Renderer::profile_reads(const std::string& key, std::uint64_t except) const {
    const auto it = texture_users_.find(key);
    if (it == texture_users_.end()) return false;
    for (const auto id : it->second) {
        if (id == except) continue;
        const VolumeProfile* const p = volumes_.profile(id);
        if (p == nullptr) continue;
        const auto& s = p->settings;
        if (s.bloom.dirt_texture.value == key || s.color_lookup.texture.value == key || s.film_grain.texture.value == key) return true;
    }
    return false;
}

// A volume profile stays bound, as the start binds every one, and gives back its pictures; a probe's and a lamp's go.
bool Renderer::free_streamed_parts(std::uint64_t id) {
    bool any = probe_faces_bound_.contains(id) || probe_cubemaps_.contains(id) || light_cookies_.contains(id) || light_profiles_.contains(id);
    for (const AssetPart part : {kProbeFacesPart, kProbeCubePart, kLightCookiePart, kLightProfilePart}) unbind_asset_part(id, part);
    const VolumeProfile* const profile = volumes_.profile(id);
    if (profile == nullptr) return any;
    std::set<std::string, std::less<>> keys;
    profile_textures(*profile, keys);
    for (const std::string& k : keys) if (scene_textures_.contains(k) && !profile_reads(k, id)) any = post_textures_.erase(k) != 0 || any;
    return any;
}

void Renderer::hold_textures(const void* owner, HeldTextures held) {
    if (!held) held_textures_.erase(owner);
    else held_textures_[owner] = std::move(held);
}

void Renderer::release_replaced(std::uint64_t id) {
    if (caller_assets_.contains(id)) return;
    if (sprite_bindings_.contains(id) || sprite_pages_.contains(id)) {
        const std::uint64_t ids[1] = {id};
        if (free_streamed_assets(ids) != 0) sweep_due_ = true;
        return;
    }
    std::vector<std::string> keys;
    if (const auto it = streamed_assets_.find(id); it != streamed_assets_.end()) { keys = std::move(it->second); streamed_assets_.erase(it); }
    // a scene's asset stays the scene's
    if (const auto it = scene_assets_.find(id); it != scene_assets_.end()) keys.insert(keys.end(), it->second.begin(), it->second.end());
    if (keys.empty()) return;
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    const bool mesh = free_mesh_asset(id, keys);
    const bool material = free_material_asset(id, keys);
    if (!mesh && !material) return;
    if (mesh) ++freed_meshes_;
    if (material) ++freed_materials_;
    forget_asset_textures(id);
    sweep_due_ = true;
    const std::uint64_t gone[1] = {id};
    notify_freed(gone);
}

void Renderer::drop_streamed_textures(const TextureStore::TouchLog& log) {
    if (log.added.empty()) return;
    for (const std::string& k : log.added) if (!caller_textures_.contains(k)) scene_textures_.insert(k);
    sweep_due_ = true;
}

std::uint64_t Renderer::add_freed_listener(FreedListener listener) {
    const std::lock_guard lock(freed_listeners_mutex_);
    freed_listeners_.emplace_back(++freed_listener_serial_, std::move(listener));
    return freed_listener_serial_;
}

void Renderer::remove_freed_listener(std::uint64_t token) {
    const std::lock_guard lock(freed_listeners_mutex_);
    std::erase_if(freed_listeners_, [token](const auto& l) { return l.first == token; });
}

void Renderer::notify_freed(std::span<const std::uint64_t> ids) {
    if (ids.empty()) return;
    const std::lock_guard lock(freed_listeners_mutex_);
    for (const auto& [token, listener] : freed_listeners_) listener(ids);
}

void Renderer::set_asset_binder(std::function<bool(std::uint64_t, MissedAsset)> binder) {
    asset_binder_ = std::move(binder);
    forget_ended_assets();
}

Renderer::AssetCounts Renderer::asset_counts() const noexcept {
    AssetCounts c;
    c.meshes = meshes_ ? meshes_->live_count() : 0;
    c.materials = (materials_ ? materials_->live_count() : 0) + (decal_materials_ ? decal_materials_->live_count() : 0);
    c.textures = textures_ ? textures_->count() : 0;
    c.scene_assets = scene_assets_.size();
    c.freed_meshes = freed_meshes_;
    c.freed_materials = freed_materials_;
    c.freed_textures = freed_textures_;
    c.texture_sweeps = texture_sweeps_;
    c.freed_environment = freed_environment_;
    c.rebound = rebound_;
    return c;
}

bool Renderer::free_mesh_asset(std::uint64_t id, const std::vector<std::string>& keys) {
    bool any = false;
    for (const std::string& k : keys) any = meshes_->remove(k) || any;
    const std::uint32_t parts = mesh_parts_bound(id) ? mesh_part_count(id) : 0;
    for (std::uint32_t p = 0; p < parts; ++p) {
        binding_serial_ += mesh_binding_.erase(mesh_part_key(id, p));
        release_skin(mesh_part_key(id, p));
    }
    binding_serial_ += mesh_binding_.erase(id);
    publish_bound(id, true, false);
    if (mesh_parts_.erase(id) != 0) { ++mesh_parts_version_; any = true; }
    return any;
}

bool Renderer::free_material_asset(std::uint64_t id, const std::vector<std::string>& keys) {
    bool any = false;
    for (const std::string& k : keys) {
        const std::uint32_t index = materials_->find(k);
        if (index != 0xFFFFFFFFu) {
            // the property-block copies of the record go with it, their keys reused
            for (auto it = derived_materials_.begin(); it != derived_materials_.end();) {
                if (it->first.first != index) { ++it; continue; }
                if (!it->second.key.empty()) { (void)materials_->remove(it->second.key); free_derived_keys_.push_back(it->second.key); }
                census_flipped_indices_.erase(it->second.index);
                unflagged_flipped_warned_.erase(it->second.index);
                it = derived_materials_.erase(it);
            }
            for (auto it = graph_instance_overrides_.begin(); it != graph_instance_overrides_.end();) {
                if (it->first.first != index) { ++it; continue; }
                free_graph_instance_slot(it->second);
                it = graph_instance_overrides_.erase(it);
            }
            if (graph_instance_overrides_.empty()) { graph_instance_words_.clear(); graph_instance_free_.clear(); graph_instance_dirty_ = true; }
            census_flipped_indices_.erase(index);
            unflagged_flipped_warned_.erase(index);
            any = materials_->remove(k) || any;
        }
        any = decal_materials_->remove(k) || any;
    }
    const std::size_t unbound = erase_material_binding(id);
    binding_serial_ += unbound + decal_material_binding_.erase(id);
    publish_bound(id, false, material_bound_now(id));
    any = unbound != 0 || any;
    forget_asset_material(id);
    return any;
}

// a sky, a volume profile, a probe's faces or cube, the impostors of a mesh, a scene's far-field set: whichever the id bound
bool Renderer::free_environment_asset(std::uint64_t id) {
    bool any = false;
    if (skyboxes_.erase(id) != 0) { env_dirty_ = true; any = true; publish_bound(id, false, material_bound_now(id)); }
    any = volumes_.unbind_profile(id) || any;
    if (probe_faces_bound_.erase(id) + probe_cubemaps_.erase(id) != 0) { probe_bound_at_.erase(id); any = true; }
    any = light_cookies_.erase(id) + light_profiles_.erase(id) != 0 || any;
    if (const auto it = scene_impostors_.find(id); it != scene_impostors_.end()) {
        const auto list = std::move(it->second);
        scene_impostors_.erase(it);
        for (const auto& [key, material] : list) {
            any = impostor_binding_.contains(key) || any;
            unbind_impostor(key);
            free_impostor(material);
        }
    }
    if (const auto it = scene_hlod_sets_.find(id); it != scene_hlod_sets_.end()) {
        remove_hlod_proxies(it->second);
        scene_hlod_sets_.erase(it);
        any = true;
    }
    return any;
}

void Renderer::perform_release() {
    if (!release_pending_) return;
    JAGE_PROFILE_ZONE("renderer.release", "renderer");
    release_pending_ = false;
    const std::vector<std::uint64_t> unused = std::move(release_unused_);
    release_unused_.clear();
    std::set<std::string, std::less<>> profile_keys;
    std::vector<std::uint64_t> gone;
    for (const std::uint64_t id : unused) {
        const auto it = scene_assets_.find(id);
        if (it == scene_assets_.end() || kept_by_pin(id) || drawn_lately(id)) continue;
        const std::vector<std::string> keys = std::move(it->second);
        scene_assets_.erase(it);
        if (const VolumeProfile* p = volumes_.profile(id)) profile_textures(*p, profile_keys);
        const bool mesh = free_mesh_asset(id, keys);
        const bool material = free_material_asset(id, keys);
        const bool environment = free_environment_asset(id);
        const bool sprite = free_sprite_asset(id);
        if (mesh) ++freed_meshes_;
        if (material) ++freed_materials_;
        if (environment) ++freed_environment_;
        if (mesh || material || environment || sprite) gone.push_back(id);
        forget_asset_textures(id);
    }
    notify_freed(gone);
    // a freed profile's lens dirt and lookup bindings go once no bound profile names them
    for (const std::string& k : profile_keys) if (!profile_reads(k, 0)) post_textures_.erase(k);
    sweep_textures();
}

// A texture stays while anything that stays reads it: an asset's binding, a runtime material, a property block, a post binding, a sky
// or a probe's cube.
void Renderer::sweep_textures() {
    sweep_due_ = false;
    ++texture_sweeps_;
    const std::set<std::string, std::less<>> read = textures_read();
    for (auto it = scene_textures_.begin(); it != scene_textures_.end();) {
        if (read.contains(*it)) { ++it; continue; }
        if (textures_->remove(*it)) ++freed_textures_;
        it = scene_textures_.erase(it);
    }
}

void Renderer::remove_unread_texture(const std::string& key) {
    if (key.empty()) return;
    // still read (a runtime sprite or a block over its key): the first sweep after its last reader frees it
    if (textures_read().contains(key) || std::ranges::any_of(sprite_pages_, [&](const auto& p) { return p.second.texture == key; })) {
        if (!caller_textures_.contains(key)) scene_textures_.insert(key);
        return;
    }
    if (textures_->remove(key)) ++freed_textures_;
    if (const auto it = scene_textures_.find(key); it != scene_textures_.end()) scene_textures_.erase(it);
}

template <class Visit> void Renderer::visit_texture_bindings(const Visit& visit) const {
    std::vector<std::string> waiting;
    for (const auto& [owner, held] : held_textures_) held(waiting);
    for (const auto& key : waiting) visit(key);
    for (const auto& [id, slot] : runtime_materials_) {
        for (const auto& [property, reference] : slot.material.asset().textures) visit(reference);
        visit_strings(slot.material.graph_material(), visit);
    }
    for (const auto& [id, slot] : graph_asset_materials_) visit_strings(slot.shared->material.graph_material(), visit);
    for (const auto& [id, block] : property_blocks_)
        for (const auto& [name, value] : block.values()) if (const auto* text = std::get_if<std::string>(&value)) visit(*text);
    for (const auto& [key, binding] : post_textures_) visit(key);
    for (const auto& [id, sky] : skyboxes_) for (const auto& [property, key] : sky.textures) visit(key);
    for (const auto& [id, key] : probe_cubemaps_) visit(key);
    for (const auto& [id, key] : light_cookies_) visit(key);
    for (const auto& [id, profile] : light_profiles_) visit(profile.key);
}

std::set<std::string, std::less<>> Renderer::textures_read() const {
    std::set<std::string, std::less<>> read = caller_textures_;
    for (const auto& [key, users] : texture_users_) read.insert(key);
    visit_texture_bindings([&](const std::string& key) { read.insert(key); });
    return read;
}

void Renderer::release_streamed_picture(std::uint64_t id) {
    const auto it = streamed_assets_.find(id);
    if (it == streamed_assets_.end() || !it->second.empty() || sprite_bindings_.contains(id) || sprite_pages_.contains(id)) return;
    streamed_assets_.erase(it);
    if (caller_assets_.contains(id) || scene_assets_.contains(id)) return;
    if (kept_by_pin(id)) { own_asset(id, AssetOwner::Scenes); return; }
    const bool freed = free_streamed_parts(id);
    probe_bound_at_.erase(id);
    auto keys = forget_asset_textures(id);
    std::erase_if(keys, [&](const std::string& key) { return !scene_textures_.contains(key) || texture_users_.contains(key); });
    if (!keys.empty()) visit_texture_bindings([&](const std::string& key) { std::erase(keys, key); });
    for (const std::string& key : keys) {
        if (textures_->remove(key)) ++freed_textures_;
        scene_textures_.erase(key);
    }
    if (freed) {
        ++freed_environment_;
        notify_freed({&id, 1});
    }
}

void Renderer::note_missed(std::uint64_t asset_id, MissedAsset kind) {
    if (asset_id == 0 || core::is_script_local_id(asset_id) || !asset_binder_ || (!missed_assets_.empty() && missed_assets_.back().first == asset_id)) return;
    if (missed_assets_.size() >= 4096 || unbindable_.contains(asset_id)) return;
    missed_assets_.emplace_back(asset_id, kind);
}

void Renderer::rebind_missed() {
    if (missed_assets_.empty()) return;
    JAGE_PROFILE_ZONE("renderer.rebind", "renderer");
    std::vector<std::pair<std::uint64_t, MissedAsset>> missed = std::move(missed_assets_);
    missed_assets_.clear();
    std::sort(missed.begin(), missed.end());
    missed.erase(std::unique(missed.begin(), missed.end()), missed.end());
    const assets::KeepModels keep;
    for (const auto& [id, kind] : missed) {
        const bool bound = kind == MissedAsset::Mesh ? mesh_binding_.contains(id) : kind == MissedAsset::Sprite ? sprite_bindings_.contains(id) || sprite_pages_.contains(id) : kind == MissedAsset::VolumeProfile ? volumes_.profile(id) != nullptr : kind == MissedAsset::LightCookie ? light_cookies_.contains(id) : kind == MissedAsset::LightProfile ? light_profiles_.contains(id) : material_binding_.contains(id) || decal_material_binding_.contains(id);
        if (bound || unbindable_.contains(id)) continue;
        if (asset_binder_ && asset_binder_(id, kind)) {
            ++rebound_;
            if (rebind_warnings_ && rebind_warned_.insert(id).second) {
                char hex[17];
                std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
                core::emit(core::Severity::Warning, "renderer", std::string(kind == MissedAsset::Mesh ? "mesh" : kind == MissedAsset::Sprite ? "sprite" : kind == MissedAsset::VolumeProfile ? "volume profile" : kind == MissedAsset::LightCookie ? "light cookie" : kind == MissedAsset::LightProfile ? "light profile" : "material") + " asset " + hex +
                    " was bound on a frame of play: an entity drew it before anything bound it off the frame (an asset id written into a component"
                    " that nothing bound, an asset a release freed while an entity drew it, or one whose off-frame read failed)");
            }
        } else {
            unbindable_.insert(id);
            // its read off the frame failed as well
            if (const auto a = await_.find(id); a != await_.end() && a->second.state == Await::Failed) {
                char hex[17];
                std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
                core::emit(core::Severity::Error, "renderer", std::string(kind == MissedAsset::Mesh ? "mesh" : kind == MissedAsset::Sprite ? "sprite" : kind == MissedAsset::VolumeProfile ? "volume profile" : kind == MissedAsset::LightCookie ? "light cookie" : kind == MissedAsset::LightProfile ? "light profile" : "material") + " asset " + hex + " did not bind: its read off the frame failed and binding it at the frame start failed too");
            }
        }
    }
}

}  // namespace jage::renderer
