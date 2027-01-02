// The .vox importer and the vox-info and vox-export commands (manual chapter 10, "Voxel models").
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/vox.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

constexpr std::string_view kFolderSettings = "vox.settings.json";

std::string stem_of(std::string_view relative) {
    const std::size_t slash = relative.find_last_of('/');
    std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);
    const std::size_t dot = name.find_last_of('.');
    if (dot != std::string_view::npos && dot > 0) name = name.substr(0, dot);
    return std::string(name);
}

// The settings files that can apply to a file: one per folder from the assets folder down to the file's, present or not.
std::vector<std::string> settings_candidates(std::string_view relative) {
    std::vector<std::string> out{std::string(kFolderSettings)};
    for (std::size_t at = relative.find('/'); at != std::string_view::npos; at = relative.find('/', at + 1)) out.push_back(std::string(relative.substr(0, at)) + "/" + std::string(kFolderSettings));
    return out;
}

// The defaults of the folders from the assets folder down to the file's, nearer ones over farther ones, then the asset's own settings.
// Every candidate file is a dependency, present or not, so creating or editing one imports the model again.
bool resolve_settings(const ImportInput& in, VoxSettings& out, std::vector<std::string>& dependencies, std::vector<DependencyObservation>& observations, std::string& error) {
    Value merged{core::json::Object{}};
    const std::string_view relative = in.relative;
    const std::string root = in.path.size() >= relative.size() ? in.path.substr(0, in.path.size() - relative.size()) : std::string();
    for (const std::string& rel : settings_candidates(relative)) {
        dependencies.push_back(rel);
        std::string text;
        if (!platform::read_text(platform::join(root, rel), text)) {
            observations.push_back(DependencyObservation{rel, DependencyObservation::Mode::Content, false, {}});
            continue;
        }
        observations.push_back(DependencyObservation{rel, DependencyObservation::Mode::Content, true, core::sha256(text)});
        Value v;
        core::json::ParseError perr;
        if (!core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) { error = rel + ": " + (perr.message.empty() ? std::string("not a JSON object") : "malformed JSON: " + perr.message); return false; }
        for (const auto& [k, x] : v.as_object()) merged.set(k, x);
    }
    if (in.settings != nullptr && in.settings->type() == core::json::Type::Object) for (const auto& [k, x] : in.settings->as_object()) merged.set(k, x);
    return parse_vox_settings(merged, out, error);
}

void add_subassets(const Model& m, ImportOutput& out) {
    for (const MeshData& md : m.meshes) out.subassets.push_back("mesh:" + md.name);
    for (const MaterialData& md : m.materials) out.subassets.push_back("material:" + md.name);
}

void import_vox(const ImportInput& in, ImportOutput& out) {
    VoxSettings settings;
    std::string error;
    if (!resolve_settings(in, settings, out.dependencies, out.dependency_hashes, error)) { out.error = error; return; }
    VoxFile file;
    if (!load_vox(in.bytes, file, error)) { out.error = error; return; }
    Model model;
    if (!build_vox_model(file, settings, stem_of(in.relative), model, error)) { out.error = error; return; }
    std::vector<std::uint8_t> bytes;
    if (!serialize_model_checked(model, bytes, error)) { out.error = error; return; }
    if (const std::string target = platform::join(in.intermediate_dir, "model.bin"); !platform::write_file(target, bytes)) { out.error = "cannot write the intermediate: " + platform::write_failure(target); return; }
    out.kind = Kind::Model;
    out.files = {"model.bin"};
    add_subassets(model, out);
    out.metadata = vox_summary(file, settings, model);
}

// ---- commands ---------------------------------------------------------------------------------------------------

struct Request {
    std::string_view file, out;
    VoxSettings settings;
};
bool number(std::string_view text, double& v) {
    const std::string s(text);
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return !s.empty() && end == s.c_str() + s.size();
}
// The command line as the importer's settings: the same ranges, the same refusals.
bool parse_request(std::span<const std::string_view> args, std::string_view out_flag, Request& r, std::string& error) {
    Value given{core::json::Object{}};
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        double v = 0;
        const auto value = [&] { return i + 1 < args.size() && number(args[++i], v); };
        if (!out_flag.empty() && a == out_flag && i + 1 < args.size()) r.out = args[++i];
        else if (a == "--voxel-size") { if (!value()) return false; given.set("voxel_size", Value(v)); }
        else if (a == "--emissive-strength") { if (!value()) return false; given.set("emissive_strength", Value(v)); }
        else if (a == "--ao-strength") { if (!value()) return false; given.set("ao_strength", Value(v)); }
        else if (a == "--bounds-padding") { if (!value()) return false; given.set("bounds_padding", Value(v)); }
        else if (a == "--lods") { if (!value()) return false; given.set("lods", v >= 1 && v <= 3 && v == std::floor(v) ? Value(static_cast<std::int64_t>(v)) : Value(v)); }
        else if (a == "--no-ao") given.set("ao", Value(false));
        else if (a == "--greedy") given.set("greedy", Value(true));
        else if (a == "--emissive-from-alpha") given.set("emissive_from_alpha", Value(true));
        else if (r.file.empty() && !a.starts_with("--")) r.file = a;
        else return false;
    }
    if (r.file.empty() || (!out_flag.empty() && r.out.empty())) return false;
    return parse_vox_settings(given, r.settings, error);
}
bool load_request(const Request& r, VoxFile& file, Model& model) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(r.file, bytes)) { core::emit(core::Severity::Error, "assets", "cannot read " + std::string(r.file)); return false; }
    std::string error;
    if (!load_vox(bytes, file, error)) { core::emit(core::Severity::Error, "assets", std::string(r.file) + ": " + error); return false; }
    const std::string name = stem_of(r.file);
    if (!build_vox_model(file, r.settings, name, model, error)) { core::emit(core::Severity::Error, "assets", std::string(r.file) + ": " + error); return false; }
    return true;
}

