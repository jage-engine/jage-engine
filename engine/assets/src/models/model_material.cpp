#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/saturate.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "jage/assets/texture.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::assets {
namespace {
// a missing or unreadable texture of a build is one Warning per database and reference, however often a bind or bake asks again
std::mutex g_warned_mutex;
std::set<std::string, std::less<>> g_warned;

void warn_once(const Database& db, std::string_view reference, const std::string& text) {
    {
        std::lock_guard lock(g_warned_mutex);
        if (!g_warned.emplace(std::string(db.root()) + "\n" + std::string(reference)).second) return;
    }
    core::emit(core::Severity::Warning, "assets", text);
}

constexpr std::array<std::string_view, 4> kRoles{"color", "normal", "occlusion", "mr"};

// The model alone, alive while a binding holds it (ModelMaterial::model): its maps load one after another.
std::shared_ptr<const Model> model_of(const AssetRecord& rec, std::string& error) {
    if (!rec.imported) { error = "model " + rec.path + " did not import"; return nullptr; }
    const std::shared_ptr<const ParsedModel> read = read_model(rec, error);
    return read != nullptr ? std::shared_ptr<const Model>(read, &read->model) : nullptr;
}

// What an image's bytes gave: a bind asks for every image of its document each time, so a file's stay while no write can have changed it.
struct ImageFacts {
    core::Sha256 digest;
    ImageHeader header;
    bool sized = false;  // `header` is known
};
struct KeptImages {
    struct Image { platform::FileIdentity id; std::int64_t seen_ns = 0; ImageFacts facts; };
    std::mutex mutex;
    std::map<std::string, Image> files;
    std::map<std::uint64_t, bool> local;  // by volume
    std::uint64_t read = 0;
};
KeptImages& kept_images() {
    static KeptImages k;
    return k;
}

// The image file a model names: at its recorded path, or where the import found it (beside the model, its texture folders, by name in assets/).
std::string image_file_at(std::string_view assets_dir, std::string_view model_path, const std::string& image) {
    const std::string dir(platform::parent_path(model_path));
    std::string path = platform::normalize(dir.empty() ? image : dir + "/" + image);
    if (!platform::exists(platform::join(std::string(assets_dir), path))) {
        const std::string recorded[] = {image};
        if (std::string found = find_model_image(assets_dir, model_path, recorded); !found.empty()) path = std::move(found);
    }
    return path;
}

// An image's source bytes: embedded in the intermediate (the n-th "embedded:" name holds the n-th byte block) or beside the model.
bool image_bytes_at(std::string_view assets_dir, std::string_view model_path, const Model& model, const std::string& image, std::vector<std::uint8_t>& out, std::string& error, std::string_view resolved = {}) {
    if (image.starts_with("embedded:")) {
        std::size_t slot = 0;
        bool found = false;
        for (const std::string& n : model.images) {
            if (n == image) { found = true; break; }
            if (n.starts_with("embedded:")) ++slot;
        }
        if (!found || slot >= model.embedded_images.size() || model.embedded_images[slot].empty()) { error = "no image " + image + " in " + std::string(model_path); return false; }
        out = model.embedded_images[slot];
        return true;
    }
    if (!resolved.empty()) {
        if (platform::read_file(resolved, out)) return true;
        error = "image " + image + " of " + std::string(model_path) + " did not load from " + std::string(resolved);
        return false;
    }
    const std::string path = image_file_at(assets_dir, model_path, image);
    if (!platform::read_file(platform::join(std::string(assets_dir), path), out)) { error = "image " + path + " of " + std::string(model_path) + " did not load"; return false; }
    return true;
}

// `size`: the header is needed as well, from a decode where the file has none.
bool image_facts(std::string_view assets_dir, std::string_view model_path, const Model& model, const std::string& image, bool size, ImageFacts& out, std::string& error, std::string_view resolved) {
    KeptImages& kept = kept_images();
    const std::string file = image.starts_with("embedded:") ? std::string() : !resolved.empty() ? std::string(resolved) : platform::join(std::string(assets_dir), image_file_at(assets_dir, model_path, image));
    platform::FileIdentity id;
    const bool regular = !file.empty() && platform::file_identity(file, id);
    if (regular) {
        const std::lock_guard lock(kept.mutex);
        const auto it = kept.files.find(file);
        if (it != kept.files.end() && it->second.id == id && platform::read_holds(id, it->second.seen_ns) && (it->second.facts.sized || !size)) { out = it->second.facts; return true; }
    }
    const std::int64_t seen = platform::wall_ns();
    std::vector<std::uint8_t> bytes;
    const bool whole = regular && platform::read_file_identity(file, std::numeric_limits<std::uint64_t>::max(), bytes, id);
    if (!whole && !image_bytes_at(assets_dir, model_path, model, image, bytes, error, resolved)) return false;
    out.digest = core::sha256(bytes);
    out.sized = read_image_header(bytes, out.header);
    if (!out.sized && size) {
        Image decoded;
        if (!decode_image(bytes, decoded, error)) return false;
        out.header = {decoded.width, decoded.height, decoded.format};
        out.sized = true;
    }
    const std::lock_guard lock(kept.mutex);
    ++kept.read;
    if (!whole) return true;
    if (!kept.local.contains(id.volume)) kept.local.emplace(id.volume, platform::on_local_volume(file));
    if (kept.local[id.volume]) kept.files[file] = {id, seen, out};
    return true;
}

bool image_bytes(Database& db, const AssetRecord& rec, const Model& model, const std::string& image, std::vector<std::uint8_t>& out, std::string& error) {
    // the file the import found for the recorded name, which may have been found by another name the file recorded
    if (const core::json::Value* t = rec.metadata.find("textures"); t != nullptr && t->type() == core::json::Type::Array && !image.starts_with("embedded:"))
        for (const core::json::Value& x : t->as_array())
            if (const core::json::Value* name = x.find("texture"); name != nullptr && name->as_string() == image)
                if (const core::json::Value* file = x.find("file"); file && file->type() == core::json::Type::String) {
                    if (file->as_string().empty()) { error = "no image selected for " + image + " of " + rec.path; return false; }
                    if (platform::read_file(db.checked_file(file->as_string()), out)) return true;
                    error = "cannot read image " + file->as_string() + " selected for " + rec.path;
                    return false;
                }
    return image_bytes_at(db.assets_dir(), rec.path, model, image, out, error, {});
}

std::uint16_t scale16(std::uint32_t factor, std::uint16_t v) { return static_cast<std::uint16_t>((static_cast<std::uint64_t>(factor) * v + 32767u) / 65535u); }

bool decode_rgba8(std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    Image img;
    if (!decode_image(bytes, img, error)) return false;
    if (img.format == PixelFormat::RGBA8) { out = std::move(img); return true; }
    convert(img, PixelFormat::RGBA8, out);
    return true;
}

// A factor in [0, 1] in steps of 1/65535: one multiply and a round, the same on every platform.
std::uint32_t quantise(float f) { return static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<double>(std::clamp(f, 0.0f, 1.0f)) * 65535.0))); }
std::uint8_t scale8(std::uint32_t factor, std::uint8_t v) { return static_cast<std::uint8_t>((factor * v + 32767u) / 65535u); }

