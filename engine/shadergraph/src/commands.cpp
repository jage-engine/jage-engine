// source: own, manual 21 "CLI"

// CLI twin of the shader graph commands: `jage shadergraph generate|check|nodes|describe` (manual chapter 21).
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/tools.hpp"

namespace jage::shadergraph {
namespace {

int cmd_shadergraph(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::fputs(core::usage_text(*core::find_command("shadergraph")).c_str(), stdout);
        return 2;
    }
    const std::string_view sub = args[0];
    if (sub == "nodes") {
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i) if (args[i] == "--json") json = true;
        if (json) { std::printf("%s", core::json::write(library_json()).c_str()); return 0; }
        for (const NodeKind& k : node_kinds()) std::printf("%-34s %-22s %s\n", std::string(k.name).c_str(), std::string(k.category).c_str(), std::string(k.doc).c_str());
        std::printf("%zu node kinds, %zu node functions\n", node_kinds().size(), node_functions().size());
        return 0;
    }
    if (args.size() < 2) { std::printf("jage shadergraph %s needs a graph\n", std::string(sub).c_str()); return 2; }
    const std::string input(args[1]);
    std::string out, target = "metal", profile;
    GenerateOptions options;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
        else if (args[i] == "--target" && i + 1 < args.size()) target = std::string(args[++i]);
        else if (args[i] == "--profile" && i + 1 < args.size()) profile = std::string(args[++i]);
        else if (args[i] == "--domain" && i + 1 < args.size()) {
            const std::string_view d = args[++i];
            if (d == "mesh") options.domain = ShaderDomain::Mesh;
            else if (d == "terrain") options.domain = ShaderDomain::Terrain;
            else if (d == "terrain-holes") options.domain = ShaderDomain::TerrainHoles;
            else if (d == "vegetation") options.domain = ShaderDomain::Vegetation;
            else { std::printf("--domain takes mesh, terrain, terrain-holes or vegetation\n"); return 2; }
        } else if (args[i] == "--keyword" && i + 1 < args.size()) {
            const std::string kv(args[++i]);
            const std::size_t eq = kv.find('=');
            if (eq == std::string::npos) { std::printf("--keyword REF=VALUE\n"); return 2; }
            options.keywords[kv.substr(0, eq)] = std::atoi(kv.c_str() + eq + 1);
        } else { std::printf("unknown argument %s\n", std::string(args[i]).c_str()); return 2; }
    }
    const std::string root(platform::parent_path(input));
    options.resolve_subgraph = folder_subgraph_resolver(root, {});
    options.resolve_include = folder_include_resolver(root, {});
    options.label = std::string(platform::file_name(input));
    std::string error;
    Graph g;
    if (!load_graph(input, g, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (sub == "describe") { std::printf("%s", core::json::write(describe(g, options)).c_str()); return 0; }
    const GeneratedShader gen = generate(g, options);
    for (const std::string& e : gen.errors) std::printf("error: %s\n", e.c_str());
    for (const std::string& u : gen.unsupported) std::printf("unsupported node: %s\n", u.c_str());
    for (const std::string& i : gen.issues) std::printf("issue: %s\n", i.c_str());
    if (!gen.ok) return 1;
    if (sub == "generate") {
        if (out.empty()) { std::printf("%s", gen.source.c_str()); return 0; }
        if (!platform::write_text(out, gen.source)) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        std::printf("wrote %s (%zu bytes, %u property slots)\n", out.c_str(), gen.source.size(), gen.block_slots);
        return 0;
    }
    if (sub == "check") {
        std::string shared;
        for (const Property& property : g.properties) if (property.declaration == Declaration::PerMaterial)
            shared += " " + property.reference;
        if (!shared.empty()) std::printf("warning: per_material properties%s ignore SetPropertyBlock. Only hybrid_per_instance properties take blocks.\n", shared.c_str());
        std::string path, report;
        if (!write_generated(gen, path, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!compile_generated(path, target, profile, report, error, options.domain)) { std::printf("%s\n%s\n", path.c_str(), error.c_str()); return 1; }
        std::printf("%s\n%s", path.c_str(), report.c_str());
        if (options.domain == ShaderDomain::Mesh || options.domain == ShaderDomain::Vegetation)
            std::printf("shadow: %s\n", gen.shadow_frame.empty() ? "rests until its caster moves" : ("drawn again in every frame: " + gen.shadow_frame).c_str());
        return 0;
    }
    std::printf("unknown sub-command %s\n", std::string(sub).c_str());
    return 2;
}

}  // namespace

void link_shadergraph_commands() noexcept {}

}  // namespace jage::shadergraph

JAGE_COMMAND("shadergraph", "shadergraph", "generate and compile a graph's Slang, describe a graph, list the node library", "generate <graph> [--out <file.slang>] [--domain mesh|terrain|terrain-holes|vegetation] [--keyword REF=VALUE]... | "
             "check <graph> [--target metal|spirv|dxil|metal-spirv] [--profile <name>] [--domain mesh|terrain|terrain-holes|vegetation] [--keyword REF=VALUE]... | describe <graph> [--domain mesh|terrain|terrain-holes|vegetation] [--keyword REF=VALUE]... | nodes [--json]", &jage::shadergraph::cmd_shadergraph, None,
             {.values = "domain keyword target profile", .paths = "out", .flags = "json", .first = 1});
