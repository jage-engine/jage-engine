// The texture importer: decodes at source resolution in the colour space the role declares (manual chapter 10).
#include <algorithm>
#include <charconv>

#include "jage_pixel_files.hpp"
#include "jage_texture_keys.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_names.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

// A sprite-mode texture defaults to no mips, clamped edges and the colour role; an explicit key keeps its value.
core::json::Value texture_effective_settings(const core::json::Value* settings) {
    // any other texture's settings come back as they are, absent ones as null, so derivation keys over them do not move
    if (settings == nullptr || sprite_mode_of(settings) == SpriteMode::None) return settings != nullptr ? *settings : core::json::Value();
    core::json::Value s = settings->type() == core::json::Type::Object ? *settings : core::json::Value(core::json::Object{});
    for (const auto& [key, value] : {std::pair<const char*, const char*>{texture_keys::wrap_u, "clamp"}, {texture_keys::wrap_v, "clamp"}, {texture_keys::role, "color"}})
        if (s.find(key) == nullptr) s.set(key, core::json::Value(std::string(value)));
    if (s.find(texture_keys::mipmaps) == nullptr) s.set(texture_keys::mipmaps, core::json::Value(false));
    // no compression key: lossless for point filtering, the profile's block format otherwise
    SamplerSettings sampler;
    std::string ignored;
    if (s.find(texture_keys::compression) == nullptr && parse_sampler_settings(s, sampler, ignored) && sprite_compression_for(sampler.filter) == TextureCompression::None) s.set(texture_keys::compression, core::json::Value(std::string("none")));
    return s;
}

namespace {

// A bit for each setting that an earlier importer took and this one checks: its assets import again.
std::uint32_t texture_key_version(const core::json::Value* settings) noexcept {
    constexpr std::uint32_t kMalformedSrgb = 1u << 31, kSixFaces = 1u << 30, kPixelMips = 1u << 29;
    static_assert(kSpriteTableVersion < kPixelMips);
    const auto* srgb = settings ? settings->find(texture_keys::srgb) : nullptr;
    const auto* cube = settings ? settings->find(texture_keys::cube_mapping) : nullptr;
    const bool full = cube && cube->type() == core::json::Type::String && cube->as_string() == cube_mapping_name(CubeMapping::FullCubemap);
    const auto* pixels = settings ? settings->find(texture_keys::mip_pixels) : nullptr;
    return sprite_key_version(settings) | (srgb && srgb->type() != core::json::Type::Bool ? kMalformedSrgb : 0u) | (full ? kSixFaces : 0u) | (pixels && pixels->as_bool() ? kPixelMips : 0u);
}

std::string file_stem(std::string_view relative) {
    const std::size_t slash = relative.find_last_of('/');
    std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);
    if (const std::size_t dot = name.find_last_of('.'); dot != std::string_view::npos && dot > 0) name = name.substr(0, dot);
    return std::string(name);
}

// What the settings make of a decoded picture.
bool finish_pixels(const std::string& file, const PixelSettings& settings, Image& img, std::string& error, std::vector<PixelFile>* files) {
    apply_alpha_source(img, settings.alpha);
    if (!settings.alpha_map.empty()) {
        std::vector<std::uint8_t> bytes;
        const bool read = platform::read_file(platform::join(platform::parent_path(file), settings.alpha_map), bytes);
        if (files != nullptr) files->push_back({settings.alpha_map, true, read, read ? core::sha256(bytes) : core::Sha256{}});
        Image alpha;
        std::string why;
        if (!read) { error = "alpha_map: no file " + settings.alpha_map; return false; }
        if (!decode_image(bytes, alpha, why)) { error = "alpha_map: " + settings.alpha_map + ": " + why; return false; }
        take_alpha(img, alpha);
    }
    if (settings.green_down) turn_green(img);
    return true;
}