// "<image>@<mq>,<rq>[,gray]" back into its parts.
bool parse_mr_source(const std::string& s, std::string& image, std::uint32_t& mq, std::uint32_t& rq, bool& gray) {
    const std::size_t at = s.rfind('@');
    if (at == std::string::npos || at == 0) return false;
    image = s.substr(0, at);
    const char* p = s.c_str() + at + 1;
    char* end = nullptr;
    const unsigned long m = std::strtoul(p, &end, 10);
    if (end == p || *end != ',' || m > 65535) return false;
    p = end + 1;
    const unsigned long r = std::strtoul(p, &end, 10);
    if (end == p || r > 65535) return false;
    gray = std::string_view(end) == ",gray";
    if (*end != '\0' && !gray) return false;
    mq = static_cast<std::uint32_t>(m);
    rq = static_cast<std::uint32_t>(r);
    return true;
}

// Occlusion and metallic-roughness in the Lit material's channels, through the derivation cache.
bool derived_texture(Database& db, const AssetRecord& rec, const Model& model, ModelTextureRole role, const std::string& image, Image* out, core::Sha256& key, std::string& error) {
    std::string source = image;
    std::uint32_t mq = 65535, rq = 65535;
    bool gray = false;
    if (role == ModelTextureRole::MetallicRoughness && !parse_mr_source(image, source, mq, rq, gray)) { error = "not a metallic-roughness source: " + image + " of " + rec.path; return false; }
    std::vector<std::uint8_t> bytes;
    if (!image_bytes(db, rec, model, source, bytes, error)) return false;
    DerivationKey k;
    k.input("encoder", "jage-model-texture");
    k.input("version", static_cast<std::uint64_t>(kModelTextureVersion));
    k.input("role", kRoles[static_cast<std::size_t>(role)]);
    k.input("image", core::sha256(bytes));
    if (role == ModelTextureRole::MetallicRoughness) { k.input("factors", (static_cast<std::uint64_t>(mq) << 32) | rq); k.input("layout", gray ? "gray" : "packed"); }
    key = k.finish();
    std::vector<std::uint8_t> derived;
    const bool ok = db.derivations().derive(key, [&](std::vector<std::uint8_t>& produced) {
        Image img;
        if (!decode_rgba8(bytes, img, error)) return false;
        for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) {
            std::uint8_t* p = img.pixels.data() + i;
            if (role == ModelTextureRole::Occlusion) { p[1] = p[2] = p[0]; p[3] = 255; continue; }
            // packed: metallic in blue and roughness in green (glTF); gray: metallic is the gray, roughness the factor
            const std::uint8_t m = gray ? p[0] : scale8(mq, p[2]), smooth = static_cast<std::uint8_t>(255 - scale8(rq, gray ? 255 : p[1]));
            p[0] = p[1] = p[2] = m;
            p[3] = smooth;
        }
        img.srgb = false;
        produced = encode_png(img);
        return true;
    }, derived);
    if (!ok) { if (error.empty()) error = "the " + std::string(kRoles[static_cast<std::size_t>(role)]) + " map of " + rec.path + " did not derive"; return false; }
    if (out == nullptr) return true;
    if (!decode_rgba8(derived, *out, error)) { error = "model texture derivation: corrupt cache entry"; return false; }
    out->srgb = false;
    return true;
}

}  // namespace

