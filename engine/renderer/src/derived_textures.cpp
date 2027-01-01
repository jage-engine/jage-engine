// source: own, manual 15 "Loaded textures"
#include "jage/renderer/derived_textures.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/schema/schema.hpp"

#include "material_slots.hpp"

namespace jage::renderer {
namespace {

std::atomic<std::uint64_t> g_plan_calls{0};

// The read of a built client's table the plans were made under: 0 for a writable project.
std::uint64_t table_generation_of(assets::Database& db) {
    if (!db.derivations().read_only()) return 0;
    const auto manifest = db.manifest_snapshot();
    return assets::project_texture_table(db.root(), *manifest).generation;
}

struct DerivedPlanCache {
    std::uint64_t db_revision = ~std::uint64_t{0};
    std::string db_root;
    std::string profile;
    std::uint64_t table_generation = 0;
    std::unordered_map<std::string, std::vector<DerivedTexturePlan>> by_material;
    std::unordered_map<std::string, std::optional<DerivedTexturePlan>> by_texture;
    std::set<std::string> pack_errors_emitted;
    std::mutex unwritten_mutex;
    std::unordered_map<std::string, assets::TextureBlob> unwritten_blobs;

    void sync(const assets::Database& db, std::string_view prof, std::uint64_t generation) {
        if (db_revision != db.revision() || db_root != db.root() || profile != prof || table_generation != generation) {
            db_revision = db.revision();
            db_root = std::string(db.root());
            profile = std::string(prof);
            table_generation = generation;
            by_material.clear();
            by_texture.clear();
            pack_errors_emitted.clear();
        }
    }
};

std::shared_ptr<DerivedPlanCache> plan_cache_of(TextureStore& store) {
    auto& slot = store.derived_plan_cache();
    if (!slot) slot = std::make_shared<DerivedPlanCache>();
    return std::static_pointer_cast<DerivedPlanCache>(slot);
}

std::string texture_plan_tag(const std::string& reference, assets::TextureRole role, bool srgb, bool rgb_normal) {
    std::string tag = reference;
    tag.push_back('|');
    tag += std::to_string(static_cast<int>(role));
    tag.push_back(srgb ? 's' : 'l');
    tag.push_back(rgb_normal ? '3' : '2');
    return tag;
}

std::uint32_t current_texture_importer_version(std::string_view path) noexcept {
    const assets::Importer* imp = assets::importer_for(path);
    if (imp != nullptr && (imp->name == "texture" || assets::is_texture_set_path(path))) return imp->version;
    return assets::kTextureImporterVersion;
}

core::Sha256 source_input_key(const core::Sha256& content_hash, const core::json::Value& settings, std::string_view profile, std::uint32_t importer_version, std::string_view depth) {
    core::Sha256Stream s;
    s.update("jage-texture-source 3\n");
    s.update(profile);
    s.update("\n");
    s.update(std::to_string(importer_version));
    s.update("\n");
    s.update(depth);
    s.update("\n");
    s.update(content_hash.hex());
    s.update(core::json::write(settings));
    return s.finish();
}

void metadata_head(const assets::AssetRecord& rec, assets::Image& head, std::string& format_name, bool& opaque_known, bool& is_opaque) {
    if (const core::json::Value* w = rec.metadata.find("width")) head.width = static_cast<std::uint32_t>(w->as_int());
    if (const core::json::Value* h = rec.metadata.find("height")) head.height = static_cast<std::uint32_t>(h->as_int());
    if (const core::json::Value* f = rec.metadata.find("format"); f != nullptr && f->type() == core::json::Type::String) format_name = f->as_string();
    head.format = format_name == "rgba16" ? assets::PixelFormat::RGBA16 : format_name == "rgba32f" ? assets::PixelFormat::RGBA32F : assets::PixelFormat::RGBA8;
    if (const core::json::Value* ch = rec.metadata.find("channels"); ch != nullptr && ch->type() == core::json::Type::Int && ch->as_int() >= 1 && ch->as_int() <= 4)
        head.channels = static_cast<std::uint8_t>(ch->as_int());
    if (const core::json::Value* op = rec.metadata.find("opaque"); op != nullptr && op->type() == core::json::Type::Bool) {
        opaque_known = true;
        is_opaque = op->as_bool();
    }
}

std::string resolve_reference(assets::Database& db, const std::string& reference) {
    if (reference.empty()) return {};
    if (reference.rfind("guid:", 0) == 0) {
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* m = manifest->find_legacy(reference.substr(5));
        return m != nullptr ? m->path : std::string();
    }
    if (reference.size() == 16) {
        if (const assets::AssetId parsed = assets::AssetId::parse(reference); parsed.valid()) {
            const auto manifest = db.manifest_snapshot();
            const assets::AssetId resolved = manifest->resolve(parsed);
            if (const assets::ManifestEntry* m = manifest->find(resolved)) return m->path;
            if (const auto part = manifest->find_part(resolved); part.first != nullptr) return part.first->path;
            return {};
        }
    }
    return db.canonical_path(reference);
}

bool is_render_texture_document(assets::Database& db, const std::string& path) {
    if (!path.ends_with(".json")) return false;
    std::string text, rerr;
    core::json::Value v;
    core::json::ParseError perr;
    std::uint32_t w = 0, h = 0;
    return platform::read_text(db.checked_file(path), text) && core::json::parse(text, v, perr) && parse_render_texture_asset(v, w, h, rerr);
}

std::string resolved_plan_tag(assets::Database& db, const std::string& reference, assets::TextureRole role, bool srgb, bool rgb_normal) {
    if (reference.find('#') != std::string::npos) return texture_plan_tag(reference, role, srgb, rgb_normal);
    const std::string resolved = resolve_reference(db, reference);
    return texture_plan_tag(resolved.empty() ? reference : resolved, role, srgb, rgb_normal);
}

enum class TexturePlanOutcome : std::uint8_t { Planned, Skipped, Unresolved };
TexturePlanOutcome plan_derived_texture_status(assets::Database& db, const std::string& reference, assets::TextureRole role, bool srgb, DerivedTexturePlan& out, bool rgb_normal, std::string_view profile);

// The format a role's row takes in the colour space the bind asks for; formats without an sRGB form read linear.
rhi::Format in_colour_space(rhi::Format f, bool srgb) noexcept {
    if (srgb) return f;
    switch (f) {
        case rhi::Format::BC1Srgb: case rhi::Format::BC3Srgb: case rhi::Format::BC7Srgb: return rhi::Format::BC7Unorm;
        case rhi::Format::ASTC4x4Srgb: return rhi::Format::ASTC4x4Unorm;
        case rhi::Format::ASTC5x5Srgb: return rhi::Format::ASTC5x5Unorm;
        case rhi::Format::ASTC6x6Srgb: return rhi::Format::ASTC6x6Unorm;
        case rhi::Format::ASTC8x8Srgb: return rhi::Format::ASTC8x8Unorm;
        case rhi::Format::Etc2Rgb8Srgb: return rhi::Format::Etc2Rgb8Unorm;
        case rhi::Format::Etc2Rgba8Srgb: return rhi::Format::Etc2Rgba8Unorm;
        case rhi::Format::RGBA8Srgb: return rhi::Format::RGBA8Unorm;
        default: return f;
    }
}
bool has_srgb_form(rhi::Format f) noexcept {
    return rhi::format_is_srgb(f);
}

bool is_image_path(std::string_view path) noexcept {
    if (assets::is_texture_set_path(path)) return true;
    std::string ext(platform::extension(path));
    for (char& c : ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    for (const char* e : {".png", ".jpg", ".jpeg", ".tga", ".hdr", ".exr", ".tif", ".tiff", ".bmp"}) if (ext == e) return true;
    return false;
}

std::size_t bytes_per_pixel(std::string_view format) noexcept { return format == "rgba16" ? 8 : format == "rgba32f" ? 16 : 4; }

bool read_plan_image(const DerivedTexturePlan& plan, assets::Image& img, std::string& error) {
    if (plan.is_model_texture) {
        if (!plan.model) { error = "missing model intermediate for " + plan.reference; return false; }
        return assets::decode_model_texture_pixels(plan.assets_dir, plan.asset_path, *plan.model, plan.model_role, plan.model_image, img, error, plan.model_file);
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(plan.image_path, bytes)) { error = "cannot read " + plan.image_path; return false; }
    if (plan.from_source) return assets::decode_texture_pixels(plan.image_path, bytes, plan.pixels, img, error);
    assets::TextureRole stored{};
    if (!assets::deserialize_image(bytes, img, stored)) { error = "the intermediate " + plan.image_path + " does not read"; return false; }
    return true;
}

// The import settings of a reference as the bind's loaders read them (the importer's defaults without any).
bool import_of(assets::Database& db, const std::string& reference, MaterialTextureImport& imp) {
    const std::string path = resolve_reference(db, reference);
    const auto manifest = db.manifest_snapshot();
    if (const assets::ManifestEntry* me = manifest->find_path(path)) return texture_import_from_settings(assets::texture_effective_settings(&me->settings), imp);
    return false;
}

void collect_material_plans(assets::Database& db, std::string_view material_path, std::string_view profile, std::set<std::string, std::less<>>& seen_textures, std::vector<DerivedTexturePlan>& plans, TextureStore* store = nullptr, MaterialTexturePlanDiagnostics* diagnostics = nullptr) {
    if (!profile_has_block_format(profile)) return;
    std::string text, merr;
    core::json::Value v;
    core::json::ParseError perr;
    if (!platform::read_text(db.checked_file(material_path), text) || !core::json::parse(text, v, perr)) return;
    auto add = [&](const std::string& reference, const MaterialTextureSpec& spec) {
        if (reference.empty()) return;
        const TextureBinding bind = texture_binding(spec);
        const std::string tag = resolved_plan_tag(db, reference, bind.role, spec.srgb, bind.rgb_normal);
        if (!seen_textures.insert(tag).second) return;
        DerivedTexturePlan plan;
        const TexturePlanOutcome outcome = plan_derived_texture_status(db, reference, bind.role, spec.srgb, plan, bind.rgb_normal, profile);
        const bool planned = outcome == TexturePlanOutcome::Planned;
        if (diagnostics != nullptr) {
            if (planned) ++diagnostics->texture_references;
            else if (outcome == TexturePlanOutcome::Unresolved) {
                ++diagnostics->texture_references;
                diagnostics->unresolved.push_back(reference);
            }
        }
        if (store != nullptr) {
            ++store->derived_stats().plan_calls;
            const auto cache = plan_cache_of(*store);
            cache->sync(db, profile, table_generation_of(db));
            if (planned) cache->by_texture[tag] = plan;
            else cache->by_texture[tag] = std::nullopt;
        }
        if (planned) plans.push_back(std::move(plan));
    };
    if (is_graph_material(v)) {
        for (const GraphTextureBinding& b : graph_material_textures(v, db.assets_dir())) {
            if (b.reference.empty()) continue;
            assets::Image builtin;
            if (unity_builtin_texture(b.reference, builtin)) continue;
            MaterialTextureImport imp;
            const bool found = import_of(db, b.reference, imp);
            const std::optional<bool> explicit_srgb = b.srgb_given ? std::optional<bool>(b.srgb) : std::nullopt;
            const MaterialTextureSpec spec = resolve_material_texture_spec(MaterialFamily::Surface, {}, found ? &imp : nullptr, explicit_srgb, true, b.texture_default, b.linear);
            add(b.reference, spec);
        }
        return;
    }
    MaterialAsset asset;
    {
        const schema::ReadScope read("renderer");
        if (!asset.from_json(v, merr)) return;
    }
    const MaterialFamily family = asset.family();
    if (family == MaterialFamily::Skybox) return;
    if (family == MaterialFamily::Terrain) {
        for (const MaterialTextureSlot& slot : kMaterialTextureSlots) {
            if (slot.family != family || slot.count != SlotCount::One) continue;  // the layers' maps are arrays
            const std::string_view property = slot.name;
            const auto hit = asset.textures.find(std::string(property));
            if (hit == asset.textures.end() || hit->second.empty() || hit->second.ends_with(".texture")) continue;
            assets::Image builtin;
            if (unity_builtin_texture(hit->second, builtin)) continue;
            MaterialTextureImport imp;
            const bool found = import_of(db, hit->second, imp);
            add(hit->second, resolve_material_texture_spec(family, property, found ? &imp : nullptr));
        }
        return;
    }
    for (const auto& [property, reference] : asset.textures) {
        if (reference.empty() || reference.ends_with(".texture")) continue;
        if (family == MaterialFamily::Decal && find_texture_slot(family, property) == nullptr) continue;
        assets::Image builtin;
        if (unity_builtin_texture(reference, builtin)) continue;
        MaterialTextureImport imp;
        const bool found = import_of(db, reference, imp);
        const MaterialTextureSpec spec = resolve_material_texture_spec(family, property, found ? &imp : nullptr);
        add(reference, spec);
    }
}

void collect_model_material_plans(assets::Database& db, const assets::AssetRecord& model_rec, std::string_view profile, std::string_view material_name, std::set<std::string, std::less<>>& seen_textures, std::vector<DerivedTexturePlan>& plans, TextureStore* store = nullptr) {
    if (!profile_has_block_format(profile) || !model_rec.imported || model_rec.kind != assets::Kind::Model) return;
    std::string err;
    const std::shared_ptr<const assets::Model> model = assets::read_model_cached(model_rec, err);
    if (!model) return;
    for (const assets::MaterialData& md : model->materials) {
        if (!material_name.empty() && md.name != material_name) continue;
        const MaterialAsset asset = MaterialAsset::from_model_material(md, model_rec.path);
        const MaterialFamily family = asset.family();
        for (const auto& [property, reference] : asset.textures) {
            if (reference.empty()) continue;
            const MaterialTextureSpec spec = resolve_material_texture_spec(family, property, nullptr);
            const TextureBinding bind = texture_binding(spec);
            const std::string tag = texture_plan_tag(reference, bind.role, spec.srgb, bind.rgb_normal);
            if (!seen_textures.insert(tag).second) continue;
            DerivedTexturePlan plan;
            const bool planned = plan_derived_texture(db, reference, bind.role, spec.srgb, plan, bind.rgb_normal, profile);
            if (store != nullptr) {
                ++store->derived_stats().plan_calls;
                const auto cache = plan_cache_of(*store);
                cache->sync(db, profile, table_generation_of(db));
                if (planned) cache->by_texture[tag] = plan;
                else cache->by_texture[tag] = std::nullopt;
            }
            if (planned) plans.push_back(std::move(plan));
        }
        if (!material_name.empty()) break;
    }
}

bool valid_derived_2d_blob(const assets::TextureBlob& blob) noexcept {
    if (blob.mips.empty() || blob.faces != 1 || blob.width == 0 || blob.height == 0) return false;
    for (std::uint32_t m = 0; m < static_cast<std::uint32_t>(blob.mips.size()); ++m) {
        if (blob.mips[m].width != std::max(1u, blob.width >> m) || blob.mips[m].height != std::max(1u, blob.height >> m)) return false;
    }
    return true;
}

}  // namespace

MaterialTextureSpec resolve_material_texture_spec(
    MaterialFamily family,
    std::string_view property,
    const MaterialTextureImport* imp,
    std::optional<bool> explicit_srgb,
    bool is_graph,
    shadergraph::TextureDefault graph_default,
    bool graph_linear) noexcept {
    MaterialTextureSpec s;
    if (is_graph) {
        const bool default_srgb = graph_default != shadergraph::TextureDefault::NormalMap && graph_default != shadergraph::TextureDefault::LinearGrey && !graph_linear;
        s.srgb = !explicit_srgb.has_value() && imp != nullptr && imp->srgb >= 0 ? imp->srgb == 1 : explicit_srgb.value_or(default_srgb);
        const bool is_normal = (imp != nullptr && imp->normal_map) || graph_default == shadergraph::TextureDefault::NormalMap;
        const bool is_height = imp != nullptr && imp->role == assets::TextureRole::Height;
        s.role = is_normal ? assets::TextureRole::Normal : is_height ? assets::TextureRole::Height : imp != nullptr ? imp->role : assets::TextureRole::Color;
        s.rgb_normal = true;
        s.narrow_height = false;
        s.min_channels = 4;
        return s;
    }
    if (family == MaterialFamily::Decal) {
        const MaterialTextureSlot* slot = find_texture_slot(family, property);
        const bool is_normal = (imp != nullptr && imp->normal_map) || (slot != nullptr && slot->role == assets::TextureRole::Normal);
        s.srgb = slot != nullptr && slot->srgb;
        s.role = is_normal ? assets::TextureRole::Normal : imp != nullptr ? imp->role : assets::TextureRole::Color;
        s.rgb_normal = true;
        s.narrow_height = false;
        s.min_channels = 4;
        return s;
    }
    s.srgb = imp != nullptr && imp->srgb >= 0 ? imp->srgb == 1 : material_texture_is_color(property);
    const MaterialTextureSlot* slot = find_texture_slot(property);
    if (slot != nullptr && slot->count != SlotCount::One) slot = nullptr;  // a terrain's arrays have their own plan
    const assets::TextureRole role = slot != nullptr ? slot->role : assets::TextureRole::Color;
    const bool is_normal = (imp != nullptr && imp->normal_map) || role == assets::TextureRole::Normal;
    s.narrow_height = role == assets::TextureRole::Height;
    const bool is_height = s.narrow_height || (imp != nullptr && imp->role == assets::TextureRole::Height);
    const bool is_mask = role == assets::TextureRole::Mask;
    s.role = is_normal ? assets::TextureRole::Normal : is_height ? assets::TextureRole::Height : is_mask ? assets::TextureRole::Mask : imp != nullptr ? imp->role : assets::TextureRole::Color;
    s.rgb_normal = false;
    s.min_channels = slot != nullptr && slot->one_channel ? 1 : is_normal ? 2 : 4;
    return s;
}

TextureBinding texture_binding(assets::TextureRole import_role, bool rgb_normal, bool narrow_height) noexcept {
    TextureBinding b;
    b.role = import_role == assets::TextureRole::Normal ? assets::TextureRole::Normal
        : (narrow_height || import_role == assets::TextureRole::Height) ? assets::TextureRole::Height
        : assets::TextureRole::Color;
    b.rgb_normal = b.role != assets::TextureRole::Color && rgb_normal;
    return b;
}

TextureBinding texture_binding(const MaterialTextureSpec& spec) noexcept { return texture_binding(spec.role, spec.rgb_normal, spec.narrow_height); }

// A reader that takes x, y and z of a normal map (shader graphs, decals, a load by path) gets a form that stores all three.
static void keep_normal_z(assets::TextureTarget& t) noexcept {
    if (t.format == rhi::Format::BC5Unorm) t.format = rhi::Format::BC7Unorm;
    else if (t.format == rhi::Format::EacRg11Unorm) t.format = rhi::Format::Etc2Rgb8Unorm;
    else if (rhi::format_is_astc(t.format)) t.rgb_normal = true;
}

bool profile_has_block_format(std::string_view profile) noexcept {
    return profile == "desktop" || profile == "low" || profile == "mobile-astc" || profile == "mobile-etc2";
}

std::string_view bind_texture_profile(std::string_view profile, std::string_view family) noexcept {
    if (profile == "mobile-etc2") return profile;
    if (family == "mobile" || profile == "mobile" || profile == "mobile-astc") return "mobile-astc";
    if (profile == "low") return "low";
    return kBindTextureProfile;
}

TexturePackChoice choose_texture_pack(const assets::TexturePacks& packs, const rhi::Device& device) {
    for (const std::string& f : packs.formats)
        if (device.supports_format(assets::texture_format_probe(f), rhi::TextureUsage::Sampled)) return {f, assets::texture_format_table_path(packs, f), false};
    const std::string first = packs.formats.empty() ? std::string("astc") : packs.formats.front();
    return {first, assets::texture_format_table_path(packs, first), true};
}

std::uint64_t derived_texture_plan_calls() noexcept {
    return g_plan_calls.load(std::memory_order_acquire);
}

namespace {
TexturePlanOutcome plan_derived_texture_status(assets::Database& db, const std::string& reference, assets::TextureRole role, bool srgb, DerivedTexturePlan& out, bool rgb_normal, std::string_view profile) {
    g_plan_calls.fetch_add(1, std::memory_order_relaxed);
    if (!profile_has_block_format(profile)) return TexturePlanOutcome::Skipped;
    out = DerivedTexturePlan{};
    if (reference.find('#') != std::string::npos) {
        std::string model_path, model_image, err;
        assets::ModelTextureRole mrole = assets::ModelTextureRole::Color;
        if (!assets::parse_model_texture_reference(reference, model_path, mrole, model_image)) return TexturePlanOutcome::Skipped;
        const std::shared_ptr<const assets::AssetRecord> rec = db.find_path(model_path);
        if (rec == nullptr || !rec->imported || rec->kind != assets::Kind::Model) return TexturePlanOutcome::Skipped;
        const std::shared_ptr<const assets::Model> model = assets::read_model_cached(*rec, err);
        if (!model) return TexturePlanOutcome::Skipped;
        const std::string file = assets::model_texture_file(db, reference);
        const std::string resolved = file.empty() ? std::string{} : db.checked_file(file);
        if (resolved.empty() && !model_image.starts_with("embedded:")) return TexturePlanOutcome::Skipped;
        assets::ModelTextureSource info;
        if (!assets::model_texture_source_info(db.assets_dir(), model_path, *model, mrole, model_image, info, err, resolved)) return TexturePlanOutcome::Skipped;
        if (info.width < 4 || info.height < 4) return TexturePlanOutcome::Skipped;
        assets::TextureFormatSettings format;
        assets::MipSettings mips;
        mips.edge_u = assets::TextureWrap::Repeat;
        mips.edge_v = assets::TextureWrap::Repeat;
        // the image file's own import settings when it is a texture asset of the project (Max Size, mips, compression)
        if (!file.empty()) {
            const auto manifest = db.manifest_snapshot();
            if (const assets::ManifestEntry* me = manifest->find_path(file)) {
                assets::TextureFormatSettings f = format;
                assets::MipSettings m = mips;
                std::string perr;
                if (assets::parse_format_settings(me->settings, f, perr) && assets::parse_mip_settings(me->settings, m, perr)) { format = f; mips = m; }
            }
        }
        out.reference = reference;
        out.asset_path = model_path;
        out.is_model_texture = true;
        out.model_role = mrole;
        out.model_file = resolved;
        out.model_image = model_image;
        out.assets_dir = db.assets_dir();
        out.model = model;
        out.role = role;
        const assets::TextureRole row = role == assets::TextureRole::Height ? assets::TextureRole::Color : role;
        // a row that takes its form by opacity reads the model's image (the derivation decodes it as well)
        bool opaque = false;
        if (assets::texture_target_reads_opacity(profile, row, format.for_profile(profile).compression)) {
            assets::Image px;
            std::string derr;
            opaque = assets::decode_model_texture_pixels(db.assets_dir(), model_path, *model, mrole, model_image, px, derr, resolved) && assets::image_is_opaque(px);
        }
        out.target = assets::texture_target_for_metadata(info.format, opaque, row, profile, format, mips, info.channels);
        if (row == assets::TextureRole::Normal && rgb_normal) keep_normal_z(out.target);
        out.target.format = in_colour_space(out.target.format, srgb);
        out.target.format = assets::texture_precision_format(info.format, role, srgb, format.for_profile(profile).compression, out.target.format, info.channels, rgb_normal);
        out.srgb = srgb && has_srgb_form(out.target.format);
        out.rgb_normal = (role == assets::TextureRole::Normal || role == assets::TextureRole::Height) && rgb_normal;
        core::Sha256Stream keyed;
        keyed.update(std::span<const std::uint8_t>(info.input_hash.bytes));
        keyed.update(profile);
        keyed.update(assets::role_name(role));
        out.input = db.derivations().relaxed_key(keyed.finish());
        out.key = assets::texture_derivation_key(out.input, out.target, assets::kTextureEncoderVersion, row);
        out.width = info.width;
        out.height = info.height;
        const std::uint64_t texels = static_cast<std::uint64_t>(info.width) * info.height;
        const std::size_t bpp = info.format == assets::PixelFormat::RGBA16 ? 8 : 4;
        out.work_bytes = texels * (2 * bpp + 32);
        return TexturePlanOutcome::Planned;
    }
    const std::string path = resolve_reference(db, reference);
    if (path.empty()) return TexturePlanOutcome::Unresolved;
    if (path.ends_with(".texture")) return TexturePlanOutcome::Skipped;
    // an image the index has not imported yet derives from its source, as the loaders read one
    const std::shared_ptr<const assets::AssetRecord> rec = db.find_path(path);
    if (rec != nullptr && rec->imported && rec->kind != assets::Kind::Texture)
        return is_render_texture_document(db, path) ? TexturePlanOutcome::Skipped : TexturePlanOutcome::Unresolved;
    if (rec == nullptr && !is_image_path(path))
        return is_render_texture_document(db, path) ? TexturePlanOutcome::Skipped : TexturePlanOutcome::Unresolved;
    const auto manifest = db.manifest_snapshot();
    const assets::ManifestEntry* me = manifest->find_path(path);
    const core::json::Value settings = assets::texture_effective_settings(me != nullptr ? &me->settings : nullptr);
    if (const core::json::Value* c = settings.find("cube_mapping"); c != nullptr && !(c->type() == core::json::Type::String && c->as_string() == "none")) return TexturePlanOutcome::Skipped;
    MaterialTextureImport imp;
    assets::TextureFormatSettings format;
    std::string error;
    if (!texture_import_from_settings(settings, imp) || !assets::parse_format_settings(settings, format, error) || !assets::parse_pixel_settings(path, settings, out.pixels, error)) return TexturePlanOutcome::Skipped;
    const bool composed = assets::pixels_composed(path, out.pixels);
    assets::MipSettings mips = imp.mips;
    mips.edge_u = imp.sampler.wrap_u; mips.edge_v = imp.sampler.wrap_v;
    out.reference = reference;
    out.asset_path = path;
    out.role = role;
    const std::uint32_t imp_ver = current_texture_importer_version(path);
    // the import's intermediate while its source, settings and importer version match, the indexed hash in a read-only pack, else the source itself
    const std::string source = db.checked_file(path);
    const bool has_hash = rec != nullptr && rec->imported && !(rec->content_hash == core::Sha256{});
    // an unsure stamp is read and hashed by the database, and a source that differs keeps the bytes it read
    std::vector<std::uint8_t> source_bytes;
    core::Sha256 source_hash;
    bool source_read = false;
    const bool current = has_hash && rec->importer_version == imp_ver && !rec->intermediate_files.empty() && db.source_current(*rec, &source_bytes, &source_hash, &source_read) == assets::SourceMatch::Same &&
        (!rec->import_settings_known || rec->import_settings == core::json::write(me != nullptr ? me->settings : core::json::Value())) && platform::exists(platform::join(rec->intermediate_dir, rec->intermediate_files.front()));
    assets::Image head;
    std::string format_name = "rgba8";
    const bool needs_opacity = assets::texture_target_reads_opacity(profile, role == assets::TextureRole::Height ? assets::TextureRole::Color : role, format.for_profile(profile).compression);
    bool opaque_known = false;
    bool is_opaque = true;
    core::Sha256 content;
    std::uint32_t keyed_version = imp_ver;
    if (current) {
        content = assets::pixels_hash(*rec);
        out.from_source = false;
        out.image_path = platform::join(rec->intermediate_dir, rec->intermediate_files.front());
        metadata_head(*rec, head, format_name, opaque_known, is_opaque);
    } else if (db.derivations().read_only() && has_hash) {
        keyed_version = rec->importer_version != 0 ? rec->importer_version : imp_ver;
        content = assets::pixels_hash(*rec);
        out.from_source = true;
        out.image_path = source;
        metadata_head(*rec, head, format_name, opaque_known, is_opaque);
    } else {
        std::vector<std::uint8_t> bytes;
        if (source_read) {
            bytes = std::move(source_bytes);
            content = source_hash;
        } else {
            if (!platform::read_file(source, bytes)) return TexturePlanOutcome::Unresolved;
            content = core::sha256(bytes);
        }
        out.from_source = true;
        out.image_path = source;
        assets::ImageHeader header;
        if (!composed && assets::read_image_header(bytes, header)) {
            head.width = header.width;
            head.height = header.height;
            head.format = header.format;
            head.channels = header.channels;
            const bool jpeg = assets::image_format(bytes) == assets::ImageFormat::Jpeg;
            opaque_known = (head.format == assets::PixelFormat::RGBA8 && out.pixels.alpha == assets::AlphaSource::None) ||
                ((head.channels < 4 || jpeg) && out.pixels.alpha != assets::AlphaSource::GrayScale);
        } else {
            if (assets::decode_texture_pixels(source, bytes, out.pixels, head, error)) {
                if (composed) content = assets::pixels_hash(head);
                if (needs_opacity) is_opaque = assets::image_is_opaque(head);
            } else {
                // Keep the source in the build so derivation reports the unreadable file.
                head = assets::Image{};
                head.width = head.height = 4096;
                is_opaque = false;
            }
            opaque_known = true;
        }
        format_name = head.format == assets::PixelFormat::RGBA16 ? "rgba16" : head.format == assets::PixelFormat::RGBA32F ? "rgba32f" : "rgba8";
    }
    // below one 4x4 block a block-compressed derivation cannot upload natively and would decode back to RGBA8
    if (head.width > 0 && head.height > 0 && (head.width < 4 || head.height < 4)) return TexturePlanOutcome::Skipped;
    // Low compression and the ETC2 rows pick their form by opacity from indexed metadata; only an unindexed writable source decodes here
    if (needs_opacity && !opaque_known) {
        if (db.derivations().read_only()) {
            is_opaque = false;
        } else {
            assets::Image pixels;
            if (read_plan_image(out, pixels, error)) {
                head = std::move(pixels);
                format_name = head.format == assets::PixelFormat::RGBA16 ? "rgba16" : head.format == assets::PixelFormat::RGBA32F ? "rgba32f" : "rgba8";
                is_opaque = assets::image_is_opaque(head);
            } else is_opaque = false;
        }
    }
    // a float image where display sRGB colour is expected is refused on the material decode path
    if (head.format == assets::PixelFormat::RGBA32F && srgb) return TexturePlanOutcome::Skipped;
    out.input = source_input_key(content, settings, profile, keyed_version, format_name);
    // a height map takes the linear colour row for 8-bit; 16-bit picks the narrowest UNORM by channel count
    const assets::TextureRole row = role == assets::TextureRole::Height ? assets::TextureRole::Color : role;
    out.target = assets::texture_target_for_metadata(head.format, is_opaque, row, profile, format, mips, head.channels);
    if (row == assets::TextureRole::Normal && rgb_normal) keep_normal_z(out.target);
    out.target.format = in_colour_space(out.target.format, srgb);
    out.target.format = assets::texture_precision_format(head.format, role, srgb, format.for_profile(profile).compression, out.target.format, head.channels, rgb_normal);
    if (rgb_normal && out.target.format == rhi::Format::R16Unorm) out.target.format = rhi::Format::RGBA16Unorm;
    out.srgb = srgb && has_srgb_form(out.target.format);
    out.rgb_normal = (role == assets::TextureRole::Normal || role == assets::TextureRole::Height) && rgb_normal;
    // the role filters the levels (normals renormalised): it joins the image's key, so two roles never share a derivation
    core::Sha256Stream keyed;
    keyed.update(std::span<const std::uint8_t>(out.input.bytes));
    keyed.update(assets::role_name(role));
    out.input = db.derivations().relaxed_key(keyed.finish());
    out.key = assets::texture_derivation_key(out.input, out.target, assets::kTextureEncoderVersion, row);
    out.width = head.width;
    out.height = head.height;
    const std::uint64_t texels = static_cast<std::uint64_t>(head.width) * head.height;
    out.work_bytes = texels * (2 * bytes_per_pixel(format_name) + 32);
    return TexturePlanOutcome::Planned;
}
}  // namespace

bool plan_derived_texture(assets::Database& db, const std::string& reference, assets::TextureRole role, bool srgb, DerivedTexturePlan& out, bool rgb_normal, std::string_view profile) {
    return plan_derived_texture_status(db, reference, role, srgb, out, rgb_normal, profile) == TexturePlanOutcome::Planned;
}

std::optional<core::Sha256> DerivedTexturePlan::packed_key(const assets::TextureTableEntry& entry) const {
    const auto listed = [&](const core::Sha256& k) { return std::find(entry.keys.begin(), entry.keys.end(), k) != entry.keys.end(); };
    if (listed(key)) return key;
    if (target.format == rhi::Format::BC6HFloat) {
        const auto clipped = assets::texture_derivation_key(input, target, 6, role, 0);
        if (listed(clipped)) return clipped;
    }
    return std::nullopt;
}

bool derive_planned_texture(assets::DerivationCache& cache, const DerivedTexturePlan& plan, assets::TextureBlob& out, std::string& error) {
    JAGE_PROFILE_ZONE("derive-texture", "renderer");
    assets::Image img;
    if (!read_plan_image(plan, img, error)) return false;
    img.srgb = plan.srgb;
    const assets::TextureRole filtered = plan.role == assets::TextureRole::Height ? assets::TextureRole::Color : plan.role;
    return assets::derive_texture(cache, img, filtered, plan.input, plan.target, out, error);
}

void clear_unwritten_derived_blobs(TextureStore& store) noexcept {
    if (!store.derived_plan_cache()) return;
    const auto cache = std::static_pointer_cast<DerivedPlanCache>(store.derived_plan_cache());
    std::lock_guard lk(cache->unwritten_mutex);
    cache->unwritten_blobs.clear();
}

namespace {
// The entry of a built client's table that names `reference`, or why it binds as before (decoded) or not at all.
enum class TableAnswer { Decode, Entry, Fail };
TableAnswer table_entry(assets::Database& db, const std::string& reference, const assets::TextureTableView& view, const assets::TextureTableEntry*& entry, std::string& error) {
    entry = nullptr;
    if (view.state == assets::TextureTableState::Absent) return TableAnswer::Decode;
    const std::string path = resolve_reference(db, reference);
    if (view.state == assets::TextureTableState::Broken) {
        if (path.empty() || platform::exists(db.checked_file(path))) return TableAnswer::Decode;
        error = "texture assets/" + path + ": " + view.error;
        return TableAnswer::Fail;
    }
    const auto it = view.table->textures.find(path);
    if (it == view.table->textures.end()) return TableAnswer::Decode;
    entry = &it->second;
    return TableAnswer::Entry;
}
}  // namespace

std::string built_texture_profile(assets::Database& db) {
    if (!db.derivations().read_only()) return std::string(kBindTextureProfile);
    const auto manifest = db.manifest_snapshot();
    const assets::TextureTableView view = assets::project_texture_table(db.root(), *manifest);
    return view.state == assets::TextureTableState::Ready ? view.table->profile : std::string();
}

TextureStore::DerivedSource project_derived_source(assets::Database& db, TextureStore& store, std::string_view profile) {
    const std::string prof(profile);
    return [&db, &store, prof](const std::string& reference, assets::TextureRole asked, bool srgb, bool asked_rgb, bool from_material, assets::TextureBlob& out, std::string& error) -> TextureStore::DerivedTextureStatus {
        const TextureBinding bind = texture_binding(asked, asked_rgb);
        const assets::TextureRole role = bind.role;
        const bool rgb = bind.rgb_normal;
        const auto cache = plan_cache_of(store);
        TextureStore::DerivedStats& stats = store.derived_stats();
        // a built client binds what its table names with the table's profile; a pack without a table decodes as before
        const bool built = db.derivations().read_only();
        assets::TextureTableView view;
        const assets::TextureTableEntry* entry = nullptr;
        std::string effective = prof;
        if (built) {
            const auto manifest = db.manifest_snapshot();
            view = assets::project_texture_table(db.root(), *manifest);
            if (reference.find('#') != std::string::npos) {
                if (view.state == assets::TextureTableState::Absent) return TextureStore::DerivedTextureStatus::NotPlanned;
                if (view.state == assets::TextureTableState::Broken) {
                    error = "model texture " + reference + ": " + view.error;
                    ++stats.failed;
                    return TextureStore::DerivedTextureStatus::PackMissing;
                }
                std::string mpath, mimage;
                assets::ModelTextureRole mrole = assets::ModelTextureRole::Color;
                if (!assets::parse_model_texture_reference(reference, mpath, mrole, mimage)) return TextureStore::DerivedTextureStatus::NotPlanned;
                const auto mit = view.table->model_textures.find(mpath);
                if (mit == view.table->model_textures.end()) return TextureStore::DerivedTextureStatus::NotPlanned;
                const std::string slot = std::string(assets::model_texture_role_name(mrole)) + ":" + mimage;
                const auto sit = mit->second.find(slot);
                if (sit == mit->second.end()) return TextureStore::DerivedTextureStatus::NotPlanned;
                cache->sync(db, view.table->profile, view.generation);
                const std::int64_t start = platform::monotonic_ns();
                std::vector<std::uint8_t> bytes;
                if (db.derivations().read(sit->second, bytes) && assets::deserialize_texture(bytes, out) && valid_derived_2d_blob(out)) {
                    ++stats.cache_hits;
                    stats.read_ns += platform::monotonic_ns() - start;
                    return TextureStore::DerivedTextureStatus::Bound;
                }
                const std::string key_hex = sit->second.hex();
                error = "built pack missing or corrupt derived model texture " + reference + " (key " + key_hex + ")";
                ++stats.failed;
                if (cache->pack_errors_emitted.insert(key_hex).second) core::emit(core::Severity::Error, "renderer", error);
                return TextureStore::DerivedTextureStatus::PackMissing;
            }
            const TableAnswer answer = table_entry(db, reference, view, entry, error);
            if (answer == TableAnswer::Decode) return TextureStore::DerivedTextureStatus::NotPlanned;
            if (answer == TableAnswer::Fail) { ++stats.failed; return TextureStore::DerivedTextureStatus::PackMissing; }
            effective = view.table->profile;
        }
        cache->sync(db, effective, view.generation);
        const std::string tag = resolved_plan_tag(db, reference, role, srgb, rgb);
        DerivedTexturePlan plan;
        bool planned = false;
        if (const auto it = cache->by_texture.find(tag); it != cache->by_texture.end()) {
            if (it->second.has_value()) { plan = *it->second; planned = true; }
        } else {
            planned = plan_derived_texture(db, reference, role, srgb, plan, rgb, effective);
            ++stats.plan_calls;
            if (planned) cache->by_texture[tag] = plan;
            else cache->by_texture[tag] = std::nullopt;
        }
        core::Sha256 key = plan.key;
        const auto packed = entry != nullptr && planned ? plan.packed_key(*entry) : std::nullopt;
        if (packed) key = *packed;
        else if (entry != nullptr) {
            if (entry->source) {
                // a key the build did not write is its defect: said with the path, never a silent decode of the source
                if (from_material && planned && cache->pack_errors_emitted.insert(tag).second)
                    core::emit(core::Severity::Error, "renderer", "texture assets/" + resolve_reference(db, reference) + ": the build derived it in no form this binding reads (" + std::string(assets::role_name(role)) + (srgb ? ", sRGB" : ", linear") + "), its shipped source is decoded");
                return TextureStore::DerivedTextureStatus::NotPlanned;
            }
            if (from_material || !entry->has_by_path) {
                const std::string path = resolve_reference(db, reference);
                const bool omitted_by_path = !from_material && !entry->has_by_path;
                if (omitted_by_path) {
                    error = "texture assets/" + path + ": load by path refused because the build omitted its by-path derivation (material forms only, no source); set build.textures_by_path in the build profile (\"all\" or a folder) or pass --textures-by-path";
                } else {
                    error = "texture assets/" + path + ": the build derived it in no form this binding reads (" + std::string(assets::role_name(role)) + (srgb ? ", sRGB" : ", linear") + ") and shipped no source";
                }
                ++stats.failed;
                if (cache->pack_errors_emitted.insert(tag).second) core::emit(core::Severity::Error, "renderer", error);
                return omitted_by_path ? TextureStore::DerivedTextureStatus::ByPathRefused : TextureStore::DerivedTextureStatus::PackMissing;
            }
            key = entry->by_path;
            planned = true;
        }
        if (!planned) return TextureStore::DerivedTextureStatus::NotPlanned;
        {
            std::lock_guard lk(cache->unwritten_mutex);
            if (const auto it = cache->unwritten_blobs.find(key.hex()); it != cache->unwritten_blobs.end()) {
                out = std::move(it->second);
                cache->unwritten_blobs.erase(it);
                return TextureStore::DerivedTextureStatus::Bound;
            }
        }
        const std::int64_t start = platform::monotonic_ns();
        std::vector<std::uint8_t> bytes;
        if (db.derivations().read(key, bytes) && assets::deserialize_texture(bytes, out) && valid_derived_2d_blob(out)) {
            ++stats.cache_hits;
            stats.read_ns += platform::monotonic_ns() - start;
            return TextureStore::DerivedTextureStatus::Bound;
        }
        if (built) {
            const std::string key_hex = key.hex();
            error = "built pack missing or corrupt derived texture for " + resolve_reference(db, reference) + " (key " + key_hex + ")";
            ++stats.failed;
            if (cache->pack_errors_emitted.insert(key_hex).second) core::emit(core::Severity::Error, "renderer", error);
            return TextureStore::DerivedTextureStatus::PackMissing;
        }
        std::string derr;
        if (!derive_planned_texture(db.derivations(), plan, out, derr)) {
            ++stats.failed;
            error = "texture " + reference + ": " + derr;
            core::emit(core::Severity::Warning, "renderer", error);
            return TextureStore::DerivedTextureStatus::Failed;
        }
        ++stats.derived;
        stats.derive_ns += platform::monotonic_ns() - start;
        return TextureStore::DerivedTextureStatus::Bound;
    };
}

std::vector<DerivedTexturePlan> material_asset_texture_plans(assets::Database& db, std::string_view material_path, std::string_view profile, MaterialTexturePlanDiagnostics* diagnostics) {
    std::vector<DerivedTexturePlan> plans;
    std::set<std::string, std::less<>> seen_textures;
    collect_material_plans(db, material_path, profile, seen_textures, plans, nullptr, diagnostics);
    return plans;
}

std::vector<DerivedTexturePlan> model_material_texture_plans(assets::Database& db, const assets::AssetRecord& model_rec, std::string_view profile, std::string_view material_name) {
    std::vector<DerivedTexturePlan> plans;
    std::set<std::string, std::less<>> seen_textures;
    collect_model_material_plans(db, model_rec, profile, material_name, seen_textures, plans);
    return plans;
}

std::vector<DerivedTexturePlan> document_texture_plans(assets::Database& db, const scene::Document& doc, std::string_view profile, TextureStore* store, const std::function<bool(std::string_view)>& material_bound) {
    JAGE_PROFILE_ZONE("texture-plans", "renderer");
    std::vector<DerivedTexturePlan> plans;
    if (!profile_has_block_format(profile)) return plans;
    const std::shared_ptr<DerivedPlanCache> cache = store != nullptr ? plan_cache_of(*store) : nullptr;
    if (cache != nullptr) cache->sync(db, profile, table_generation_of(db));
    std::set<std::string, std::less<>> seen_materials, seen_textures;
    auto material = [&](const std::string& key) {
        if (key.empty() || !seen_materials.insert(key).second) return;
        if (material_bound && material_bound(key)) return;
        if (cache != nullptr) {
            if (const auto it = cache->by_material.find(key); it != cache->by_material.end()) {
                for (const DerivedTexturePlan& p : it->second) {
                    if (store != nullptr) { std::string sk; if (find_material_texture(*store, p.reference, texture_format_channels(p.target.format), sk) != 0) continue; }
                    const std::string tag = resolved_plan_tag(db, p.reference, p.role, p.srgb, p.rgb_normal);
                    if (seen_textures.insert(tag).second) plans.push_back(p);
                }
                return;
            }
        }
        const assets::AssetId raw_id = assets::AssetId::parse(key);
        const assets::AssetId id = raw_id.valid() ? db.resolve_id(raw_id) : assets::AssetId{std::strtoull(key.c_str(), nullptr, 16)};
        const std::shared_ptr<const assets::AssetRecord> rec = db.find(id);
        std::vector<DerivedTexturePlan> mat_plans;
        std::set<std::string, std::less<>> mat_seen;
        if (rec != nullptr) {
            collect_material_plans(db, rec->path, profile, mat_seen, mat_plans, store);
        } else {
            assets::AssetRecord model_rec;
            std::string mat_name;
            if (!assets::model_material_for_subasset(db, id, model_rec, mat_name)) return;
            collect_model_material_plans(db, model_rec, profile, mat_name, mat_seen, mat_plans, store);
        }
        if (cache != nullptr) cache->by_material[key] = mat_plans;
        for (DerivedTexturePlan& p : mat_plans) {
            if (store != nullptr) { std::string sk; if (find_material_texture(*store, p.reference, texture_format_channels(p.target.format), sk) != 0) continue; }
            const std::string tag = resolved_plan_tag(db, p.reference, p.role, p.srgb, p.rgb_normal);
            if (seen_textures.insert(tag).second) plans.push_back(std::move(p));
        }
    };
    auto ref_of = [](const core::json::Value& c, const char* field) { const core::json::Value* r = c.find(field); return r != nullptr && r->type() == core::json::Type::String ? r->as_string() : std::string(); };
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        for (const char* kind : {"DecalProjector", "ParticleCollisionDecal", "TrailRenderer", "SpriteRenderer", "SpriteMask", "GroundPatch"})
            if (const auto it = e->components.find(kind); it != e->components.end()) material(ref_of(it->second, "material"));
        if (const auto it = e->components.find("ParticleRenderer"); it != e->components.end()) { material(ref_of(it->second, "material")); material(ref_of(it->second, "trail_material")); }
        if (const auto it = e->components.find("CsgBody"); it != e->components.end()) { material(ref_of(it->second, "material")); material(ref_of(it->second, "interior_material")); }
        for (const char* kind : {"MeshRenderer", "CsgCombine"}) {
            if (const auto it = e->components.find(kind); it != e->components.end()) {
                material(ref_of(it->second, "material"));
                if (const core::json::Value* list = it->second.find("materials"); list != nullptr && list->type() == core::json::Type::Array)
                    for (const core::json::Value& m : list->as_array()) if (m.type() == core::json::Type::String) material(m.as_string());
            }
        }
        if (e->prefab) {
            for (const scene::Override& o : e->prefab->overrides) {
                if ((o.path.ends_with("/material") || o.path.ends_with("/trail_material") || o.path.ends_with("/interior_material")) && o.value.type() == core::json::Type::String)
                    material(o.value.as_string());
                else if (o.path.ends_with("/materials") && o.value.type() == core::json::Type::Array)
                    for (const core::json::Value& m : o.value.as_array()) if (m.type() == core::json::Type::String) material(m.as_string());
            }
        }
    }
    return plans;
}

PrederiveResult prederive_textures(assets::DerivationCache& cache, std::span<const DerivedTexturePlan> plans, const PrederiveDesc& desc) {
    JAGE_PROFILE_ZONE("prederive-textures", "renderer");
    PrederiveResult result;
    result.planned = static_cast<std::uint32_t>(plans.size());
    const std::int64_t start = platform::monotonic_ns();
    if (cache.read_only() || cache.closed()) { result.ns = platform::monotonic_ns() - start; return result; }
    std::vector<const DerivedTexturePlan*> missing;
    for (const DerivedTexturePlan& p : plans) if (!cache.touch(p.key)) missing.push_back(&p);
    result.missing = static_cast<std::uint32_t>(missing.size());
    if (missing.empty()) { result.ns = platform::monotonic_ns() - start; return result; }
    // Pin planned keys across the batch so parallel writes never evict an entry produced earlier in this pass.
    assets::DerivationCache::PinScope batch_pins(cache);
    for (const DerivedTexturePlan& p : plans) batch_pins.pin(p.key);
    const std::shared_ptr<DerivedPlanCache> pcache = desc.store != nullptr ? plan_cache_of(*desc.store) : nullptr;
    // The first texture that does not get into the cache ends the batch: a build needs each of them, and a bind makes the others itself.
    std::atomic<bool> unwritten{false};
    auto keep_if_unwritten = [&](const DerivedTexturePlan& p, assets::TextureBlob& blob) {
        if (!cache.write_failed() || cache.has(p.key)) return;
        unwritten.store(true, std::memory_order_release);
        if (pcache == nullptr) return;
        std::lock_guard lk(pcache->unwritten_mutex);
        pcache->unwritten_blobs[p.key.hex()] = std::move(blob);
    };
    const auto go_on = [&](std::size_t begun) {
        return !unwritten.load(std::memory_order_acquire) && (!desc.go_on || desc.go_on(begun, missing.size(), missing[begun]->asset_path));
    };
    const jobs::ScopedStart pool;  // a pool it starts ends with the batch: the caller's later threads stay outside no running pool
    std::mutex counts;
    const auto derive = [&](std::size_t i) {
        const DerivedTexturePlan& p = *missing[i];
        assets::TextureBlob blob;
        std::string error;
        const bool ok = derive_planned_texture(cache, p, blob, error);
        if (ok) keep_if_unwritten(p, blob);
        else core::emit(core::Severity::Warning, "renderer", "texture " + p.reference + ": " + error);
        const std::lock_guard lock(counts);
        ++(ok ? result.derived : result.failed);
        if (!ok) result.errors.push_back(p.asset_path + ": " + error);
    };
    if (jobs::can_run_top_level()) {
        LoadRoom free;
        result.peak_work_bytes = run_in_room(desc.room != nullptr ? *desc.room : free,
                                             {.name = "derive-texture", .count = missing.size(), .bytes = [&](std::size_t i) { return missing[i]->work_bytes; }, .go_on = go_on, .one = derive});
    } else {
        for (std::size_t i = 0; i < missing.size() && go_on(i); ++i) derive(i);
    }
    std::sort(result.errors.begin(), result.errors.end());
    result.ns = platform::monotonic_ns() - start;
    return result;
}

namespace {

assets::Image solid_terrain_image(const std::uint8_t rgba[4]) {
    assets::Image img;
    img.width = img.height = 4;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels.resize(4u * 4u * 4u);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) std::memcpy(img.pixels.data() + i, rgba, 4);
    return img;
}

bool read_terrain_slice_source(const TerrainSlicePlan& plan, assets::Image& img, std::string& error) {
    if (plan.is_solid) {
        img = solid_terrain_image(plan.solid_rgba);
        return true;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(plan.image_path, bytes)) { error = "cannot read " + plan.image_path; return false; }
    if (plan.from_source) return assets::decode_texture_pixels(plan.image_path, bytes, plan.pixels, img, error);
    assets::TextureRole stored{};
    if (!assets::deserialize_image(bytes, img, stored)) { error = "the intermediate " + plan.image_path + " does not read"; return false; }
    if (plan.channels >= 1 && plan.channels <= 4) img.channels = plan.channels;
    return true;
}

// What the plan asks of an imported layer whose 8-bit texels go into the slice as they are: its header, no texel.
bool read_slice_shape(const TerrainSlicePlan& plan, assets::Image& img) {
    platform::FileInfo file;
    std::string head;
    assets::TextureRole stored{};
    return !plan.is_solid && !plan.from_source && platform::stat(plan.image_path, file) && platform::detail::read_head(plan.image_path, assets::kStoredImageHead, head) &&
           assets::stored_image_shape(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(head.data()), head.size()), file.size, img, stored) &&
           img.format == assets::PixelFormat::RGBA8;
}