void import_texture(const ImportInput& in_raw, ImportOutput& out) {
    core::json::Value settings = texture_effective_settings(in_raw.settings);
    if (settings.type() != core::json::Type::Object) settings = core::json::Value(core::json::Object{});
    ImportInput in = in_raw;
    in.settings = &settings;
    Image img;
    std::string error;
    if (!decode_image(in.bytes, img, error)) { out.error = error; return; }
    SpriteImport sprites;
    if (!parse_sprite_import(settings, img.width, img.height, sprites, error, file_stem(in.relative))) { out.error = error; return; }
    // a multi-page TIFF: its first image is the texture, said once per import
    const std::uint32_t images = tiff_image_count(in.bytes);
    if (images > 1) core::emit(core::Severity::Warning, "assets", "texture " + in.relative + ": a TIFF of " + std::to_string(images) + " images, the first is imported");
    // rows import as stored; a turned or mirrored image says so
    const std::uint32_t orientation = tiff_orientation(in.bytes);
    if (orientation > 1) core::emit(core::Severity::Warning, "assets", "texture " + in.relative + ": TIFF orientation " + std::to_string(orientation) + " is not applied, the rows import as stored");
    const auto [role, srgb] = texture_colour(in.relative, settings, img.format == PixelFormat::RGBA32F);
    img.srgb = srgb;
    // a cube texture: the mapping travels in the metadata, the faces come from the derivation (assets::cube_faces)
    CubeMapping cube = CubeMapping::None;
    if (in.settings != nullptr) {
        if (const core::json::Value* c = in.settings->find(texture_keys::cube_mapping)) {
            if (!parse_cube_mapping(c->as_string(), cube)) { out.error = "unknown cube_mapping " + c->as_string() + " (auto, spheremap, cylindrical, full, none)"; return; }
            if (!cube_mapping_fits(cube, img.width, img.height, error)) { out.error = error; return; }
        }
    }
    // the mipmap settings travel in the import settings; the derivation reads them
    MipSettings mips;
    if (in.settings != nullptr && !parse_mip_settings(*in.settings, mips, error)) { out.error = error; return; }
    // Max Size and compression per platform profile; the derivation's format table reads them
    TextureFormatSettings format;
    if (in.settings != nullptr && !parse_format_settings(*in.settings, format, error)) { out.error = error; return; }
    // and the sampler state (filter mode, aniso level, mip bias, wrap modes); the renderer reads them
    SamplerSettings sampler;
    if (in.settings != nullptr && !parse_sampler_settings(*in.settings, sampler, error)) { out.error = error; return; }
    // the alpha source (none, from grey), another file's alpha and the turned green apply at import
    PixelSettings pixels;
    if (!parse_pixel_settings(in.relative, settings, pixels, error)) { out.error = error; return; }
    std::vector<PixelFile> files;
    const bool finished = finish_pixels(in.path, pixels, img, out.error, &files);
    observe_pixel_files(in.relative, files, out);
    if (!finished) return;
    const core::Sha256 composed = pixels_composed(in.relative, pixels) ? pixels_hash(img) : core::Sha256{};
    // a sprite's transparent texels take the colour of its nearest opaque one, so bilinear edges do not darken
    const core::json::Value* dilate = settings.find(texture_keys::alpha_dilate);
    if (sprites.mode != SpriteMode::None && (dilate == nullptr || dilate->as_bool()))
        for (const SpriteDef& d : sprites.sprites) dilate_alpha(img, d.rect.x, img.height - d.rect.y - d.rect.height, d.rect.width, d.rect.height);
    const std::vector<std::uint8_t> bytes = serialize_image(img, role);
    if (const std::string file = platform::join(in.intermediate_dir, "image.bin"); !platform::write_file(file, bytes)) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Texture;
    out.files = {"image.bin"};
    core::json::Object meta;
    meta.emplace_back("width", core::json::Value(static_cast<std::int64_t>(img.width)));
    meta.emplace_back("height", core::json::Value(static_cast<std::int64_t>(img.height)));
    meta.emplace_back("format", core::json::Value(img.format == PixelFormat::RGBA8 ? "rgba8" : img.format == PixelFormat::RGBA16 ? "rgba16" : "rgba32f"));
    meta.emplace_back("channels", core::json::Value(static_cast<std::int64_t>(img.channels)));
    meta.emplace_back("srgb", core::json::Value(img.srgb));
    meta.emplace_back("opaque", core::json::Value(image_is_opaque(img)));
    meta.emplace_back("role", core::json::Value(std::string(role_name(role))));
    if (images > 1) meta.emplace_back("images", core::json::Value(static_cast<std::int64_t>(images)));
    if (orientation > 1) meta.emplace_back("tiff_orientation", core::json::Value(static_cast<std::int64_t>(orientation)));
    if (cube != CubeMapping::None) meta.emplace_back("cube_mapping", core::json::Value(std::string(cube_mapping_name(cube))));
    write_mip_settings(mips, meta);  // the settings that differ from the defaults
    write_format_settings(format, meta);
    write_sampler_settings(sampler, meta);
    write_alpha_source(pixels.alpha, meta);
    if (!pixels.alpha_map.empty()) meta.emplace_back(texture_keys::alpha_map, core::json::Value(pixels.alpha_map));
    if (pixels.green_down) meta.emplace_back(texture_keys::normal_green, core::json::Value("down"));
    if (pixels_composed(in.relative, pixels)) meta.emplace_back("pixels", core::json::Value(composed.hex()));
    write_sprite_import(sprites, meta);
    for (const SpriteDef& d : sprites.sprites) out.subassets.push_back(sprite_subasset_name(d.name));
    out.metadata = core::json::Value(std::move(meta));
}

}  // namespace

