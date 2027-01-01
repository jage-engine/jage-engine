// Importers for documents and sources: JSON is validated and copied; C++ and C# sources are listed.
#include <mutex>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
void register_texture_importer();
void register_texture_set_importer();
void register_model_importer();
void register_audio_importer();
void register_font_importer();
void register_vector_importer();
void register_vox_importer();
void register_light_profile_importer();
namespace {

void keep_warnings(core::json::Object& meta, const ImportOutput& out) {
    if (out.warnings.empty()) return;
    core::json::Array w;
    for (const std::string& x : out.warnings) w.emplace_back(x);
    meta.emplace_back("warnings", core::json::Value(std::move(w)));
}

void import_document(const ImportInput& in, ImportOutput& out) {
    core::json::Value v;
    core::json::ParseError err;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size()), v, err)) { out.error = "malformed JSON: " + err.message; return; }
    // a sprite atlas document is checked here and names its array texture
    if (is_sprite_atlas_path(in.relative)) {
        SpriteAtlasDocument atlas;
        std::string error;
        if (!parse_sprite_atlas(std::string_view(reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size()), atlas, error)) { out.error = error; return; }
        out.subassets = {"layers"};
    }
    const std::string file = platform::join(in.intermediate_dir, "document.json");
    if (!platform::write_file(file, in.bytes)) { out.error = "cannot write the intermediate"; return; }
    out.kind = Kind::Document;
    out.files = {"document.json"};
    core::json::Object meta;
    if (const core::json::Value* t = v.find("type")) meta.emplace_back("type", *t);
    if (const MaterialFileCheck check = is_material_path(in.relative) ? registered_material_file_check() : nullptr; check != nullptr) check(v, in, out);
    keep_warnings(meta, out);
    out.metadata = core::json::Value(std::move(meta));
}

void import_source(const ImportInput& in, ImportOutput& out) {
    out.kind = Kind::Source;
    core::json::Object meta;
    meta.emplace_back("bytes", core::json::Value(static_cast<std::int64_t>(in.bytes.size())));
    std::size_t lines = 0;
    for (const std::uint8_t c : in.bytes) if (c == '\n') ++lines;
    meta.emplace_back("lines", core::json::Value(static_cast<std::int64_t>(lines)));
    out.metadata = core::json::Value(std::move(meta));
}

// The buffer beside a .gltf and the material library beside an .obj: opaque data the model import reads; the watcher tracks it so a change re-imports the model.
void import_buffer(const ImportInput& in, ImportOutput& out) {
    out.kind = Kind::Other;
    core::json::Object meta;
    meta.emplace_back("bytes", core::json::Value(static_cast<std::int64_t>(in.bytes.size())));
    if (const UiTextCheck check = is_ui_text_path(in.relative) ? registered_ui_text_check() : nullptr; check != nullptr) check(in, out);
    keep_warnings(meta, out);
    out.metadata = core::json::Value(std::move(meta));
}

}  // namespace

void register_basic_importers() {
    static std::once_flag once;
    std::call_once(once, [] {
        Importer document{"document", {".json", ".jage", ".scene", ".prefab", ".material", ".graph"}, 1, Kind::Document, &import_document};
        document.path_key_version = [](std::string_view path) { return is_material_path(path) ? material_file_check_version() : 0u; };
        register_importer(std::move(document));
        register_importer(Importer{"source", {".cpp", ".hpp", ".h", ".cs", ".slang", ".hlsl"}, 1, Kind::Source, &import_source});
        register_importer(Importer{"buffer", {".bin", ".mtl"}, 1, Kind::Other, &import_buffer});
        // raw data a game reads whole (Unity's TextAsset files), UI stylesheets and markup: tracked like buffers
        const auto ui_text = [](Importer importer) {
            importer.path_key_version = [](std::string_view path) { return is_ui_text_path(path) ? ui_text_check_version() : 0u; };
            register_importer(std::move(importer));
        };
        ui_text(Importer{"data", {".bytes", ".txt", ".csv", ".xml", ".yaml"}, 1, Kind::Other, &import_buffer});
        ui_text(Importer{"stylesheet", {".uss"}, 1, Kind::Other, &import_buffer});
        ui_text(Importer{"markup", {".uxml"}, 1, Kind::Other, &import_buffer});
        // every other extension: the bytes a game reads whole (importer_for falls back to it)
        register_importer(Importer{"raw", {}, 1, Kind::Other, &import_buffer});
        register_texture_importer();
        register_texture_set_importer();
        register_model_importer();
        register_audio_importer();
        register_font_importer();
        register_vector_importer();
        register_vox_importer();
        register_light_profile_importer();
    });
}

}  // namespace jage::assets