core::Sha256 terrain_slice_key(const TerrainSlicePlan& p, const core::Sha256& src_hash) {
    core::Sha256Stream s;
    s.update("jage-terrain-lit-slice 2\n");
    s.update(std::to_string(assets::kTextureEncoderVersion));
    s.update("\n");
    s.update(rhi::format_name(p.array_format));
    s.update("\n");
    s.update(assets::role_name(p.load_role));
    s.update("/");
    s.update(assets::role_name(p.mip_role));
    s.update(p.srgb ? "/srgb" : "/lin");
    s.update(p.narrow_height ? "/nh" : "/std");
    const std::uint32_t dims[4] = {p.array_w, p.array_h, static_cast<std::uint32_t>(p.import.role), static_cast<std::uint32_t>(p.import.compression)};
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(dims), sizeof dims));
    const std::uint8_t mflags[11] = {
        static_cast<std::uint8_t>(p.mips.enabled), static_cast<std::uint8_t>(p.mips.preserve_coverage),
        static_cast<std::uint8_t>(p.mips.border), static_cast<std::uint8_t>(p.mips.fade_out),
        static_cast<std::uint8_t>(p.mips.fade_start), static_cast<std::uint8_t>(p.mips.fade_end),
        static_cast<std::uint8_t>(p.mips.renormalize), static_cast<std::uint8_t>(p.mips.alpha_transparency),
        static_cast<std::uint8_t>(p.mips.edge_u), static_cast<std::uint8_t>(p.mips.edge_v),
        static_cast<std::uint8_t>(p.pixels.alpha)};
    s.update(std::span<const std::uint8_t>(mflags));
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p.mips.alpha_cutoff), sizeof(float)));
    if (p.mips.coverage_channel != assets::MipSettings{}.coverage_channel) s.update("/coverage" + std::to_string(p.mips.coverage_channel));
    if (p.mips.pixels) s.update("/pixels");
    s.update(std::span<const std::uint8_t>(src_hash.bytes));
    return s.finish();
}

}  // namespace