TextureColour texture_colour(std::string_view path, const core::json::Value& settings, bool floating_point) {
    TextureRole role = detect_role(path);
    const auto* name = settings.find(texture_keys::role);
    if (name && name->type() == core::json::Type::String) (void)parse_role(name->as_string(), role);
    const auto* srgb = settings.find(texture_keys::srgb);
    const bool colour = srgb && srgb->type() == core::json::Type::Bool ? srgb->as_bool() : role == TextureRole::Color || role == TextureRole::Emissive;
    return {role, colour && !floating_point};
}

namespace {
// The keys that need no picture to be checked.
bool texture_settings_read(const core::json::Value& settings, std::string& error) {
    using core::json::Type;
    TextureRole role{};
    CubeMapping cube{};
    if (const auto* r = settings.find(texture_keys::role); r && (r->type() != Type::String || !parse_role(r->as_string(), role))) {
        error = "role is not one of";
        for (int i = 0; i <= static_cast<int>(TextureRole::Data); ++i) error += std::string(i == 0 ? " " : ", ") + std::string(role_name(static_cast<TextureRole>(i)));
        return false;
    }
    if (const auto* x = settings.find(texture_keys::srgb); x && x->type() != Type::Bool) { error = "srgb takes true or false"; return false; }
    if (const auto* c = settings.find(texture_keys::cube_mapping); c && (c->type() != Type::String || !parse_cube_mapping(c->as_string(), cube))) {
        error = "cube_mapping is not one of auto, spheremap, cylindrical, full, none";
        return false;
    }
    SamplerSettings sampler;
    MipSettings mips;
    TextureFormatSettings format;
    PixelSettings pixels;
    return parse_pixel_settings({}, settings, pixels, error) && parse_sampler_settings(settings, sampler, error) &&
           parse_mip_settings(settings, mips, error) && parse_format_settings(settings, format, error);
}
}  // namespace

bool sprite_picture(std::string_view path) {
    const Importer* importer = importer_for(path);
    std::string ending(platform::extension(path));
    for (char& c : ending) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return importer != nullptr && importer->kind == Kind::Texture && ending != ".hdr" && ending != ".exr";
}