bool load_model_material(Database& db, AssetId id, ModelMaterial& out, std::string& error, AssetRequester requester) {
    id = db.resolve_id(id);
    std::string name;
    AssetRecord rec;
    if (!db.ensure_imported(id, rec, &name, requester) || name.empty()) {
        if (rec.in_flight) { error = "material asset not imported yet: " + rec.path; return false; }
        if (!rec.error.empty()) { error = rec.path + ": " + rec.error; return false; }
        db.report_missing(id, requester);
        error = "material asset missing";
        return false;
    }
    if (!name.starts_with("material:")) { error = "sub-asset " + name + " of " + rec.path + " is not a material"; return false; }
    const std::shared_ptr<const Model> model = model_of(rec, error);
    if (!model) return false;
    name = name.substr(9);
    for (std::size_t i = 0; i < model->materials.size(); ++i) {
        if (model->materials[i].name != name) continue;
        out.material = model->materials[i];
        out.model_path = rec.path;
        out.index = static_cast<std::uint32_t>(i);
        out.model = model;
        return true;
    }
    error = "no material named " + name + " in " + rec.path;
    return false;
}

std::string_view model_texture_role_name(ModelTextureRole role) noexcept {
    return kRoles[static_cast<std::size_t>(role)];
}

std::shared_ptr<const Model> read_model_cached(const AssetRecord& rec, std::string& error) {
    return model_of(rec, error);
}

bool model_material_for_subasset(Database& db, AssetId id, AssetRecord& model_rec, std::string& material_name) {
    id = db.resolve_id(id);
    // a probe: an id no asset lists as a sub-asset is left to the binding, which reports it with its requester
    db.ensure_indexed();
    if (db.find_subasset_owner(id) == nullptr) return false;
    std::string sub;
    if (!db.ensure_imported(id, model_rec, &sub) || !sub.starts_with("material:")) return false;
    material_name = sub.substr(9);
    return true;
}

std::uint64_t model_images_read() {
    KeptImages& kept = kept_images();
    const std::lock_guard lock(kept.mutex);
    return kept.read;
}