bool plan_terrain_material_arrays(assets::Database& db, std::string_view material_path, TerrainMaterialPlan& out, std::string& error, MaterialTexturePlanDiagnostics* diagnostics) {
    out = TerrainMaterialPlan{};
    out.material_path = std::string(material_path);
    std::string text, merr;
    core::json::Value v;
    core::json::ParseError perr;
    if (!platform::read_text(db.checked_file(material_path), text) || !core::json::parse(text, v, perr)) return false;
    if (is_graph_material(v)) return false;
    MaterialAsset asset;
    {
        const schema::ReadScope read("renderer");
        if (!asset.from_json(v, merr) || asset.family() != MaterialFamily::Terrain) return false;
    }
    const auto manifest = db.manifest_snapshot();
    std::set<std::string, std::less<>> sources_seen;
    struct PreparedSlice {
        TerrainSlicePlan plan;
        core::Sha256 src_hash;
        assets::Image prepared_image;
    };
    auto prepare_slot = [&](std::string_view kind, std::uint32_t idx, const MaterialTextureSlot& slot, assets::TextureRole mip_role, bool use_mips, const std::uint8_t fallback_rgba[4], PreparedSlice& ps) -> bool {
        const std::string property = slot_key(slot, idx);
        ps = PreparedSlice{};
        ps.plan.material_path = out.material_path;
        ps.plan.array_kind = std::string(kind);
        ps.plan.slice_index = idx;
        ps.plan.srgb = slot.srgb;
        ps.plan.load_role = slot.role;
        ps.plan.mip_role = mip_role;
        ps.plan.narrow_height = slot.one_channel;
        const auto it = asset.textures.find(property);
        if (it == asset.textures.end() || it->second.empty()) {
            ps.plan.is_solid = true;
            std::memcpy(ps.plan.solid_rgba, fallback_rgba, 4);
            ps.prepared_image = solid_terrain_image(fallback_rgba);
            core::Sha256Stream ss;
            ss.update("solid:");
            ss.update(std::span<const std::uint8_t>(fallback_rgba, 4));
            ps.src_hash = ss.finish();
            return false;
        }
        ps.plan.reference = it->second;
        assets::Image builtin;
        if (unity_builtin_texture(it->second, builtin)) {
            ps.plan.is_solid = true;
            std::memcpy(ps.plan.solid_rgba, fallback_rgba, 4);
            ps.prepared_image = solid_terrain_image(fallback_rgba);
            core::Sha256Stream ss;
            ss.update("solid:");
            ss.update(std::span<const std::uint8_t>(fallback_rgba, 4));
            ps.src_hash = ss.finish();
            return false;
        }
        const std::string path = resolve_reference(db, it->second);
        if (path.empty() || path.ends_with(".texture") || path.ends_with(".asset") || !is_image_path(path)) {
            if (diagnostics != nullptr && !path.ends_with(".texture") && !path.ends_with(".asset") && !is_render_texture_document(db, path)) {
                ++diagnostics->texture_references;
                diagnostics->unresolved.push_back(it->second);
            }
            ps.plan.is_solid = true;
            std::memcpy(ps.plan.solid_rgba, fallback_rgba, 4);
            ps.prepared_image = solid_terrain_image(fallback_rgba);
            core::Sha256Stream ss;
            ss.update("solid:");
            ss.update(std::span<const std::uint8_t>(fallback_rgba, 4));
            ps.src_hash = ss.finish();
            return false;
        }
        ps.plan.asset_path = path;
        const std::string full = db.checked_file(path);
        const assets::ManifestEntry* me = manifest->find_path(path);
        const core::json::Value settings = assets::texture_effective_settings(me != nullptr ? &me->settings : nullptr);
        const bool has_imp = me != nullptr && texture_import_from_settings(settings, ps.plan.import);
        if (use_mips && has_imp) {
            ps.plan.mips = ps.plan.import.mips;
            ps.plan.mips.edge_u = ps.plan.import.sampler.wrap_u;
            ps.plan.mips.edge_v = ps.plan.import.sampler.wrap_v;
        }
        {
            std::string aerr;
            (void)assets::parse_pixel_settings(path, settings, ps.plan.pixels, aerr);
        }
        const auto rec = db.find_path(path);
        const bool has_hash = rec != nullptr && rec->imported && !(rec->content_hash == core::Sha256{});
        const std::string inter = has_hash && !rec->intermediate_dir.empty() && !rec->intermediate_files.empty()
                                      ? platform::join(rec->intermediate_dir, rec->intermediate_files[0])
                                      : std::string();
        platform::FileInfo fi;
        const bool has_source_file = platform::stat(full, fi);
        std::vector<std::uint8_t> raw;
        core::Sha256 raw_hash;
        bool raw_read = false;
        const bool settings_match = rec != nullptr &&
                                    (!rec->import_settings_known || rec->import_settings == core::json::write(me != nullptr ? me->settings : core::json::Value()));
        const bool rec_fresh = has_hash && !inter.empty() && platform::exists(inter) &&
                               rec->importer_version == current_texture_importer_version(path) && settings_match &&
                               (!has_source_file || db.source_current(*rec, &raw, &raw_hash, &raw_read) == assets::SourceMatch::Same);
        if (rec_fresh) {
            ps.plan.image_path = inter;
            ps.plan.from_source = false;
            if (const core::json::Value* ch = rec->metadata.find("channels"); ch != nullptr && ch->type() == core::json::Type::Int && ch->as_int() >= 1 && ch->as_int() <= 4)
                ps.plan.channels = static_cast<std::uint8_t>(ch->as_int());
            ps.src_hash = assets::pixels_hash(*rec);
        } else {
            if (!has_source_file) {
                if (diagnostics != nullptr) {
                    ++diagnostics->texture_references;
                    diagnostics->unresolved.push_back(it->second);
                }
                ps.plan.is_solid = true;
                std::memcpy(ps.plan.solid_rgba, fallback_rgba, 4);
                ps.prepared_image = solid_terrain_image(fallback_rgba);
                core::Sha256Stream ss;
                ss.update("solid:");
                ss.update(std::span<const std::uint8_t>(fallback_rgba, 4));
                ps.src_hash = ss.finish();
                return false;
            }
            if (!raw_read && !platform::read_file(full, raw)) return false;
            ps.plan.image_path = full;
            ps.plan.from_source = true;
            ps.src_hash = raw_read ? raw_hash : core::sha256(raw);
        }
        if (!read_slice_shape(ps.plan, ps.prepared_image)) {
            std::string rerr;
            if (!read_terrain_slice_source(ps.plan, ps.prepared_image, rerr)) {
                error = property + ": " + rerr;
                return false;
            }
            if (ps.plan.from_source && assets::pixels_composed(path, ps.plan.pixels)) ps.src_hash = assets::pixels_hash(ps.prepared_image);
            const assets::TextureRole eff_role = has_imp && ps.plan.import.role == assets::TextureRole::Height ? assets::TextureRole::Height : slot.role;
            std::string why;
            if (!prepare_material_image(ps.prepared_image, slot.srgb, eff_role, ps.plan.import.compression, property, it->second, why, false, slot.one_channel)) {
                error = why;
                return false;
            }
        }
        if (diagnostics != nullptr) ++diagnostics->texture_references;
        if (sources_seen.insert(path).second) out.source_paths.push_back(path);
        return true;
    };
    const std::size_t count = asset.terrain.layers.size();
    const std::uint8_t grey_opaque[4] = {128, 128, 128, 255};
    const std::uint8_t bump[4] = {128, 128, 255, 255};
    const std::uint8_t grey_half[4] = {128, 128, 128, 128};
    const std::uint8_t red_ctrl[4] = {255, 0, 0, 0};
    const std::uint8_t zero_ctrl[4] = {0, 0, 0, 0};
    auto finalize_array = [&](std::string_view kind, std::vector<PreparedSlice>& slices, bool is_color, assets::TextureRole mip_role) {
        if (slices.empty()) return;
        std::vector<assets::Image> imgs;
        imgs.reserve(slices.size());
        for (const PreparedSlice& ps : slices) imgs.push_back(ps.prepared_image);
        const std::uint32_t aw = imgs[0].width, ah = imgs[0].height;
        const rhi::Format afmt = TextureStore::array_format_for(imgs, is_color, mip_role);
        TerrainArrayPlan ap;
        ap.kind = std::string(kind);
        ap.width = aw;
        ap.height = ah;
        ap.format = afmt;
        for (PreparedSlice& ps : slices) {
            ps.plan.array_w = aw;
            ps.plan.array_h = ah;
            ps.plan.array_format = afmt;
            ps.plan.key = db.derivations().relaxed_key(terrain_slice_key(ps.plan, ps.src_hash));
            ps.plan.work_bytes = static_cast<std::uint64_t>(aw) * ah * 32u;
            ap.slices.push_back(std::move(ps.plan));
        }
        out.arrays.push_back(std::move(ap));
    };
    if (count > 0) {
        std::vector<PreparedSlice> splat(count), normal(count), mask(count);
        bool any_normal = false, any_mask = false;
        for (std::size_t i = 0; i < count; ++i) {
            const auto layer = static_cast<std::uint32_t>(i);
            (void)prepare_slot("splat", layer, texture_slot("_Splat", MaterialFamily::Terrain), assets::TextureRole::Color, true, grey_opaque, splat[i]);
            if (prepare_slot("normal", layer, texture_slot("_Normal", MaterialFamily::Terrain), assets::TextureRole::Normal, true, bump, normal[i])) any_normal = true;
            if (prepare_slot("mask", layer, texture_slot("_Mask", MaterialFamily::Terrain), assets::TextureRole::Color, true, grey_half, mask[i])) any_mask = true;
            if (!error.empty()) return false;
        }
        finalize_array("splat", splat, true, assets::TextureRole::Color);
        if (any_normal) finalize_array("normal", normal, false, assets::TextureRole::Normal);
        if (any_mask) finalize_array("mask", mask, false, assets::TextureRole::Color);
    }
    const std::size_t groups = std::max<std::size_t>(1, (count + 3) / 4);
    std::vector<PreparedSlice> control(groups);
    for (std::size_t g = 0; g < groups; ++g) {
        (void)prepare_slot("control", static_cast<std::uint32_t>(g), texture_slot("_Control", MaterialFamily::Terrain), assets::TextureRole::Color, false, g == 0 ? red_ctrl : zero_ctrl, control[g]);
        if (!error.empty()) return false;
    }
    finalize_array("control", control, false, assets::TextureRole::Color);
    static constexpr const MaterialTextureSlot& kHoles = texture_slot("_TerrainHolesTexture", MaterialFamily::Terrain);
    if (const auto hit = asset.textures.find(std::string(kHoles.name)); hit != asset.textures.end() && !hit->second.empty()) {
        std::vector<PreparedSlice> holes(1);
        if (prepare_slot("holes", 0, kHoles, assets::TextureRole::Color, true, grey_opaque, holes[0])) {
            finalize_array("holes", holes, false, assets::TextureRole::Color);
        }
        if (!error.empty()) return false;
    }
    return true;
}