int cmd_vox_info(std::span<const std::string_view> args) {
    Request r;
    std::string error;
    if (!parse_request(args, {}, r, error)) {
        if (!error.empty()) core::emit(core::Severity::Error, "assets", error);
        std::printf("usage: jage vox-info <file.vox> [--voxel-size <m>] [--no-ao] [--greedy] [--lods <1-3>] [--emissive-from-alpha] [--emissive-strength <factor>] [--ao-strength <0-1>] [--bounds-padding <voxels>]\n");
        return 2;
    }
    VoxFile file;
    Model model;
    if (!load_request(r, file, model)) return 1;
    std::printf("%s\n", core::json::write(vox_summary(file, r.settings, model)).c_str());
    for (const MeshData& md : model.meshes) {
        std::size_t vertices = 0, triangles = 0;
        for (const MeshPrimitive& p : md.primitives) { vertices += p.positions.size(); triangles += p.indices.size() / 3; }
        std::printf("  mesh %s: %zu vertices %zu triangles %zu primitives\n", md.name.c_str(), vertices, triangles, md.primitives.size());
    }
    for (const NodeData& n : model.nodes) std::printf("  node %s parent %d mesh %d translation %.4f %.4f %.4f\n", n.name.c_str(), n.parent, n.mesh, static_cast<double>(n.translation.x), static_cast<double>(n.translation.y), static_cast<double>(n.translation.z));
    return 0;
}

int cmd_vox_export(std::span<const std::string_view> args) {
    Request r;
    std::string error;
    if (!parse_request(args, "--out", r, error)) {
        if (!error.empty()) core::emit(core::Severity::Error, "assets", error);
        std::printf("usage: jage vox-export <file.vox> --out <file.glb|file.fbx> [--voxel-size <m>] [--no-ao] [--greedy] [--lods <1-3>] [--emissive-from-alpha] [--emissive-strength <factor>] [--ao-strength <0-1>] [--bounds-padding <voxels>]\n");
        return 2;
    }
    const bool glb = r.out.ends_with(".glb"), fbx = r.out.ends_with(".fbx");
    if (!glb && !fbx) { core::emit(core::Severity::Error, "assets", "the output must end in .glb or .fbx: " + std::string(r.out)); return 2; }
    VoxFile file;
    Model model;
    if (!load_request(r, file, model)) return 1;
    const std::vector<std::uint8_t> bytes = glb ? save_glb(model) : save_fbx(model);
    if (bytes.empty()) { core::emit(core::Severity::Error, "assets", "cannot export " + std::string(r.file) + ": the model is inconsistent"); return 1; }
    if (!platform::write_file(r.out, bytes)) { core::emit(core::Severity::Error, "assets", "cannot write " + std::string(r.out) + ": " + platform::write_failure(r.out)); return 1; }
    std::printf("wrote %s: %zu bytes\n%s\n", std::string(r.out).c_str(), bytes.size(), core::json::write(vox_summary(file, r.settings, model)).c_str());
    return 0;
}

}  // namespace

void register_vox_importer() {
    register_importer(Importer{"vox", {".vox"}, 2, Kind::Model, &import_vox, &settings_candidates, true, {std::string(kFolderSettings)}});
}

}  // namespace jage::assets

JAGE_COMMAND("vox-info", "assets", "print the models, meshes and nodes a MagicaVoxel .vox file imports as", "<file.vox> [--voxel-size <m>] [--no-ao] [--greedy] [--lods <1-3>] [--emissive-from-alpha] [--emissive-strength <factor>] [--ao-strength <0-1>] [--bounds-padding <voxels>]", &jage::assets::cmd_vox_info, None,
             {.values = "voxel-size lods emissive-strength ao-strength bounds-padding",
              .flags = "no-ao greedy emissive-from-alpha",
              .first = 1});
JAGE_COMMAND("vox-export", "assets", "write a MagicaVoxel .vox file's import as a glTF 2.0 binary (.glb) or a binary FBX 7.4 (.fbx)", "<file.vox> --out <file.glb|file.fbx> [--voxel-size <m>] [--no-ao] [--greedy] [--lods <1-3>] [--emissive-from-alpha] [--emissive-strength <factor>] [--ao-strength <0-1>] [--bounds-padding <voxels>]", &jage::assets::cmd_vox_export, None,
             {.values = "voxel-size lods emissive-strength ao-strength bounds-padding",
              .paths = "out",
              .flags = "no-ao greedy emissive-from-alpha",
              .first = 1});