namespace {
// The input hash of a model's texture, and what its image's header says where `size` asks for it.
bool texture_input(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, bool size, core::Sha256& out, ImageFacts& facts, std::string& error, std::string_view resolved) {
    std::string source = image;
    std::uint32_t mq = 65535, rq = 65535;
    bool gray = false;
    if (role == ModelTextureRole::MetallicRoughness && !parse_mr_source(image, source, mq, rq, gray)) { error = "not a metallic-roughness source: " + image + " of " + std::string(model_path); return false; }
    if (!image_facts(assets_dir, model_path, model, source, size, facts, error, resolved)) return false;
    DerivationKey k;
    k.input("encoder", "jage-model-texture-source");
    k.input("version", static_cast<std::uint64_t>(kModelTextureVersion));
    k.input("role", kRoles[static_cast<std::size_t>(role)]);
    k.input("image", facts.digest);
    if (role == ModelTextureRole::MetallicRoughness) { k.input("factors", (static_cast<std::uint64_t>(mq) << 32) | rq); k.input("layout", gray ? "gray" : "packed"); }
    out = k.finish();
    return true;
}
}  // namespace

bool model_texture_input_hash(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, core::Sha256& out, std::string& error, std::string_view resolved) {
    ImageFacts facts;
    return texture_input(assets_dir, model_path, model, role, image, false, out, facts, error, resolved);
}

bool model_texture_source_info(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, ModelTextureSource& out, std::string& error, std::string_view resolved) {
    ImageFacts facts;
    if (!texture_input(assets_dir, model_path, model, role, image, true, out.input_hash, facts, error, resolved)) return false;
    out.channels = 4;
    out.width = facts.header.width;
    out.height = facts.header.height;
    out.format = (facts.header.format == PixelFormat::RGBA16 && role != ModelTextureRole::Color) ? PixelFormat::RGBA16 : PixelFormat::RGBA8;
    return out.width > 0 && out.height > 0;
}

bool decode_model_texture_pixels(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, Image& out, std::string& error, std::string_view resolved) {
    std::string source = image;
    std::uint32_t mq = 65535, rq = 65535;
    bool gray = false;
    if (role == ModelTextureRole::MetallicRoughness && !parse_mr_source(image, source, mq, rq, gray)) { error = "not a metallic-roughness source: " + image + " of " + std::string(model_path); return false; }
    std::vector<std::uint8_t> bytes;
    if (!image_bytes_at(assets_dir, model_path, model, source, bytes, error, resolved)) return false;
    Image raw;
    if (!decode_image(bytes, raw, error)) return false;
    // 16-bit colour narrows to 8-bit sRGB per manual 10; 16-bit linear model data keeps 16-bit precision
    const bool keep16 = role != ModelTextureRole::Color && raw.format == PixelFormat::RGBA16;
    if (keep16) {
        out = std::move(raw);
        out.srgb = false;
        out.channels = 4;
        if (role == ModelTextureRole::Occlusion || role == ModelTextureRole::MetallicRoughness) {
            auto* px = reinterpret_cast<std::uint16_t*>(out.pixels.data());
            const std::size_t count = out.pixels.size() / 8;
            for (std::size_t i = 0; i < count; ++i) {
                std::uint16_t* p = px + i * 4;
                if (role == ModelTextureRole::Occlusion) { p[1] = p[2] = p[0]; p[3] = 65535; continue; }
                const std::uint16_t m = gray ? p[0] : scale16(mq, p[2]), smooth = static_cast<std::uint16_t>(65535u - scale16(rq, gray ? std::uint16_t{65535} : p[1]));
                p[0] = p[1] = p[2] = m;
                p[3] = smooth;
            }
        }
        return true;
    }
    if (raw.format == PixelFormat::RGBA8) out = std::move(raw);
    else convert(raw, PixelFormat::RGBA8, out);
    out.srgb = role == ModelTextureRole::Color;
    out.channels = 4;
    if (role == ModelTextureRole::Occlusion || role == ModelTextureRole::MetallicRoughness) {
        for (std::size_t i = 0; i + 3 < out.pixels.size(); i += 4) {
            std::uint8_t* p = out.pixels.data() + i;
            if (role == ModelTextureRole::Occlusion) { p[1] = p[2] = p[0]; p[3] = 255; continue; }
            const std::uint8_t m = gray ? p[0] : scale8(mq, p[2]), smooth = static_cast<std::uint8_t>(255 - scale8(rq, gray ? 255 : p[1]));
            p[0] = p[1] = p[2] = m;
            p[3] = smooth;
        }
    }
    return true;
}