bool derive_terrain_slice(assets::DerivationCache& cache, const TerrainSlicePlan& plan, assets::TextureBlob& out, std::string& error) {
    JAGE_PROFILE_ZONE("derive-terrain-slice", "renderer");
    std::vector<std::uint8_t> cached;
    if (cache.read(plan.key, cached) && assets::deserialize_texture(cached, out) && valid_derived_2d_blob(out)) return true;
    const core::LoadWait held("a terrain layer the cache did not hold");
    assets::Image img;
    if (!read_terrain_slice_source(plan, img, error)) return false;
    if (!plan.is_solid) {
        const assets::TextureRole eff_role = plan.import.role == assets::TextureRole::Height ? assets::TextureRole::Height : plan.load_role;
        std::string why;
        if (!prepare_material_image(img, plan.srgb, eff_role, plan.import.compression, plan.array_kind, plan.reference, why, false, plan.narrow_height)) {
            error = why;
            return false;
        }
    }
    out = TextureStore::build_array_slice_blob(img, plan.array_w, plan.array_h, plan.array_format, plan.mips, plan.mip_role, assets::MipBuildCause::Derivation);
    if (out.mips.empty()) { error = "terrain slice mip chain is empty"; return false; }
    if (!cache.read_only()) {
        const std::vector<std::uint8_t> bytes = assets::serialize_texture(out);
        if (!cache.write(plan.key, bytes)) { error = "cannot store terrain slice " + plan.key.hex(); return false; }
    }
    return true;
}

