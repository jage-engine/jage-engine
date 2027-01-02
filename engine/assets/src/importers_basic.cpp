// Importers for documents and sources: JSON is validated and copied; C++ and C# sources are listed.
#include <algorithm>
#include <cstddef>
#include <mutex>
#include <span>

#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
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

constexpr std::string_view kDepthWarning =
    "camera-depth-order: raw camera depth runs from 1 to 0 on reversed targets and 0 to 1 on OpenGL ES. "
    "Compare eye distances or use the camera_depth.slang helpers. Shader graph depth nodes keep near 0 and far 1.";

char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool suffix(std::string_view path, std::string_view ext) {
    return path.size() >= ext.size() && std::equal(ext.begin(), ext.end(), path.end() - static_cast<std::ptrdiff_t>(ext.size()),
                                                 [](char a, char b) { return a == lower_ascii(b); });
}

bool shader_source(std::string_view path) { return suffix(path, ".slang") || suffix(path, ".hlsl"); }
bool graph_source(std::string_view path) { return suffix(path, ".shadergraph.json") || suffix(path, ".shadersubgraph.json") || suffix(path, ".graph"); }

// Look for a raw depth comparison in one statement, excluding comments and strings.
bool compares_camera_depth(std::string_view source) {
    std::string statement;
    const auto compares = [&] {
        if (statement.find_first_of("<>") == std::string::npos && !statement.contains("==") && !statement.contains("!=") &&
            !statement.contains("min(") && !statement.contains("max(") && !statement.contains("step(")) return false;
        for (const auto* name : {"rawdepth", "devicedepth", "cameradepth", "depthbuffer", "position.z", "positioncs.z", "pos.z", "clip.z", "ndc.z"})
            if (statement.contains(name)) return true;
        return statement.contains("depth.load(") || statement.contains("depth.sample");
    };
    for (std::size_t i = 0; i < source.size(); ++i) {
        const char c = source[i];
        if (c == '<' && (statement.ends_with("texture2d") || statement.ends_with("texture2darray") ||
                         statement.ends_with("texture2dms") || statement.ends_with("texture2dmsarray"))) {
            const auto end = source.find_first_of("><;{}", i + 1);
            if (end != std::string_view::npos && source[end] == '>') { i = end; continue; }
        }
        if (c == '/' && i + 1 < source.size() && (source[i + 1] == '/' || source[i + 1] == '*')) {
            const bool block = source[i + 1] == '*';
            i = source.find(block ? "*/" : "\n", i + 2);
            if (i == std::string_view::npos) break;
            if (block) ++i;
        } else if (c == '"') {
            while (++i < source.size() && source[i] != '"') if (source[i] == '\\' && i + 1 < source.size()) ++i;
        } else if (c == ';' || c == '{' || c == '}') {
            if (compares()) return true;
            statement.clear();
        } else if (c != '_' && c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            statement += lower_ascii(c);
        }
    }
    return compares();
}

bool graph_compares_depth(const core::json::Value& v) {
    using core::json::Type;
    if (v.type() == Type::Array) {
        for (const auto& child : v.as_array()) if (graph_compares_depth(child)) return true;
    } else if (v.type() == Type::Object) {
        for (const auto& [key, child] : v.as_object()) {
            if (key == "body" && child.type() == Type::String && compares_camera_depth(child.as_string())) return true;
            if (graph_compares_depth(child)) return true;
        }
    }
    return false;
}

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
    if (!platform::write_file(file, in.bytes)) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Document;
    out.files = {"document.json"};
    core::json::Object meta;
    if (const core::json::Value* t = v.find("type")) meta.emplace_back("type", *t);
    if (const MaterialFileCheck check = is_material_path(in.relative) ? registered_material_file_check() : nullptr; check != nullptr) check(v, in, out);
    if (graph_source(in.relative) && graph_compares_depth(v)) out.warnings.emplace_back(kDepthWarning);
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
    if (shader_source(in.relative) && !in.bytes.empty() && compares_camera_depth({reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size()})) {
        out.warnings.emplace_back(kDepthWarning);
        keep_warnings(meta, out);
    }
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

namespace {
std::vector<std::string>& basic_endings() {
    static std::vector<std::string> endings;
    return endings;
}
}  // namespace
void register_basic_importers() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::size_t first = importers().size();
        Importer document{"document", {".json", ".jage", ".scene", ".prefab", ".material", ".graph"}, 1, Kind::Document, &import_document};
        document.path_key_version = [](std::string_view path) { return is_material_path(path) ? material_file_check_version() : graph_source(path) ? 1u : 0u; };
        register_importer(std::move(document));
        Importer source{"source", {".cpp", ".hpp", ".h", ".cs", ".slang", ".hlsl"}, 1, Kind::Source, &import_source};
        source.path_key_version = [](std::string_view path) { return shader_source(path) ? 1u : 0u; };
        register_importer(std::move(source));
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
        const std::span<const Importer> own = importers().subspan(first);
        for (const Importer& i : own) basic_endings().insert(basic_endings().end(), i.extensions.begin(), i.extensions.end());
    });
}
bool engine_reads_ending(std::string_view ending) {
    // the engine's own files of a project: to the importers they are all .json, and what reads them asks for the whole ending
    static constexpr std::string_view kOwn[] = {
        ".actions.json", ".animgraph.json", ".avatar.json", ".avatarmask.json", ".bank.json", ".clip.json", ".cloth.json", ".diffusion.json", ".effectchain.json", ".graph.json", ".layers.json",
        ".lock.json", ".manifest.json", ".material.json", ".mixer.json", ".movemod.json", ".music.json", ".network.json", ".panel.json", ".particles.json", ".physicsmaterial.json", ".posedb.json",
        ".profile.json", ".provenance.json", ".ragdoll.json", ".rendertexture.json", ".sequence.json", ".settings.json", ".shadergraph.json", ".shadersubgraph.json", ".skybox.json",
        ".soundgroup.json", ".spriteatlas.json", ".surfacetable.json", ".textureset.json", ".vfxgraph.json", ".vfxsubgraph.json", ".volume.json", ".waykind.json"};
    register_basic_importers();
    return std::ranges::find(basic_endings(), ending) != basic_endings().end() || std::ranges::find(kOwn, ending) != std::end(kOwn);
}

namespace { [[maybe_unused]] const bool g_packages_ask = (set_ending_check(&engine_reads_ending), true); }

}  // namespace jage::assets