bool strip_model_embedded_images(Database& db, const AssetRecord& rec, const std::set<std::string>& derived_embedded_names, core::Sha256& out_key, std::uint64_t& stripped_bytes, std::string& error) {
    stripped_bytes = 0;
    if (derived_embedded_names.empty()) return false;
    const std::shared_ptr<const Model> m = model_of(rec, error);
    if (!m || m->embedded_images.empty()) return false;
    std::vector<std::size_t> strip_slots;
    std::size_t slot = 0;
    for (const std::string& n : m->images) {
        if (!n.starts_with("embedded:")) continue;
        if (slot < m->embedded_images.size() && !m->embedded_images[slot].empty() && derived_embedded_names.contains(n)) {
            strip_slots.push_back(slot);
            stripped_bytes += m->embedded_images[slot].size();
        }
        ++slot;
    }
    if (strip_slots.empty()) return false;
    DerivationKey k;
    k.input("encoder", "jage-model-stripped");
    k.input("version", static_cast<std::uint64_t>(kModelStrippedVersion));
    k.input("model", rec.content_hash);
    k.input("importer", static_cast<std::uint64_t>(rec.importer_version));
    for (const std::size_t s : strip_slots) k.input("slot", static_cast<std::uint64_t>(s));
    out_key = k.finish();
    std::vector<std::uint8_t> derived;
    const bool ok = db.derivations().derive(out_key, [&](std::vector<std::uint8_t>& produced) {
        Model copy = *m;
        for (const std::size_t s : strip_slots) copy.embedded_images[s].clear();
        return serialize_model_checked(copy, produced, error);
    }, derived);
    if (!ok && error.empty()) error = "could not derive stripped model intermediate for " + rec.path;
    return ok;
}

std::string model_texture_reference(std::string_view model_path, ModelTextureRole role, std::string_view image) {
    return std::string(model_path) + "#" + std::string(kRoles[static_cast<std::size_t>(role)]) + ":" + std::string(image);
}

bool parse_model_texture_reference(std::string_view reference, std::string& model_path, ModelTextureRole& role, std::string& image) {
    for (std::size_t hash = reference.find('#'); hash != std::string_view::npos; hash = reference.find('#', hash + 1)) {
        const std::string_view rest = reference.substr(hash + 1);
        for (std::size_t r = 0; r < kRoles.size(); ++r) {
            if (rest.size() <= kRoles[r].size() || !rest.starts_with(kRoles[r]) || rest[kRoles[r].size()] != ':') continue;
            model_path = std::string(reference.substr(0, hash));
            role = static_cast<ModelTextureRole>(r);
            image = std::string(rest.substr(kRoles[r].size() + 1));
            return !model_path.empty();
        }
    }
    return false;
}

std::string metallic_roughness_source(const MaterialData& m) {
    if (m.metallic_roughness_texture.image.empty()) return {};
    return m.metallic_roughness_texture.image + "@" + std::to_string(quantise(m.metallic)) + "," + std::to_string(quantise(m.roughness)) + (m.metallic_map_gray ? ",gray" : "");
}

bool load_model_texture(Database& db, std::string_view reference, Image& out, std::string& error, const TextureTable* table_override) {
    std::string path, image;
    ModelTextureRole role = ModelTextureRole::Color;
    if (!parse_model_texture_reference(reference, path, role, image)) { error = "not a model texture reference: " + std::string(reference); return false; }
    {
        // a built game (or build-time table_override): the build's blob by the key its texture table records, its top mip decoded
        const TextureTable* active = table_override;
        TextureTableView view;
        if (active == nullptr) {
            const std::shared_ptr<const Manifest> manifest = db.manifest_snapshot();
            view = manifest != nullptr ? project_texture_table(db.root(), *manifest) : TextureTableView{};
            if (view.state == TextureTableState::Ready) active = view.table.get();
        }
        const auto mit = active != nullptr ? active->model_textures.find(path) : decltype(active->model_textures.end()){};
        if (active != nullptr && mit != active->model_textures.end()) {
            if (const auto bit = mit->second.find(model_texture_blob_slot(role, image)); bit != mit->second.end()) return decode_model_blob(db, bit->second, role, reference, out, error);
            const bool mapped = role == ModelTextureRole::Occlusion || role == ModelTextureRole::MetallicRoughness;
            if (const auto sit = mapped ? mit->second.find(model_texture_map_slot(role, image)) : mit->second.end(); sit != mit->second.end()) {
                std::vector<std::uint8_t> derived;
                if (!db.derivations().derive(sit->second, [](std::vector<std::uint8_t>&) { return false; }, derived)) {
                    error = "the " + std::string(kRoles[static_cast<std::size_t>(role)]) + " map of " + path + " is not in the build";
                    return false;
                }
                if (!decode_rgba8(derived, out, error)) { error = "model texture derivation: corrupt cache entry"; return false; }
                out.srgb = false;
                return true;
            }
            // a build that packed the model's materials ships no source image for this texture: a defect of the build
            error = "the " + std::string(kRoles[static_cast<std::size_t>(role)]) + " texture " + image + " of " + path + " is not in the build";
            warn_once(db, reference, std::string(reference) + ": " + error);
            return false;
        }
    }
    AssetRecord rec;
    if (!db.ensure_imported_path(path, rec) || rec.kind != Kind::Model) { error = "model asset missing: " + path; return false; }
    const std::shared_ptr<const Model> model = model_of(rec, error);
    if (!model) return false;
    if (role == ModelTextureRole::Occlusion || role == ModelTextureRole::MetallicRoughness) {
        core::Sha256 key;
        return derived_texture(db, rec, *model, role, image, &out, key, error);
    }
    std::vector<std::uint8_t> bytes;
    return image_bytes(db, rec, *model, image, bytes, error) && decode_rgba8(bytes, out, error);
}