PrederiveResult prederive_terrain_slices(assets::DerivationCache& cache, std::span<const TerrainSlicePlan> plans, const PrederiveDesc& desc) {
    PrederiveResult result;
    result.planned = static_cast<std::uint32_t>(plans.size());
    if (plans.empty() || cache.read_only()) return result;
    const std::int64_t start = platform::monotonic_ns();
    std::vector<const TerrainSlicePlan*> missing;
    std::set<std::string> seen;
    for (const TerrainSlicePlan& p : plans) {
        if (!seen.insert(p.key.hex()).second) continue;
        if (!cache.touch(p.key)) missing.push_back(&p);
    }
    result.missing = static_cast<std::uint32_t>(missing.size());
    if (missing.empty()) { result.ns = platform::monotonic_ns() - start; return result; }
    const core::LoadWait held("terrain layers the cache did not hold");
    assets::DerivationCache::PinScope batch_pins(cache);
    for (const TerrainSlicePlan& p : plans) batch_pins.pin(p.key);
    const auto go_on = [&](std::size_t begun) { return !desc.go_on || desc.go_on(begun, missing.size(), missing[begun]->asset_path); };
    const jobs::ScopedStart pool;
    std::mutex counts;
    const auto derive = [&](std::size_t i) {
        const TerrainSlicePlan& p = *missing[i];
        assets::TextureBlob blob;
        std::string error;
        const bool ok = derive_terrain_slice(cache, p, blob, error);
        const std::lock_guard lock(counts);
        ++(ok ? result.derived : result.failed);
        if (!ok) result.errors.push_back(p.material_path + "#" + p.array_kind + ": " + error);
    };
    if (jobs::can_run_top_level()) {
        LoadRoom free;
        result.peak_work_bytes = run_in_room(desc.room != nullptr ? *desc.room : free,
                                             {.name = "derive-terrain-slice", .count = missing.size(), .bytes = [&](std::size_t i) { return missing[i]->work_bytes; }, .go_on = go_on, .one = derive});
    } else {
        for (std::size_t i = 0; i < missing.size() && go_on(i); ++i) derive(i);
    }
    std::sort(result.errors.begin(), result.errors.end());
    result.ns = platform::monotonic_ns() - start;
    return result;
}

