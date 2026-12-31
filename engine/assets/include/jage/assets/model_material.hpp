#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture_table.hpp"

namespace jage::assets {

// A model's own materials (manual 10, "Model materials"): a "material:<name>" sub-asset resolves to its model's material.
struct ModelMaterial {
    MaterialData material;
    std::string model_path;   // the model below the assets folder
    std::uint32_t index = 0;  // the material's index in the model
    std::shared_ptr<const Model> model;  // the intermediate: a binding that holds it reads its maps without reading it again
};
// The first material with the sub-asset's name in the model's order (duplicate names share one id, as meshes do).
[[nodiscard]] bool load_model_material(Database& db, AssetId id, ModelMaterial& out, std::string& error, AssetRequester requester = {});
// Resolves a "material:<name>" sub-asset id to its owning model record and material name without loading meshes.
[[nodiscard]] bool model_material_for_subasset(Database& db, AssetId id, AssetRecord& model_rec, std::string& material_name);
// A model's intermediate, read when nobody holds it (assets::read_model).
[[nodiscard]] std::shared_ptr<const Model> read_model_cached(const AssetRecord& rec, std::string& error);

// "<model path>#<role>:<image>", the image beside the model or "embedded:<n>"; the mr role's image is metallic_roughness_source.
enum class ModelTextureRole : std::uint8_t { Color, Normal, Occlusion, MetallicRoughness };
[[nodiscard]] std::string_view model_texture_role_name(ModelTextureRole role) noexcept;
[[nodiscard]] std::string model_texture_reference(std::string_view model_path, ModelTextureRole role, std::string_view image);
[[nodiscard]] bool parse_model_texture_reference(std::string_view reference, std::string& model_path, ModelTextureRole& role, std::string& image);
// The project path of the image file a model texture reference reads, as the import found it ("" for an embedded image).
[[nodiscard]] std::string model_texture_file(Database& db, std::string_view reference);
// The same for an image a model names by its recorded name; the build ships its maps with that file's item.
[[nodiscard]] std::string model_image_file(Database& db, std::string_view model, std::string_view image);
// "<image>@<metallic>,<roughness>" with the factors in steps of 1/65535, ",gray" for a grayscale metallic map: materials sharing both share the map.
[[nodiscard]] std::string metallic_roughness_source(const MaterialData& m);
// Source metadata and deterministic input hash for any model material texture (Color, Normal, Occlusion, MetallicRoughness).
struct ModelTextureSource {
    core::Sha256 input_hash;
    std::uint32_t width = 0, height = 0;
    PixelFormat format = PixelFormat::RGBA8;
    std::uint8_t channels = 4;
};
// The input hash alone (the image's bytes, role and factors), never decoding: the hash model_texture_source_info and a bake's key share.
[[nodiscard]] bool model_texture_input_hash(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, core::Sha256& out,
                                            std::string& error, std::string_view resolved = {});
// How many images this process read and hashed for that; an image file no write has changed since is not read again.
[[nodiscard]] std::uint64_t model_images_read();
[[nodiscard]] bool model_texture_source_info(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, ModelTextureSource& out, std::string& error, std::string_view resolved = {});
// Decodes and channel-packs a model material texture without Database access (thread-safe on derivation jobs).
[[nodiscard]] bool decode_model_texture_pixels(std::string_view assets_dir, std::string_view model_path, const Model& model, ModelTextureRole role, const std::string& image, Image& out, std::string& error, std::string_view resolved = {});
// Derives a copy of a model's intermediate with embedded PNG/JPEG bytes cleared for images shipped as JAGETEX3; false if nothing to strip or on error.
[[nodiscard]] bool strip_model_embedded_images(Database& db, const AssetRecord& rec, const std::set<std::string>& derived_embedded_names, core::Sha256& out_key, std::uint64_t& stripped_bytes, std::string& error);
// The pixels in the Lit material's channels: occlusion red into green, metallic-roughness with its factors into red and alpha (cached); `table_override` lets a build decode its own texture table.
[[nodiscard]] bool load_model_texture(Database& db, std::string_view reference, Image& out, std::string& error, const TextureTable* table_override = nullptr);
// A model's derived map (metallic-roughness, occlusion) and its derivation key, produced on a miss: what `jage build` packs beside the
// intermediate and records in the texture table's model_textures under `slot`, so a built game loads it without the source.
struct ModelTextureMap {
    std::string slot;  // model_texture_map_slot(role, image)
    core::Sha256 key;
    ModelTextureRole role = ModelTextureRole::Color;
    std::string image;  // as the slot names it: embedded:<n> for one inside the model, <image>@<factors> for metallic-roughness
};
[[nodiscard]] std::vector<ModelTextureMap> derive_model_textures(Database& db, const AssetRecord& model, std::vector<std::string>& warnings);
[[nodiscard]] std::string model_texture_map_slot(ModelTextureRole role, std::string_view image);
// What a model texture is, without decoding it: in a built game (or `table_override`) the key of its blob, otherwise its image's input hash with the reference.
[[nodiscard]] bool model_texture_identity(Database& db, std::string_view reference, core::Sha256& out, const TextureTable* table_override = nullptr);
// Clears the once-only Warnings of `db`'s missing model textures (Database::open calls it), so an image broken again warns again.
void forget_model_texture_warnings(const Database& db);
// A block build's slot of the texture's blob in the texture table's model_textures ("<role>:<image>").
[[nodiscard]] std::string model_texture_blob_slot(ModelTextureRole role, std::string_view image);
// The blob under `key` read from the derivation cache and its top mip decoded to RGBA8 (a BC5 normal with Z rebuilt); false with a
// Warning naming `reference` when the build lacks it, false for a format without a CPU decoder.
[[nodiscard]] bool decode_model_blob(Database& db, const core::Sha256& key, ModelTextureRole role, std::string_view reference, Image& out, std::string& error);
// Decodes any JAGETEX3 derivation blob's top mip to RGBA8, keeping `blob.srgb` and rebuilding BC5 normal Z.
[[nodiscard]] bool decode_texture_blob_top_mip(Database& db, const core::Sha256& key, std::string_view reference, Image& out, std::string& error);
constexpr std::uint32_t kModelTextureVersion = 1;
constexpr std::uint32_t kModelStrippedVersion = 1;

}  // namespace jage::assets