bool model_texture_identity(Database& db, std::string_view reference, core::Sha256& out, const TextureTable* table_override) {
    std::string path, image;
    ModelTextureRole role = ModelTextureRole::Color;
    if (!parse_model_texture_reference(reference, path, role, image)) return false;
    const TextureTable* active = table_override;
    TextureTableView view;
    if (active == nullptr) {
        const std::shared_ptr<const Manifest> manifest = db.manifest_snapshot();
        view = manifest != nullptr ? project_texture_table(db.root(), *manifest) : TextureTableView{};
        if (view.state == TextureTableState::Ready) active = view.table.get();
    }
    if (active != nullptr) {
        if (const auto mit = active->model_textures.find(path); mit != active->model_textures.end()) {
            if (const auto bit = mit->second.find(model_texture_blob_slot(role, image)); bit != mit->second.end()) { out = bit->second; return true; }
            if (const auto sit = mit->second.find(model_texture_map_slot(role, image)); sit != mit->second.end()) { out = sit->second; return true; }
        }
    }
    // a loose project: the image's own hash (the one its blob plans key on), so an edit of an external image changes it
    const std::shared_ptr<const AssetRecord> rec = db.find_path(path);
    if (rec == nullptr || rec->kind != Kind::Model) return false;
    std::string error;
    const std::shared_ptr<const Model> model = read_model_cached(*rec, error);
    core::Sha256 input;
    const auto file = model_texture_file(db, reference);
    const auto resolved = file.empty() ? std::string{} : db.checked_file(file);
    if (resolved.empty() && !image.starts_with("embedded:")) return false;
    if (!model || !model_texture_input_hash(db.assets_dir(), path, *model, role, image, input, error, resolved)) return false;
    core::Sha256Stream h;
    h.update(std::span<const std::uint8_t>(input.bytes.data(), input.bytes.size()));
    h.update(reference);
    out = h.finish();
    return true;
}

void forget_model_texture_warnings(const Database& db) {
    std::lock_guard lock(g_warned_mutex);
    const std::string prefix = std::string(db.root()) + "\n";
    for (auto it = g_warned.lower_bound(prefix); it != g_warned.end() && it->starts_with(prefix);) it = g_warned.erase(it);
}

std::string model_texture_blob_slot(ModelTextureRole role, std::string_view image) {
    return std::string(kRoles[static_cast<std::size_t>(role)]) + ":" + std::string(image);
}