namespace {
std::string terrain_material_path(assets::Database& db, const assets::Manifest& manifest, std::string_view key) {
    const assets::AssetId id = assets::AssetId::parse(key);
    if (!id.valid()) return std::string(key);
    const assets::AssetId resolved = manifest.resolve(id);
    if (const auto rec = db.find(resolved); rec != nullptr) return rec->path;
    const assets::ManifestEntry* entry = manifest.find(resolved);
    return entry != nullptr ? entry->path : std::string(key);
}

// A loose project's terrain material as a build plans it. Not `whole`: a layer no plan reads, or no room for its slice; the binding reads the images.
struct LooseTerrain {
    std::string material;
    TerrainMaterialPlan plan;
    bool whole = false;
};

void plan_loose_terrain(assets::Database& db, TextureStore& store, const std::string& material, LooseTerrain& out) {
    out = LooseTerrain{material, {}, false};
    assets::DerivationCache& cache = db.derivations();
    MaterialTexturePlanDiagnostics left;
    std::string error;
    if (!plan_terrain_material_arrays(db, material, out.plan, error, &left) || !left.unresolved.empty()) return;
    std::vector<TerrainSlicePlan> slices;
    for (const TerrainArrayPlan& array : out.plan.arrays) slices.insert(slices.end(), array.slices.begin(), array.slices.end());
    if (std::ranges::any_of(slices, [](const TerrainSlicePlan& s) { return s.is_solid && !s.reference.empty(); })) return;
    if ((cache.closed() || cache.write_failed()) && !std::ranges::all_of(slices, [&cache](const TerrainSlicePlan& s) { return cache.has(s.key); })) return;
    const PrederiveResult made = prederive_terrain_slices(cache, slices);
    store.derived_stats().prederived += made.derived;
    store.derived_stats().derive_ns += made.ns;
    out.whole = made.failed == 0;
    for (const TerrainArrayPlan& array : out.plan.arrays)
        if (out.whole && array.format != rhi::Format::RGBA8Srgb && array.format != rhi::Format::RGBA8Unorm)
            core::emit(core::Severity::Info, "renderer", "terrain array " + material + "#" + array.kind + " uses " + std::string(rhi::format_name(array.format)) + ": a layer has more than 8 bits a channel");
}

TextureStore::DerivedTextureStatus loose_terrain_array(assets::Database& db, TextureStore& store, const LooseTerrain& terrain, std::string_view kind, std::vector<assets::TextureBlob>& out) {
    const auto array = std::ranges::find(terrain.plan.arrays, kind, &TerrainArrayPlan::kind);
    if (!terrain.whole || array == terrain.plan.arrays.end()) return TextureStore::DerivedTextureStatus::NotPlanned;
    const std::int64_t start = platform::monotonic_ns();
    for (const TerrainSlicePlan& slice : array->slices) {
        std::string error;
        if (!derive_terrain_slice(db.derivations(), slice, out.emplace_back(), error)) { out.clear(); return TextureStore::DerivedTextureStatus::NotPlanned; }
    }
    TextureStore::DerivedStats& stats = store.derived_stats();
    stats.cache_hits += static_cast<std::uint32_t>(out.size());
    stats.read_ns += platform::monotonic_ns() - start;
    return TextureStore::DerivedTextureStatus::Bound;
}
}  // namespace