core::json::Value new_picture_settings(const core::json::Value& project_settings, std::string& error) {
    using core::json::Type;
    const auto* sprites = project_settings.type() == Type::Object ? project_settings.find("sprites") : nullptr;
    const auto* given = sprites != nullptr && sprites->type() == Type::Object ? sprites->find("new_pictures") : nullptr;
    if (given == nullptr || given->is_null()) return {};
    std::string why;
    SpriteImport table;
    if (given->type() != Type::Object) why = "an object of a texture's import settings is expected";
    else {
        for (const auto& [key, value] : given->as_object()) {
            if (key == texture_keys::sprites) why = "sprites are cut out of one picture and cannot be given to all";
            else if (std::ranges::find(texture_keys::fields, std::string_view(key)) == std::end(texture_keys::fields)) why = "a texture has no import setting " + key;
            if (!why.empty()) break;
        }
        if (why.empty() && texture_settings_read(*given, why)) (void)parse_sprite_import(*given, kMaxImageSide, kMaxImageSide, table, why);
    }
    if (why.empty()) return *given;
    error = "settings.sprites.new_pictures: " + why;
    return {};
}

bool takes_new_picture_settings(std::string_view path) { return sprite_picture(path) && detect_role(path) == TextureRole::Color && sprite_name_ok(file_stem(path)); }

bool validate_texture_setting(const Database& db, const AssetRecord& record, std::string_view field, const core::json::Value& next, std::string& error) {
    using core::json::Type;
    if (std::ranges::find(texture_keys::fields, field) == std::end(texture_keys::fields)) {
        error = "a texture has no import setting " + std::string(field);
        return false;
    }
    const auto* edited = next.find(field);
    if (!edited) { error = "the texture setting has no value"; return false; }
    // A bad stored key must not block a repair of another key.
    core::json::Value settings(core::json::Object{{std::string(field), *edited}});
    if (!texture_settings_read(settings, error)) return false;

    if (field == texture_keys::mip_fade || field == texture_keys::mip_fade_start || field == texture_keys::mip_fade_end) {
        for (const char* key : {texture_keys::mip_fade, texture_keys::mip_fade_start, texture_keys::mip_fade_end}) {
            const auto* v = next.find(key);
            if (field == key || !v) continue;
            MipSettings other;
            std::string ignored;
            if (!parse_mip_settings(core::json::Value(core::json::Object{{key, *v}}), other, ignored)) return true;
            settings.set(key, *v);
        }
        MipSettings mips;
        return parse_mip_settings(settings, mips, error);
    }

    // Changing the mode activates its dependent keys. Other edits check just their own value.
    if (field == texture_keys::sprite_mode) settings = next;
    else if (field == texture_keys::pivot || field == texture_keys::border) settings.set(texture_keys::sprite_mode, "single");
    else if (field == texture_keys::sprites || field == texture_keys::pixels_per_unit || field == texture_keys::alpha_dilate)
        settings.set(texture_keys::sprite_mode, "multiple");
    else return true;

    const auto side = [&](std::string_view key) {
        const auto* v = record.metadata.find(key);
        return v && v->type() == Type::Int && v->as_int() > 0 && v->as_int() <= kMaxImageSide ? static_cast<std::uint32_t>(v->as_int()) : 0u;
    };
    auto width = side("width"), height = side("height");
    if (sprite_mode_of(&settings) != SpriteMode::None && (!record.imported || !width || !height)) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(db.checked_file(record.path), bytes)) { error = "cannot read " + record.path; return false; }
        ImageHeader header;
        if (read_image_header(bytes, header)) {
            width = header.width;
            height = header.height;
        } else {
            Image image;
            if (!decode_image(bytes, image, error)) return false;
            width = image.width;
            height = image.height;
        }
    }
    SpriteImport sprites;
    return parse_sprite_import(settings, width, height, sprites, error, file_stem(record.path));
}

void observe_pixel_files(std::string_view relative, std::span<const PixelFile> files, ImportOutput& out) {
    const std::string below(platform::parent_path(relative));
    for (const PixelFile& f : files) {
        const std::string rel = below.empty() ? f.file : below + "/" + f.file;
        out.dependencies.push_back(rel);
        out.dependency_hashes.push_back({rel, f.content ? DependencyObservation::Mode::Content : DependencyObservation::Mode::Presence, f.present, f.hash});
    }
}