bool decode_texture_blob_top_mip(Database& db, const core::Sha256& key, std::string_view reference, Image& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    TextureBlob blob;
    if (!db.derivations().derive(key, [](std::vector<std::uint8_t>&) { return false; }, bytes) || !deserialize_texture(bytes, blob) || blob.mips.empty()) {
        error = "the build's texture of " + std::string(reference) + " is missing or corrupt";
        warn_once(db, reference, error);
        return false;
    }
    if (!texture_format_decodable(blob.format)) { error = std::string(rhi::format_name(blob.format)) + " has no CPU decoder (" + std::string(reference) + ")"; return false; }
    const TextureMip& top = blob.mips.front();
    if (!decode_texture(blob.format, top.width, top.height, top.bytes, out, error)) return false;
    if (out.format != PixelFormat::RGBA8) { Image c; convert(out, PixelFormat::RGBA8, c); out = std::move(c); }
    out.srgb = blob.srgb;
    if (blob.format == rhi::Format::BC5Unorm || blob.format == rhi::Format::EacRg11Unorm) {
        for (std::size_t i = 0; i + 3 < out.pixels.size(); i += 4) {
            const float x = out.pixels[i] / 127.5f - 1.0f, y = out.pixels[i + 1] / 127.5f - 1.0f;
            const float z = std::sqrt(std::max(0.0f, 1.0f - x * x - y * y));
            out.pixels[i + 2] = core::saturate_cast<std::uint8_t>(std::round(z * 127.5f + 127.5f));
        }
    }
    return true;
}

bool decode_model_blob(Database& db, const core::Sha256& key, ModelTextureRole role, std::string_view reference, Image& out, std::string& error) {
    if (!decode_texture_blob_top_mip(db, key, reference, out, error)) return false;
    if (role != ModelTextureRole::Color) out.srgb = false;
    return true;
}

std::string model_texture_map_slot(ModelTextureRole role, std::string_view image) {
    return "map-" + std::string(kRoles[static_cast<std::size_t>(role)]) + ":" + std::string(image);
}

std::vector<ModelTextureMap> derive_model_textures(Database& db, const AssetRecord& model, std::vector<std::string>& warnings) {
    std::vector<ModelTextureMap> keys;
    std::string error;
    const std::shared_ptr<const Model> m = model_of(model, error);
    if (!m) { warnings.push_back(error); return keys; }
    for (std::size_t i = 0; i < m->materials.size(); ++i) {
        const MaterialData& md = m->materials[i];
        if (md.unlit) continue;  // Unlit samples the base map alone
        const std::pair<ModelTextureRole, std::string> maps[] = {{ModelTextureRole::MetallicRoughness, metallic_roughness_source(md)}, {ModelTextureRole::Occlusion, md.occlusion_texture.image}};
        for (const auto& [role, image] : maps) {
            if (image.empty()) continue;
            core::Sha256 key;
            error.clear();
            if (derived_texture(db, model, *m, role, image, nullptr, key, error)) {
                std::string slot = model_texture_map_slot(role, image);
                if (std::none_of(keys.begin(), keys.end(), [&](const ModelTextureMap& k) { return k.slot == slot; })) keys.push_back(ModelTextureMap{std::move(slot), key, role, image});
            }
            else warnings.push_back("material " + md.name + " of " + model.path + ": " + error);
        }
    }
    return keys;
}

std::string model_image_file(Database& db, std::string_view model, std::string_view image) {
    if (image.empty() || image.starts_with("embedded:")) return {};
    const auto rec = db.find_path(model);
    if (rec == nullptr) return {};
    if (const core::json::Value* t = rec->metadata.find("textures"); t != nullptr && t->type() == core::json::Type::Array)
        for (const core::json::Value& x : t->as_array())
            if (const core::json::Value* name = x.find("texture"); name != nullptr && name->type() == core::json::Type::String && name->as_string() == image)
                if (const core::json::Value* file = x.find("file"); file != nullptr && file->type() == core::json::Type::String) return file->as_string();
    const std::string dir(platform::parent_path(rec->path));
    const std::string path = platform::normalize(dir.empty() ? std::string(image) : dir + "/" + std::string(image));
    if (platform::exists(platform::join(db.assets_dir(), path))) return path;
    const std::string recorded[] = {std::string(image)};
    const std::string found = find_model_image(db.assets_dir(), rec->path, recorded);
    return found.empty() ? path : found;
}

std::string model_texture_file(Database& db, std::string_view reference) {
    std::string model, image, source;
    ModelTextureRole role{};
    std::uint32_t mq = 0, rq = 0;
    bool gray = false;
    if (!parse_model_texture_reference(reference, model, role, image)) return {};
    if (role == ModelTextureRole::MetallicRoughness) { if (!parse_mr_source(image, source, mq, rq, gray)) return {}; image = source; }
    return model_image_file(db, model, image);
}

}  // namespace jage::assets