TextureStore::TerrainArraySource project_terrain_array_source(assets::Database& db, TextureStore& store) {
    return [&db, &store, loose = std::make_shared<LooseTerrain>()](std::string_view material_key, std::string_view array_kind, std::vector<assets::TextureBlob>& out, std::string& error) -> TextureStore::DerivedTextureStatus {
        out.clear();
        const auto manifest = db.manifest_snapshot();
        if (!db.derivations().read_only()) {
            const std::string material = terrain_material_path(db, *manifest, material_key);
            if (loose->material != material) plan_loose_terrain(db, store, material, *loose);
            return loose_terrain_array(db, store, *loose, array_kind, out);
        }
        const assets::TextureTableView view = assets::project_texture_table(db.root(), *manifest);
        if (view.state == assets::TextureTableState::Absent) return TextureStore::DerivedTextureStatus::NotPlanned;
        if (view.state == assets::TextureTableState::Broken) {
            error = "terrain array " + std::string(material_key) + "#" + std::string(array_kind) + ": " + view.error;
            ++store.derived_stats().failed;
            const auto cache = plan_cache_of(store);
            cache->sync(db, {}, view.generation);
            if (cache->pack_errors_emitted.insert(std::string("table:") + std::string(material_key)).second)
                core::emit(core::Severity::Error, "renderer", error);
            return TextureStore::DerivedTextureStatus::PackMissing;
        }
        const std::string mpath = terrain_material_path(db, *manifest, material_key);
        const auto mit = view.table->terrain_arrays.find(mpath);
        if (mit == view.table->terrain_arrays.end()) return TextureStore::DerivedTextureStatus::NotPlanned;
        const auto kit = mit->second.find(array_kind);
        if (kit == mit->second.end()) return TextureStore::DerivedTextureStatus::NotPlanned;
        const auto cache = plan_cache_of(store);
        cache->sync(db, view.table->profile, view.generation);
        const std::int64_t t0 = platform::monotonic_ns();
        out.reserve(kit->second.keys.size());
        for (const core::Sha256& key : kit->second.keys) {
            std::vector<std::uint8_t> bytes;
            assets::TextureBlob blob;
            if (!db.derivations().read(key, bytes) || !assets::deserialize_texture(bytes, blob) || !valid_derived_2d_blob(blob) ||
                blob.width != kit->second.width || blob.height != kit->second.height || blob.format != kit->second.format) {
                const std::string khex = key.hex();
                error = "built pack missing or corrupt derived terrain slice " + mpath + "#" + std::string(array_kind) + " (key " + khex + ")";
                ++store.derived_stats().failed;
                if (cache->pack_errors_emitted.insert(khex).second) core::emit(core::Severity::Error, "renderer", error);
                out.clear();
                return TextureStore::DerivedTextureStatus::PackMissing;
            }
            out.push_back(std::move(blob));
        }
        store.derived_stats().cache_hits += static_cast<std::uint32_t>(out.size());
        store.derived_stats().read_ns += platform::monotonic_ns() - t0;
        return TextureStore::DerivedTextureStatus::Bound;
    };
}

}  // namespace jage::renderer