bool decode_texture_pixels(const std::string& file, std::span<const std::uint8_t> bytes, const PixelSettings& settings, Image& out, std::string& error, std::vector<PixelFile>* files) {
    if (is_texture_set_path(file)) return read_set_mask(file, bytes, out, error, files);
    return decode_image(bytes, out, error) && finish_pixels(file, settings, out, error, files);
}

bool read_texture_pixels(const Database& db, std::string_view path, Image& out, std::string& error) {
    const std::string file = db.checked_file(path);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + std::string(path); return false; }
    PixelSettings settings;
    const auto manifest = db.manifest_snapshot();
    std::string ignored;
    if (const ManifestEntry* entry = manifest->find_path(path)) (void)parse_pixel_settings(path, entry->settings, settings, ignored);
    return decode_texture_pixels(file, bytes, settings, out, error);
}

core::Sha256 pixels_hash(const Image& image) {
    core::Sha256Stream s;
    s.update("jage-pixels 1 " + std::to_string(image.width) + " " + std::to_string(image.height) + " " + std::to_string(static_cast<int>(image.format)) + "\n");
    s.update(std::span<const std::uint8_t>(image.pixels));
    return s.finish();
}
core::Sha256 pixels_hash(const AssetRecord& record) {
    const core::json::Value* noted = record.metadata.type() == core::json::Type::Object ? record.metadata.find("pixels") : nullptr;
    core::Sha256 out;
    if (noted == nullptr || noted->type() != core::json::Type::String || noted->as_string().size() != out.bytes.size() * 2) return record.content_hash;
    for (std::size_t i = 0; i < out.bytes.size(); ++i) {
        const char* at = noted->as_string().data() + i * 2;
        if (const auto r = std::from_chars(at, at + 2, out.bytes[i], 16); r.ec != std::errc{} || r.ptr != at + 2) return record.content_hash;
    }
    return out;
}

bool read_texture_image(const Database& db, AssetId id, Image& out, TextureRole& role) {
    const auto r = db.find(id);
    std::vector<std::uint8_t> bytes;
    if (r != nullptr && r->imported && r->kind == Kind::Texture && !r->intermediate_files.empty() && platform::read_file(platform::join(r->intermediate_dir, r->intermediate_files.front()), bytes) && deserialize_image(bytes, out, role)) {
        if (const core::json::Value* ch = r->metadata.find("channels"); ch != nullptr && ch->type() == core::json::Type::Int && ch->as_int() >= 1 && ch->as_int() <= 4)
            out.channels = static_cast<std::uint8_t>(ch->as_int());
        return true;
    }
    role = r != nullptr ? detect_role(r->path) : TextureRole::Color;
    out = placeholder_image(role);
    return false;
}

namespace {
// The settings' version, a bit for a name that an earlier importer took for colour, and one for settings that it did not know: they take the path as well.
std::uint32_t named_texture_key_version(const core::json::Value* settings, std::string_view path) noexcept {
    constexpr std::uint32_t kNamedRole = 1u << 28, kOtherFiles = 1u << 27;
    static_assert(kSpriteTableVersion < kOtherFiles);
    const auto* role = settings ? settings->find(texture_keys::role) : nullptr;
    TextureRole given{};
    const bool own_role = sprite_mode_of(settings) != SpriteMode::None || (role && role->type() == core::json::Type::String && parse_role(role->as_string(), given));
    return texture_key_version(settings) | (!own_role && texture_name_was_color(path) ? kNamedRole : 0u) | (settings && (settings->find(texture_keys::alpha_map) || settings->find(texture_keys::normal_green)) ? kOtherFiles : 0u);
}
}  // namespace

void register_texture_importer() {
    Importer texture{"texture", {".png", ".jpg", ".jpeg", ".tga", ".hdr", ".exr", ".tif", ".tiff", ".bmp"}, kTextureImporterVersion, Kind::Texture, &import_texture};
    texture.key_version = &named_texture_key_version;
    register_importer(std::move(texture));
}

}  // namespace jage::assets
