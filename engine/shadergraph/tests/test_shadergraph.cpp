// Shader graph tests (manual chapter 21): document, generator, editing, material schema, low profile, CLI.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

namespace sg = jage::shadergraph;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {
const std::vector<std::string> kGraphs = {"panel", "flash", "glass"};
std::string graph_file(const std::string& name) { return p::join(JAGE_GRAPH_FIXTURES, name + ".shadergraph.json"); }
sg::Graph load(const std::string& name) {
    sg::Graph g;
    std::string error;
    JAGE_CHECK(sg::load_graph(graph_file(name), g, error));
    if (!error.empty()) std::printf("    %s: %s\n", name.c_str(), error.c_str());
    return g;
}
json::Value num(float f) { return sg::float_value(f); }
// A sweep's combination `at` of axes `sizes` compiles always, under a sanitizer on the diagonal only (manual 21, "Tests").
bool swept(std::initializer_list<std::size_t> at, std::initializer_list<std::size_t> sizes) {
    if (!jage::test::sanitized()) return true;
    std::size_t n = 0;
    for (const std::size_t s : sizes) n = std::max(n, s);
    for (std::size_t i = 0; i < n; ++i) {
        bool hit = true;
        for (auto a = at.begin(), s = sizes.begin(); a != at.end() && s != sizes.end(); ++a, ++s) hit = hit && i % *s == *a;
        if (hit) return true;
    }
    return false;
}
// The shader targets this program has a compiler for, all but dxil on every desktop host
std::vector<std::string> targets_built_here() {
    std::vector<std::string> out;
    for (const jage::shaders::TargetInfo& t : jage::shaders::targets())
        if (std::string why; jage::shaders::target_compiles(t.target, why)) out.emplace_back(t.name);
    return out;
}
// One entry point of a generated shader, where the whole set (compile_generated) would only take its time
bool entry_compiles(const std::string& path, const char* entry, bool vertex, const std::string& target, sg::ShaderDomain domain = sg::ShaderDomain::Mesh, bool warnings = false) {
    jage::shaders::CompileRequest req;
    if (!jage::shaders::parse_target(target, req.target)) return false;
    req.source_path = path;
    req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
    req.entry = entry;
    req.stage = vertex ? jage::shaders::Stage::Vertex : jage::shaders::Stage::Fragment;
    if (sg::is_terrain_domain(domain)) req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
    req.disabled_warnings = sg::generated_disabled_warnings();
    const jage::shaders::CompileResult r = jage::shaders::compile(req);
    const bool good = r.ok && (warnings || r.diagnostics.empty());
    if (!good) std::printf("    %s %s: %s\n", target.c_str(), entry, r.diagnostics.c_str());
    return good;
}
}  // namespace

// The sanitizer builds' sweeps compile each value of every axis at least once, and only as many combinations as the longest axis
JAGE_TEST(shadergraph, a_sanitizer_sweep_still_compiles_every_value_of_each_axis) {
    const std::vector<std::vector<std::size_t>> kSweeps = {{3, 2}, {2, 2}, {2, 3, 2}, {2, 4, 2}, {3, 2}, {4, 2}, {3, 2, 4}, {2, 6}, {9, 2}};
    for (const std::vector<std::size_t>& sizes : kSweeps) {
        std::vector<std::vector<bool>> seen;
        for (const std::size_t n : sizes) seen.emplace_back(n, false);
        std::size_t combinations = 1, compiled = 0, longest = 0;
        for (const std::size_t n : sizes) { combinations *= n; longest = std::max(longest, n); }
        for (std::size_t k = 0; k < combinations; ++k) {
            std::vector<std::size_t> at;
            for (std::size_t rest = k, a = 0; a < sizes.size(); rest /= sizes[a], ++a) at.push_back(rest % sizes[a]);
            const bool hit = sizes.size() == 2 ? swept({at[0], at[1]}, {sizes[0], sizes[1]}) : swept({at[0], at[1], at[2]}, {sizes[0], sizes[1], sizes[2]});
            if (!hit) continue;
            ++compiled;
            for (std::size_t a = 0; a < sizes.size(); ++a) seen[a][at[a]] = true;
        }
        for (const std::vector<bool>& axis : seen) JAGE_CHECK(std::all_of(axis.begin(), axis.end(), [](bool b) { return b; }));
        JAGE_CHECK(compiled == (jage::test::sanitized() ? longest : combinations));
    }
    // the GLSL ES case keeps panel, which it compiles in every domain
    JAGE_CHECK(std::find(kGraphs.begin(), kGraphs.end(), "panel") != kGraphs.end());
}

// ---- the graph document -------------------------------------------------------------------------

JAGE_TEST(shadergraph, the_graph_document_is_canonical_and_round_trips) {
    for (const std::string& name : kGraphs) {
        const sg::Graph g = load(name);
        const std::string first = g.write();
        sg::Graph again;
        std::string error;
        json::Value v;
        json::ParseError perr;
        JAGE_CHECK(json::parse(first, v, perr) && again.from_json(v, error));
        JAGE_CHECK(again.write() == first);
        // node, edge and property order do not change the document
        sg::Graph shuffled = g;
        std::reverse(shuffled.nodes.begin(), shuffled.nodes.end());
        std::reverse(shuffled.edges.begin(), shuffled.edges.end());
        JAGE_CHECK(shuffled.write() == first);
    }
    // a broken reference is named
    sg::Graph g = sg::new_graph("broken", sg::TargetMaterial::Lit);
    g.edges.push_back(sg::Edge{"missing", 0, g.fragment_blocks.front(), 0});
    sg::Graph back;
    std::string error;
    JAGE_CHECK(!back.from_json(g.to_json(), error) && error.find("missing") != std::string::npos);
}

JAGE_TEST(shadergraph, numbers_beyond_the_range_of_the_cast_are_clamped_and_never_cast_out_of_range) {
    // the next id of a document: huge, negative and fractional values land inside [1, 2^53]
    for (const auto& [text, expected] : {std::pair<const char*, std::uint64_t>{"34444444444444444444", std::uint64_t{1} << 53}, {"1e300", std::uint64_t{1} << 53}, {"-3", 1}, {"0.5", 1}, {"7", 7}}) {
        sg::Graph g;
        json::Value v;
        json::ParseError perr;
        std::string error;
        JAGE_CHECK(json::parse(std::string(R"({"format":"jage-shadergraph","version":1,"next_id":)") + text + "}", v, perr) && g.from_json(v, error) && g.next_id == expected);
    }
}

// ---- the generator ------------------------------------------------------------------------------

JAGE_TEST(shadergraph, one_colour_moves_to_the_vertex_but_a_pixel_input_stays) {
    sg::Graph g = sg::new_graph("boxes", sg::TargetMaterial::Lit);
    std::string prop, node, error;
    JAGE_CHECK(sg::add_property(g, "color", "Tint", "_Tint", prop, error));
    json::Object ps;
    ps.emplace_back("property", json::Value(prop));
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(ps)), node, error));
    JAGE_CHECK(sg::connect(g, node, 0, g.fragment_blocks.front(), 0, error));
    for (const auto declaration : {sg::Declaration::PerMaterial, sg::Declaration::HybridPerInstance}) {
        g.properties.front().declaration = declaration;
        const auto shader = sg::generate(g, {});
        JAGE_CHECK(shader.ok && shader.source.find("SGFlatVaryings vsMain(") != std::string::npos);
        JAGE_CHECK(shader.source.find("_Tint = sg_slot(0)") != std::string::npos);
        JAGE_CHECK(shader.source.find("_Tint = v.tint;") != std::string::npos);
        JAGE_CHECK(shader.source.find("SGVaryings vsShadow(") != std::string::npos);
    }
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), node, error));
    JAGE_CHECK(sg::connect(g, node, 0, g.fragment_blocks.back(), 0, error));
    const auto shader = sg::generate(g, {});
    JAGE_CHECK(shader.ok && shader.source.find("SGVaryings vsMain(") != std::string::npos);
}

// Bug: a run-time switch chose between the two forms' lighting, so every Lit graph carried both and its forward stage took 6 to 15 times as long.
JAGE_TEST(shadergraph, a_lit_graphs_program_holds_the_lighting_of_its_own_form_alone) {
    namespace sh = jage::shaders;
    for (const bool flat : {true, false}) {
        sg::Graph g = sg::new_graph(flat ? "one-colour" : "pixel-colour", sg::TargetMaterial::Lit);
        std::string prop, node, path, error;
        JAGE_CHECK(sg::add_property(g, "color", "Tint", "_Tint", prop, error));
        JAGE_CHECK(sg::add_node(g, flat ? "Property" : "UV", 0, 0, json::Value(flat ? json::Object{{"property", json::Value(prop)}} : json::Object{}), node, error));
        JAGE_CHECK(sg::connect(g, node, 0, g.fragment_blocks.front(), 0, error));
        const auto shader = sg::generate(g, {});
        JAGE_CHECK(shader.ok && ((shader.requirements & sg::kFlatColour) != 0u) == flat && sg::write_generated(shader, path, error));
        sh::CompileRequest req;
        req.source_path = path;
        req.search_paths = {p::join(sh::engine_library_path(), "rhi"), p::join(sh::engine_library_path(), "renderer")};
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Metal;
        req.disabled_warnings = sg::generated_disabled_warnings();
        for (const char* entry : {"fsMain", "fsDepthNormals"}) {
            req.entry = entry;
            const auto result = sh::compile(req);
            if (!result.ok) std::printf("    %s: %s\n", entry, result.diagnostics.c_str());
            const std::string code(result.code.begin(), result.code.end());
            const auto holds = [&](const char* name) { return code.find(name) != std::string::npos; };
            const bool lights = req.entry == "fsMain", words = holds("sg_flat"), apart = holds("shade_suns_apart"), general = holds("shade_clustered_kept");
            std::printf("    %s %s: %zu bytes, flat words %d, suns apart %d, general %d\n", flat ? "one colour" : "pixel colour", entry, code.size(), words, apart, general);
            JAGE_CHECK(result.ok && words == flat && apart == (flat && lights) && general == (!flat && lights));
        }
    }
}

JAGE_TEST(shadergraph, generation_is_deterministic_and_reports_what_a_graph_reads) {
    for (const std::string& name : kGraphs) {
        const sg::Graph g = load(name);
        const sg::GeneratedShader a = sg::generate(g, {}), b = sg::generate(load(name), {});
        for (const std::string& e : a.errors) std::printf("    %s: %s\n", name.c_str(), e.c_str());
        JAGE_CHECK(a.ok && a.unsupported.empty() && a.source == b.source && a.hash == b.hash && a.hash != 0);
        JAGE_CHECK(a.source.find("import shadergraph;") != std::string::npos && a.source.find("SGSurface graph_surface(SGInputs inputs)") != std::string::npos);
        // no absolute paths, no timestamps: the source depends on the graph alone
        const jage::test::TempDir probe("shadergraph-path-check", false);
        JAGE_CHECK(a.source.find(p::parent_path(probe.path())) == std::string::npos);
        // texture properties take three slots (index and sampler, texel size, tiling and offset)
        for (const sg::PropertySlot& s : a.properties) if (s.type == sg::PropertyType::Texture2D) JAGE_CHECK(s.slots == 3);
        std::uint32_t slots = 0;
        for (const sg::PropertySlot& s : a.properties) slots = std::max(slots, s.offset + s.slots);
        JAGE_CHECK(slots == a.block_slots);
    }
    // flash reads the camera depth texture (its depth fade), glass the opaque texture too, panel reads time
    JAGE_CHECK((sg::generate(load("flash"), {}).requirements & sg::kNeedsSceneDepth) != 0);
    JAGE_CHECK((sg::generate(load("panel"), {}).requirements & sg::kNeedsTime) != 0);
    // a cycle is an error, not a crash
    sg::Graph g = sg::new_graph("cycle", sg::TargetMaterial::Unlit);
    std::string a, b, error;
    JAGE_CHECK(sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), a, error) && sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), b, error));
    JAGE_CHECK(sg::connect(g, a, 2, b, 0, error));
    JAGE_CHECK(!sg::connect(g, b, 2, a, 0, error) && !error.empty());
    g.edges.push_back(sg::Edge{b, 2, a, 0});
    JAGE_CHECK(!sg::generate(g, {}).ok);
}

JAGE_TEST(shadergraph, shadow_motion_follows_position_and_clip_inputs_of_the_selected_variant) {
    sg::Graph g = sg::new_graph("jage/shadow-motion", sg::TargetMaterial::Lit);
    std::string error, kw, wave, threshold;
    const auto node = [&](const char* kind, json::Object settings = {}) {
        std::string id;
        JAGE_CHECK(sg::add_node(g, kind, 0, 0, json::Value(std::move(settings)), id, error));
        return id;
    };
    const auto motion = [&](int sway = 0) {
        sg::GenerateOptions opts;
        opts.keywords["_SWAY"] = sway;
        const auto generated = sg::generate(g, opts);
        JAGE_CHECK(generated.ok && generated.issues.empty());
        return generated.requirements & (sg::kNeedsShadowPositionUpdate | sg::kNeedsShadowAlphaUpdate);
    };
    const auto time = node("Time"), camera = node("Camera");
    JAGE_CHECK(sg::connect(g, camera, 0, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::add_block(g, "VertexDescription.Wave#1", wave, error));
    JAGE_CHECK(sg::connect(g, time, 1, wave, 0, error));
    JAGE_CHECK(sg::add_keyword(g, "boolean", "Sway", "_SWAY", kw, error));
    const auto select = node("Keyword", {{"keyword", json::Value(kw)}});
    const auto position = node("Position", {{"space", json::Value("object")}});
    JAGE_CHECK(sg::connect(g, time, 0, select, 1, error) && sg::connect(g, position, 0, select, 2, error));
    JAGE_CHECK(sg::connect(g, select, 0, g.vertex_blocks.front(), 0, error));
    JAGE_CHECK(motion() == 0 && motion(1) == sg::kNeedsShadowPositionUpdate);
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.AlphaClipThreshold", threshold, error));
    const auto read = node("CustomInterpolator", {{"block", json::Value("Wave")}, {"width", json::Value(1)}});
    JAGE_CHECK(sg::connect(g, read, 0, threshold, 0, error));
    JAGE_CHECK(motion() == sg::kNeedsShadowAlphaUpdate && motion(1) == (sg::kNeedsShadowPositionUpdate | sg::kNeedsShadowAlphaUpdate));
}

// A plant rests in a kept shadow tile until the cut-out of its graph reads the frame: the vegetation domain states it as the mesh domain does. Its own
// growth stands still, the ground's colour streams in and a gust front lays it down.
JAGE_TEST(shadergraph, a_plants_cut_out_that_reads_the_time_asks_for_its_shadow_every_frame) {
    struct Case { const char* node; int port; bool moves; };
    for (const auto& [node, port, moves] : {Case{"VegetationInstance", 0, false}, Case{"VegetationInstance", 9, false}, Case{"Time", 0, true}, Case{"VegetationInstance", 2, true}, Case{"VegetationInstance", 17, true}}) {
        sg::Graph g = sg::new_graph("jage/leaves", sg::TargetMaterial::Unlit);
        std::string error, id, alpha;
        JAGE_CHECK(sg::add_node(g, node, 0, 0, json::Value(json::Object{}), id, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::connect(g, id, port, alpha, 0, error));
        sg::GenerateOptions opts;
        opts.domain = sg::ShaderDomain::Vegetation;
        const auto gen = sg::generate(g, opts);
        for (const std::string& issue : gen.issues) std::printf("    %s\n", issue.c_str());
        const bool updates = (gen.requirements & sg::kNeedsShadowAlphaUpdate) != 0;
        if (!gen.ok || updates != moves) std::printf("    output %d of %s: %s '%s'\n", port, node, updates ? "moves" : "rests", gen.shadow_frame.c_str());
        JAGE_CHECK(gen.ok && updates == moves);
        const auto mask = gen.source.find("SGSurface graph_shadow_mask(");
        JAGE_CHECK(gen.source.find("    surface.alpha = ", mask) != std::string::npos);
        JAGE_CHECK(gen.source.find("sg_shadow_sample(") == std::string::npos);
        JAGE_CHECK(gen.source.find("graph_shadow_mask(sg_surface_inputs(input, front))") != std::string::npos);
    }
}

namespace {
json::Value code_port(int id, const char* name, const char* type) {
    return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value(type)}});
}
// The code as a file, and as the record a shipped game holds of that file: the same shader and the same shadow.
bool ships_as_its_record(sg::Graph g, const std::string& node, const std::string& code, sg::GenerateOptions options, bool moves) {
    sg::Node& n = *g.find_node(node);
    n.settings.set("source_type", json::Value("file"));
    n.settings.set("file", json::Value("leaves.slang"));
    sg::GeneratedShader made[2];
    for (const bool shipped : {false, true}) {
        options.resolve_include = [&, shipped](const std::string&, std::string& text, std::string&) { text = shipped ? sg::function_metadata(code) : code; return true; };
        made[shipped ? 1 : 0] = sg::generate(g, options);
    }
    return made[0].ok && made[1].ok && made[0].hash == made[1].hash && made[0].requirements == made[1].requirements && ((made[1].requirements & sg::kNeedsShadowAlphaUpdate) != 0) == moves;
}
}  // namespace

// Leaves are cut out by a graph's own code: the shadow rests while neither the code nor anything it is given reads the frame.
JAGE_TEST(shadergraph, a_cut_out_through_code_rests_until_the_code_or_an_input_reads_the_frame) {
    constexpr const char* kFile = "float fade(float2 p) { return frac(p.x + sg_time.y); }\n"
                                  "float keep(float2 p) { return saturate(p.x * 2.0); }\n"
                                  "void Still_float(float2 In, out float Out) { Out = keep(In); }\n"
                                  "void Fades_float(float2 In, out float Out)\n{\n    float a = keep(In), b = fade(In);\n    Out = a * b;\n}\n";
    struct Case {
        const char* name;
        std::vector<const char*> inputs;  // node kinds, the first one's output through the others to the code
        const char* function;             // Leaves: the body is `code`, else that function of the file, `code` or without one kFile
        const char* code;
        const char* reads;                // what the message names, null: it rests
        bool texture = false;
    };
    const Case cases[] = {
        {"arithmetic", {"UV"}, "Leaves", "float3 v = float3(In, 1.0), w = lerp(v, v.zyx, 0.5);\nfor (int i = 0; i < 2; ++i) v += w;\nOut = saturate(dot(v, w));", nullptr},
        {"the material's texture by its name", {"UV"}, "Leaves", "Out = sg_sample_texture2d(_Leaf, _Leaf_sampler, In).a;", nullptr, true},
        {"a node function", {"UV"}, "Leaves", "sg_lerp_float(In.x, 1.0, 0.5, Out);", nullptr},
        {"a saved noise hash", {"UV"}, "Pattern", "void Pattern_float(float2 In, out float Out) { sg_hash_legacy_mod_2_1_float(In, Out); }", nullptr},
        {"a macro of its arguments", {"UV"}, "Leaves", "#define HALF(x) \\\n    ((x) * 0.5)\nOut = HALF(In.x);", nullptr},
        {"a function of a file beside one that reads the time", {"UV"}, "Still", "", nullptr},
        {"the time in the input", {"Time"}, "Leaves", "Out = In.x;", "Time node"},
        {"the time through two nodes", {"Time", "Sine", "OneMinus"}, "Leaves", "Out = In.x;", "Time node"},
        {"the camera in the input", {"Camera"}, "Leaves", "Out = In.x;", "Camera node"},
        {"the screen position in the input", {"ScreenPosition"}, "Leaves", "Out = In.x;", "Screen Position node"},
        {"the time in the code", {"UV"}, "Leaves", "Out = In.x;\nOut *= sin(sg_time.y);", "Custom Function Leaves, which reads sg_time in line 2 of its code"},
        {"a fade by the camera's distance", {"UV"}, "Leaves", "Out = step(0.5, length(sg_camera_position) * In.x);", "sg_camera_position"},
        {"a dither by the pixel", {"UV"}, "Leaves", "Out = In.x - frac(sg_fragment_pixel.x * 0.5);", "sg_fragment_pixel"},
        {"the dither node's function", {"UV"}, "Leaves", "sg_dither_float(In.x, In, Out);", "sg_dither_float"},
        {"a global of the renderer", {"UV"}, "Leaves", "Out = _Wind * In.x;", "_Wind"},
        {"a global named like a constant", {"UV"}, "Leaves", "Out = kGust * In.x;", "kGust"},
        {"the camera's record", {"UV"}, "Leaves", "Out = In.x > gCamera.time.y ? 1.0 : 0.0;", "gCamera"},
        {"a function nobody knows", {"UV"}, "Leaves", "Out = frame_phase(In.x);", "frame_phase"},
        {"a macro of the time", {"UV"}, "Leaves", "#define NOW sg_time.y\nOut = NOW;", "sg_time"},
        {"a called function of the file", {"UV"}, "Fades", "", "Custom Function Fades, whose fade reads sg_time in line 1 of leaves.slang"},
        {"branches of a condition that close no more than they open", {"UV"}, "Leaves", "#ifdef SOFT\nif (In.x > 0) { Out = 1; }\n#elif defined(HARD)\nOut = 0;\n#else\n{ Out = 2; }\n#endif\nOut *= In.x;", nullptr},
        {"the time after a brace closed in each branch", {"UV"}, "Leaves", "Out = 0;\nif (In.x > 0) {\n#ifdef SOFT\nOut = 1; }\n#else\nOut = 2; }\n#endif\nOut *= sin(sg_time.y);", "#else in line 5"},
        {"the same with the braces made even again", {"UV"}, "Leaves", "if (In.x > 0) {\n#ifdef SOFT\nOut = 1; }\n#else\nOut = 2; }\n#endif\nOut *= sin(sg_time.y);\n#ifdef SOFT\nif (In.x > 1) {\n#else\nif (In.x > 2) {\n#endif\nOut = 3; }", "#else in line 4"},
        {"an operator of the file", {"UV"}, "Adds", "struct S { float v; };\nS operator+(S a, S b) { S r; r.v = a.v + b.v * sg_time.y; return r; }\nvoid Adds_float(float2 In, out float Out) { S a; a.v = In.x; Out = (a + a).v; }", "operator"},
        {"a value another function of the file writes", {"UV"}, "Held", "static float held;\nvoid beat() { held = sg_time.y; }\nvoid Held_float(float2 In, out float Out) { Out = held * In.x; }", "static"},
        {"a static constant and a static function", {"UV"}, "Halves", "static const float half_way = 0.5;\nstatic float halve(float v) { return v * half_way; }\nvoid Halves_float(float2 In, out float Out) { Out = halve(In.x); }", nullptr},
    };
    for (const Case& c : cases)
        for (const sg::ShaderDomain domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
            sg::Graph g = sg::new_graph("jage/leaves", sg::TargetMaterial::Unlit);
            std::string error, id, code, alpha;
            bool built = sg::add_property(g, "texture2d", "Leaf", "_Leaf", id, error);
            sg::Property wind;
            wind.id = "wind", wind.name = "Wind", wind.reference = "_Wind", wind.type = sg::PropertyType::Float, wind.declaration = sg::Declaration::Global;
            g.properties.push_back(wind);
            wind.id = "gust", wind.name = "Gust", wind.reference = "kGust";
            g.properties.push_back(wind);
            const bool file = std::string_view(c.function) != "Leaves";
            json::Object settings{{"function", json::Value(c.function)}, {"source_type", json::Value(file ? "file" : "string")}, {file ? "file" : "body", json::Value(file ? "leaves.slang" : c.code)},
                                  {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "float")})}};
            built = built && sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(settings)), code, error) && sg::add_block(g, "SurfaceDescription.Alpha", alpha, error);
            std::string last;
            int port = 0;  // a source's output is 0, a one-input node's 1
            for (const char* kind : c.inputs) {
                built = built && sg::add_node(g, kind, 0, 0, json::Value(json::Object{}), id, error);
                if (!last.empty()) built = built && sg::connect(g, last, port, id, 0, error);
                port = last.empty() ? 0 : 1;
                last = id;
            }
            built = built && sg::connect(g, last, port, code, 0, error) && sg::connect(g, code, 1, alpha, 0, error);
            sg::GenerateOptions options;
            options.domain = domain;
            options.resolve_include = [&](const std::string&, std::string& text, std::string&) { text = *c.code != 0 ? c.code : kFile; return true; };
            const auto gen = sg::generate(g, options);
            const bool moves = (gen.requirements & sg::kNeedsShadowAlphaUpdate) != 0, sampled = (gen.requirements & sg::kNeedsShadowAlphaTexture) != 0;
            const bool named = c.reads == nullptr ? gen.shadow_frame.empty() : gen.shadow_frame.starts_with("Alpha follows ") && gen.shadow_frame.find(c.reads) != std::string::npos;
            if (!built || !gen.ok || moves != (c.reads != nullptr) || !named || sampled != c.texture) std::printf("    %s: %s '%s' %s\n", c.name, moves ? "moves" : "rests", gen.shadow_frame.c_str(), error.c_str());
            JAGE_CHECK(built && gen.ok && moves == (c.reads != nullptr) && named && sampled == c.texture);
            const bool same = built && ships_as_its_record(g, code, file ? std::string(*c.code != 0 ? c.code : kFile) : std::string("void Leaves_float(float2 In, out float Out)\n{\n") + c.code + "\n}\n", options, moves);
            if (!same) std::printf("    %s: another answer from the record of its file\n", c.name);
            JAGE_CHECK(same);
        }
}

// Code that discards cuts the shadow although nothing of it reaches Alpha.
JAGE_TEST(shadergraph, code_that_discards_by_the_time_asks_for_its_shadow_every_frame) {
    constexpr const char* kBodies[] = {"clip(In.x - 0.5);\nOut = In.xyx;", "if (frac(In.x + sg_time.y) > 0.5) discard;\nOut = In.xyx;",
                                       "if (In.x > 0) {\n#ifdef SOFT\nOut = In.xyx; }\n#else\nOut = In.yxy; }\n#endif\nif (frac(In.x + sg_time.y) > 0.5) discard;"};
    for (const char* body : kBodies) {
        const bool timed = body != kBodies[0];
        sg::Graph g = sg::new_graph("jage/holes", sg::TargetMaterial::Unlit);
        std::string error, uv, code;
        const json::Object settings{{"function", json::Value("Holes")}, {"source_type", json::Value("string")}, {"body", json::Value(body)},
                                    {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "vector3")})}};
        JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(settings), code, error));
        JAGE_CHECK(sg::connect(g, uv, 0, code, 0, error) && sg::connect(g, code, 1, g.fragment_blocks.front(), 0, error));
        const auto gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok && ((gen.requirements & sg::kNeedsShadowAlphaUpdate) != 0) == timed && gen.shadow_frame.starts_with("the discard follows Custom Function Holes") == timed);
        const auto shadow = gen.source.find("float4 fsShadow(");
        JAGE_CHECK(gen.source.find("SGSurface surface = graph_surface(", shadow) != std::string::npos);
        JAGE_CHECK(ships_as_its_record(g, code, "void Holes_float(float2 In, out float3 Out)\n{\n" + g.find_node(code)->setting("body") + "\n}\n", {}, timed));
    }
}

JAGE_TEST(shadergraph, a_colour_loop_is_absent_from_mesh_and_plant_shadow_fragments) {
    namespace sh = jage::shaders;
    sg::Graph g = sg::new_graph("jage/colour-loop", sg::TargetMaterial::Lit);
    g.target.allow_material_override = true;
    std::string uv, code, error;
    const json::Object settings{{"function", json::Value("ColourTravel")}, {"source_type", json::Value("string")},
                                {"body", json::Value("Out = In.xyx;\nfor (float t = 0.0; t < In.y * 8.0; t += 1.0) Out = frac(Out.yzx + In.xxy);")},
                                {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "vector3")})}};
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(settings), code, error));
    JAGE_CHECK(sg::connect(g, uv, 0, code, 0, error) && sg::connect(g, code, 1, g.fragment_blocks.front(), 0, error));
    for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
        sg::GenerateOptions options;
        options.domain = domain;
        const auto shader = sg::generate(g, options);
        const auto shadow = shader.source.find("float4 fsShadow(");
        JAGE_CHECK(shader.ok && shadow != std::string::npos);
        if (shadow == std::string::npos) continue;
        const auto body = shader.source.substr(shadow, shader.source.find("\n}", shadow) - shadow);
        JAGE_CHECK(body.find("graph_surface(") == std::string::npos);
        std::string path;
        JAGE_CHECK(sg::write_generated(shader, path, error));
        sh::CompileRequest req;
        req.source_path = path;
        req.search_paths = {p::join(sh::engine_library_path(), "rhi"), p::join(sh::engine_library_path(), "renderer")};
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Metal;
        req.disabled_warnings = sg::generated_disabled_warnings();
        for (const char* entry : {"fsMain", "fsShadow"}) {
            req.entry = entry;
            const auto result = sh::compile(req);
            if (!result.ok) std::printf("    %s: %s\n", entry, result.diagnostics.c_str());
            const std::string text(result.code.begin(), result.code.end());
            JAGE_CHECK(result.ok && (text.find("ColourTravel") != std::string::npos) == (req.entry == "fsMain"));
        }
    }
}

namespace {
// A generated shader's stage as Metal text; empty and printed when it does not compile.
std::string metal_of(const sg::GeneratedShader& shader, const char* entry, jage::shaders::Stage stage) {
    std::string path, error;
    JAGE_CHECK(sg::write_generated(shader, path, error));
    jage::shaders::CompileRequest req;
    req.source_path = path;
    req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
    req.stage = stage;
    req.target = jage::shaders::Target::Metal;
    req.disabled_warnings = sg::generated_disabled_warnings();
    req.entry = entry;
    const auto result = jage::shaders::compile(req);
    if (!result.ok) std::printf("    %s: %s\n", entry, result.diagnostics.c_str());
    JAGE_CHECK(result.ok);
    return std::string(result.code.begin(), result.code.end());
}
bool holds(std::string_view text, std::string_view what) { return text.find(what) != std::string_view::npos; }
json::Value cut_code(const char* function, const char* body) {
    return json::Value(json::Object{{"function", json::Value(function)}, {"source_type", json::Value("string")}, {"body", json::Value(body)},
                                    {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "float")})}});
}
}  // namespace

// A leaf that fades by the camera in the picture keeps its shadow: the switch gives the shadow maps a cut-out of their own.
JAGE_TEST(shadergraph, a_shadow_pass_switch_gives_the_shadow_a_cut_out_of_its_own) {
    struct Case {
        const char* name;
        const char *picture, *shadow;  // the code each input runs, "" none, "=": the picture's own node
        bool moves, own;               // the shadow follows the frame, and has another text than the picture
    };
    constexpr const char* kStill = "Out = In.x;", *kFade = "Out = In.x * saturate(sg_camera_position.y);", *kHoles = "if (In.x < 0.5) discard;\nOut = 1.0;";
    const Case cases[] = {
        {"the picture fades, the shadow stands", kFade, kStill, false, true},
        {"the picture stands, the shadow fades", kStill, kFade, true, true},
        {"the picture fades, the shadow is whole", kFade, "", false, true},
        {"both read one node", kFade, "=", true, false},
        {"neither is connected", "", "", false, false},
        {"the picture alone discards", kHoles, kStill, false, true},
        {"the shadow alone discards", kStill, kHoles, false, true},
    };
    for (const Case& c : cases) {
        for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
            sg::Graph g = sg::new_graph("jage/leaves", sg::TargetMaterial::Unlit);
            g.target.alpha_clip = true;
            std::string error, uv, one, other, pass, alpha;
            const json::Value none(json::Object{});
            JAGE_CHECK(sg::add_node(g, "UV", 0, 0, none, uv, error) && sg::add_node(g, "ShadowPassSwitch", 0, 0, none, pass, error) && sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
            JAGE_CHECK(sg::connect(g, pass, 2, alpha, 0, error));
            const std::string_view picture(c.picture), shadow(c.shadow);
            if (!picture.empty()) JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, cut_code("Picture", c.picture), one, error) && sg::connect(g, uv, 0, one, 0, error) && sg::connect(g, one, 1, pass, 0, error));
            if (shadow == "=") JAGE_CHECK(sg::connect(g, one, 1, pass, 1, error));
            else if (!shadow.empty()) JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, cut_code("Caster", c.shadow), other, error) && sg::connect(g, uv, 0, other, 0, error) && sg::connect(g, other, 1, pass, 1, error));
            sg::GenerateOptions options;
            options.domain = domain;
            const auto shader = sg::generate(g, options);
            const bool mesh = domain == sg::ShaderDomain::Mesh;
            JAGE_CHECK(((shader.requirements & sg::kSharedShadowDepth) != 0) == (mesh && shadow != kHoles));
            JAGE_CHECK((shader.requirements & sg::kMovesVertices) == 0);
            const bool moves = (shader.requirements & sg::kNeedsShadowAlphaUpdate) != 0;
            if (!shader.ok || !shader.issues.empty() || moves != c.moves) std::printf("    %s: %s '%s' %s\n", c.name, moves ? "moves" : "rests", shader.shadow_frame.c_str(), error.c_str());
            JAGE_CHECK(shader.ok && shader.issues.empty() && moves == c.moves && !holds(shader.source, "graph_shadow_vertex("));
            const std::string drawn = metal_of(shader, "fsMain", jage::shaders::Stage::Fragment), depth = metal_of(shader, "fsDepthNormals", jage::shaders::Stage::Fragment);
            const std::string cast = metal_of(shader, "fsShadow", jage::shaders::Stage::Fragment);
            JAGE_CHECK(holds(drawn, "Picture_float") == !picture.empty() && holds(depth, "Picture_float") == !picture.empty() && !holds(drawn, "Caster_float") && !holds(depth, "Caster_float"));
            JAGE_CHECK(holds(cast, "Caster_float") == (c.own && !shadow.empty()) && holds(cast, "Picture_float") == (shadow == "="));
        }
    }
}

// The foliage graph fades a card seen from its edge in the picture; its shadow follows neither the camera nor the clock.
JAGE_TEST(shadergraph, the_shadow_of_the_leaf_graph_rests_while_the_camera_moves) {
    std::string text, error;
    json::Value document;
    json::ParseError parse_error;
    sg::Graph g;
    JAGE_CHECK(p::read_text(JAGE_LEAF_GRAPH, text) && json::parse(text, document, parse_error) && g.from_json(document, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
        sg::GenerateOptions options;
        options.domain = domain;
        const auto shader = sg::generate(g, options);
        if (!shader.shadow_frame.empty()) std::printf("    %s\n", shader.shadow_frame.c_str());
        JAGE_CHECK(shader.ok && shader.issues.empty() && (shader.requirements & (sg::kNeedsShadowAlphaUpdate | sg::kNeedsShadowPositionUpdate)) == 0);
    }
}

// The same in the vertex stage: a plant that sways in the picture alone keeps its motion vectors and its shadow.
JAGE_TEST(shadergraph, a_shadow_pass_switch_on_the_position_moves_the_picture_alone) {
    for (const bool sways_in_shadow : {false, true}) {
        sg::Graph g = sg::new_graph("jage/sway", sg::TargetMaterial::Unlit);
        std::string error, time, place, sway, pass;
        const json::Value none(json::Object{});
        JAGE_CHECK(sg::add_node(g, "Time", 0, 0, none, time, error) && sg::add_node(g, "Position", 0, 0, json::Value(json::Object{{"space", json::Value("object")}}), place, error));
        JAGE_CHECK(sg::add_node(g, "Add", 0, 0, none, sway, error) && sg::add_node(g, "ShadowPassSwitch", 0, 0, none, pass, error));
        JAGE_CHECK(sg::connect(g, time, 1, sway, 0, error) && sg::connect(g, place, 0, sway, 1, error));
        JAGE_CHECK(sg::connect(g, sway, 2, pass, sways_in_shadow ? 1 : 0, error) && sg::connect(g, place, 0, pass, sways_in_shadow ? 0 : 1, error));
        JAGE_CHECK(sg::connect(g, pass, 2, g.vertex_blocks.front(), 0, error));
        const auto shader = sg::generate(g);
        JAGE_CHECK(shader.ok && shader.issues.empty() && ((shader.requirements & sg::kNeedsShadowPositionUpdate) != 0) == sways_in_shadow);
        JAGE_CHECK((shader.requirements & sg::kMovesVertices) != 0);
        JAGE_CHECK(holds(shader.source, "sg_begin_previous(") == !sways_in_shadow);
        const auto sways = [&](std::string_view function) {
            const auto from = shader.source.find(function);
            JAGE_CHECK(from != std::string::npos);
            return from != std::string::npos && holds(std::string_view(shader.source).substr(from, shader.source.find("\n}", from) - from), "sg_add_float3(");
        };
        JAGE_CHECK(sways("SGVertex graph_vertex(") == !sways_in_shadow && sways("SGVertex graph_shadow_vertex(") == sways_in_shadow);
        JAGE_CHECK(holds(shader.source, "SGVertex vertex = graph_shadow_vertex("));
        JAGE_CHECK(!metal_of(shader, "vsMain", jage::shaders::Stage::Vertex).empty() && !metal_of(shader, "vsShadow", jage::shaders::Stage::Vertex).empty());
    }
}

// In a sub-graph: its function has a second form for the shadow, and the texture of its own is one property for both.
JAGE_TEST(shadergraph, a_shadow_pass_switch_inside_a_sub_graph_gives_it_a_second_function) {
    sg::Graph sub;
    sub.kind = sg::GraphKind::SubGraph;
    sub.name = "Leaves";
    std::string error, prop, mask, leaf, fade, pass, outputs;
    const json::Value none(json::Object{});
    json::Value iface(json::Object{{"outputs", json::Value(json::Array{code_port(1, "Mask", "float")})}});
    JAGE_CHECK(sg::add_property(sub, "float", "Fade", "_Fade", prop, error) && sg::add_node(sub, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(prop)}}), mask, error));
    JAGE_CHECK(sg::add_node(sub, "SampleTexture2D", 0, 0, none, leaf, error) && sg::add_node(sub, "Multiply", 0, 0, none, fade, error));
    JAGE_CHECK(sg::add_node(sub, "ShadowPassSwitch", 0, 0, none, pass, error) && sg::add_node(sub, "SubGraphOutput", 0, 0, iface, outputs, error));
    JAGE_CHECK(sg::connect(sub, leaf, 7, fade, 0, error) && sg::connect(sub, mask, 0, fade, 1, error) && sg::connect(sub, fade, 2, pass, 0, error));
    JAGE_CHECK(sg::connect(sub, leaf, 7, pass, 1, error) && sg::connect(sub, pass, 2, outputs, 1, error));
    iface.set("inputs", json::Value(json::Array{code_port(0, "Fade", "float")}));
    sg::GenerateOptions options;
    options.resolve_subgraph = [&](const std::string&, sg::Graph& out, std::string&) { out = sub; return true; };
    sg::Graph g = sg::new_graph("jage/leaves", sg::TargetMaterial::Unlit);
    g.target.alpha_clip = true;
    std::string node, time, alpha;
    JAGE_CHECK(sg::add_node(g, "SubGraph", 0, 0, json::Value(json::Object{{"subgraph", json::Value("leaves")}, {"interface", iface}}), node, error));
    JAGE_CHECK(sg::add_node(g, "Time", 0, 0, none, time, error) && sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(g, time, 1, node, 0, error) && sg::connect(g, node, 1, alpha, 0, error));
    for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
        options.domain = domain;
        const auto shader = sg::generate(g, options);
        if (!shader.shadow_frame.empty() || !error.empty()) std::printf("    %s %s\n", shader.shadow_frame.c_str(), error.c_str());
        JAGE_CHECK(shader.ok && shader.issues.empty() && (shader.requirements & sg::kNeedsShadowAlphaUpdate) == 0);
        JAGE_CHECK(std::ranges::count_if(shader.properties, [](const sg::PropertySlot& s) { return s.type == sg::PropertyType::Texture2D && s.cutout; }) == 1);
        const std::string drawn = metal_of(shader, "fsMain", jage::shaders::Stage::Fragment), cast = metal_of(shader, "fsShadow", jage::shaders::Stage::Fragment);
        const auto at = shader.source.find("sg_subgraph_leaves_");
        JAGE_CHECK(at != std::string::npos);
        const std::string function = shader.source.substr(at, std::string_view("sg_subgraph_leaves_01234567").size());
        JAGE_CHECK(holds(drawn, function + "_0") && !holds(drawn, function + "_shadow") && holds(cast, function + "_shadow") && !holds(cast, function + "_0"));
    }
}

JAGE_TEST(shadergraph, a_discard_in_alpha_runs_only_at_the_shadow_texel_centre) {
    sg::Graph g = sg::new_graph("jage/clipped-alpha", sg::TargetMaterial::Unlit);
    g.target.alpha_clip = true;
    std::string error, uv, code, alpha;
    const json::Object settings{{"function", json::Value("Holes")}, {"source_type", json::Value("string")}, {"body", json::Value("clip(In.x - 0.5);\nOut = 1.0;")},
                                {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "float")})}};
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(settings), code, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(g, uv, 0, code, 0, error) && sg::connect(g, code, 1, alpha, 0, error));
    for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
        sg::GenerateOptions options;
        options.domain = domain;
        const auto shader = sg::generate(g, options);
        const auto shadow = shader.source.find("float4 fsShadow(");
        JAGE_CHECK(shader.ok && shadow != std::string::npos);
        JAGE_CHECK(shader.source.find("graph_shadow_mask(") == std::string::npos);
        JAGE_CHECK(shader.source.find("return sg_shadow(input, surface);", shadow) != std::string::npos);
    }
}

// The list the generator trusts, checked against the compiler: a shadow stage made of every function on it reads no more of the frame than a plain one.
JAGE_TEST(shadergraph, the_functions_a_resting_cut_out_may_call_read_nothing_of_the_frame) {
    const std::string body =
        "float3 v = float3(In, 0.5), n = sg_safe_normalize(v), d = sg_normalize_per_pixel(v);\n"
        "float4 t = sg_sample_texture2d(_Leaf, _Leaf_sampler, In) + sg_sample_texture2d_lod(_Leaf, _Leaf_sampler, In, 1.0) + sg_sample_texture2d_bias(_Leaf, _Leaf_sampler, In, 0.5) + sg_sample_texture2d_grad(_Leaf, _Leaf_sampler, In, In, In);\n"
        "t += sg_load_texture2d(_Leaf, uint2(1u, 2u)) + sg_load_texture2d_lod(_Leaf, uint2(1u, 2u), 1u) + sg_tex2d(Card, In) + sg_tex2d_lod(Card, float4(In, 0.0, 1.0)) + sg_tex2d_bias(Card, float4(In, 0.0, 0.5));\n"
        "t += sg_sample_texture_cube(Sky.handle, Sky.sampler, v) + sg_sample_texture_cube_lod(Sky.handle, Sky.sampler, v, 1.0) + sg_sample_texture_cube_bias(Sky.handle, Sky.sampler, v, 0.5) + Card.sample(sg_sampler_state(Card.sampler), In);\n"
        "t.x += sg_texture2d_level_of_detail(_Leaf, _Leaf_sampler, In);\n"
        "t += sg_decode_hdr(t, v.xyzz) + sg_srgb_to_linear(t) + sg_linear_to_srgb(t);\n"
        "v += sg_linear_to_oklab(t.xyz) + sg_oklab_to_linear(t.yzx) + sg_unpack_normal(t) + sg_unpack_normal_ag(t) + sg_unpack_normal_rg_or_ag(t) + sg_unpack_normal_rgb(t) + sg_unpack_normal_rgb_no_scale(t) + sg_unpack_normal_scale(t, 0.5);\n"
        "v += mul(n, sg_tangent_to_world_frame(n, d, 1.0)) + sg_fresnel_transmission_schlick(v, In.x);\n"
        "v += sg_transform_object_to_world(v) + sg_transform_object_to_world_dir(v) + sg_transform_object_to_world_normal(v) + sg_transform_world_to_object(v) + sg_transform_world_to_object_dir(v) + sg_transform_world_to_object_normal(v);\n"
        "v += mul(sg_object_to_world_matrix(), t).xyz + mul(sg_world_to_object_matrix(), t).xyz;\n"
        "float s = sg_ior_to_f0(1.5, 1.0) * In.x + sg_fresnel_dielectric(1.5, In.x) + sg_positive_pow(In.x, 2.0) + sg_safe_positive_pow(In.x, 2.0) + sg_square(In.x);\n"
        "float a; float2 b; float3 c; uint e; uint2 f; uint3 g; uint3 q = uint3(v * 100.0);\n"
        "sg_hash_fold_2_1_float(In, a); s += a; sg_hash_fold_2_2_float(In, b); s += b.x; sg_hash_fold_2_3_float(In, c); s += c.x; sg_hash_fold_3_1_float(v, a); s += a; sg_hash_fold_3_3_float(v, c); s += c.y;\n"
        "sg_hash_fold_2_1_uint(q.xy, e); s += float(e); sg_hash_fold_2_2_uint(q.xy, f); s += float(f.x); sg_hash_fold_2_3_uint(q.xy, g); s += float(g.x); sg_hash_fold_3_1_uint(q, e); s += float(e); sg_hash_fold_3_3_uint(q, g); s += float(g.y);\n"
        "sg_hash_fast_2_1_float(In, a); s += a; sg_hash_fast_2_2_float(In, b); s += b.y;\n"
        "s += sg_noise_corners(In, false).x; float3 r; sg_noise_row(In, 1, true, c, r); s += c.y + r.x;\n"
        "Out = s + dot(v, n + d) + dot(t, t);";
    for (const std::string_view name : sg::still_functions()) {
        if (body.find(std::string(name) + "(") == std::string::npos) std::printf("    %s is not in the test's code\n", std::string(name).c_str());
        JAGE_CHECK(body.find(std::string(name) + "(") != std::string::npos);
    }
    std::set<std::string> plain;
    for (const std::string& code_text : {std::string("Out = sg_sample_texture2d(_Leaf, _Leaf_sampler, In).a;"), body, body + "\nOut += sg_time.y;"}) {
        const bool timed = code_text.ends_with("sg_time.y;");
        sg::Graph g = sg::new_graph("jage/still", sg::TargetMaterial::Unlit);
        std::string error, id, uv, code, alpha, path;
        const json::Object settings{{"function", json::Value("Still")}, {"source_type", json::Value("string")}, {"body", json::Value(code_text)},
                                    {"inputs", json::Value(json::Array{code_port(0, "In", "vector2"), code_port(2, "Card", "texture2d"), code_port(3, "Sky", "cubemap")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "float")})}};
        JAGE_CHECK(sg::add_property(g, "texture2d", "Leaf", "_Leaf", id, error) && sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(settings), code, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error) && sg::connect(g, uv, 0, code, 0, error) && sg::connect(g, code, 1, alpha, 0, error));
        const auto gen = sg::generate(g, {});
        if (!gen.shadow_frame.empty()) std::printf("    %s\n", gen.shadow_frame.c_str());
        JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error) && gen.shadow_frame.empty() != timed);
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.entry = "fsShadow";
        req.stage = jage::shaders::Stage::Fragment;
        req.target = jage::shaders::Target::Spirv;
        for (const char* folder : {"rhi", "renderer"}) req.search_paths.push_back(p::join(jage::shaders::engine_library_path(), folder));
        req.disabled_warnings = sg::generated_disabled_warnings();
        const jage::shaders::CompileResult r = jage::shaders::compile(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        std::vector<std::uint32_t> words(r.code.size() / 4);
        std::memcpy(words.data(), r.code.data(), words.size() * 4);
        std::map<std::uint32_t, std::string> names;
        std::map<std::uint32_t, std::uint32_t> constants;
        std::set<std::string> read;  // a buffer, of the camera's its members
        for (std::size_t at = 5; at < words.size() && words[at] >> 16 != 0; at += words[at] >> 16) {
            const std::uint32_t op = words[at] & 0xFFFFu, count = words[at] >> 16;
            if (op == 5) names[words[at + 1]] = std::string(reinterpret_cast<const char*>(&words[at + 2]));  // OpName
            if (op == 43) constants[words[at + 2]] = words[at + 3];                                          // OpConstant
            if ((op != 65 && op != 66 && op != 61) || count < 4) continue;                                   // OpAccessChain, OpInBoundsAccessChain, OpLoad
            const auto it = names.find(words[at + 3]);
            if (it != names.end()) read.insert(it->second == "gCamera" ? it->second + " " + (op != 61 && count > 4 ? std::to_string(constants[words[at + 4]]) : "whole") : it->second);
        }
        JAGE_CHECK(read.contains("gGraphProperties"));
        if (plain.empty()) { plain = read; continue; }
        bool camera = false;
        for (const std::string& name : read) {
            if (plain.contains(name)) continue;
            camera |= name.starts_with("gCamera ");
            for (const char* frame : {"gCamera ", "gGraphGlobals", "gLights", "gShadows", "gClusterLights", "gDrawBuffer"}) {
                if (name.starts_with(frame) && !timed) std::printf("    the shadow stage reads %s\n", name.c_str());
                JAGE_CHECK(timed || !name.starts_with(frame));
            }
        }
        JAGE_CHECK(camera == timed);
    }
}

// A graph may ask for its caster's view in a pass that pushes no shadow view: the read stays inside the records.
JAGE_TEST(shadergraph, a_casters_view_read_in_the_prepass_is_clamped_to_the_last_record) {
    sg::Graph g = sg::new_graph("jage/caster-view", sg::TargetMaterial::Unlit);
    std::string error, uv, code, alpha, path;
    const json::Object settings{{"function", json::Value("CasterSide")}, {"source_type", json::Value("string")}, {"body", json::Value("Out = caster_view(gPush.ssao).sphere.w * 0.5 + In.x;")},
                                {"inputs", json::Value(json::Array{code_port(0, "In", "vector2")})}, {"outputs", json::Value(json::Array{code_port(1, "Out", "float")})}};
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) && sg::add_node(g, "CustomFunction", 0, 0, json::Value(settings), code, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error) && sg::connect(g, uv, 0, code, 0, error) && sg::connect(g, code, 1, alpha, 0, error));
    const auto gen = sg::generate(g, {});
    JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
    for (const auto& [entry, stage] : {std::pair<const char*, jage::shaders::Stage>{"fsDepthNormals", jage::shaders::Stage::Fragment}, {"vsShadow", jage::shaders::Stage::Vertex}}) {
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.entry = entry;
        req.stage = stage;
        req.target = jage::shaders::Target::Hlsl;
        for (const char* folder : {"rhi", "renderer"}) req.search_paths.push_back(p::join(jage::shaders::engine_library_path(), folder));
        req.disabled_warnings = sg::generated_disabled_warnings();
        const jage::shaders::CompileResult r = jage::shaders::compile(req);
        if (!r.ok) std::printf("    %s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const std::string text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        const std::string read = "gShadows_0.Load(";
        std::size_t reads = 0;
        for (std::size_t at = text.find(read); at != std::string::npos; at = text.find(read, at + 1)) {
            const std::size_t from = at + read.size();
            std::size_t to = from;
            for (int open = 1; to < text.size() && (open += text[to] == '(' ? 1 : text[to] == ')' ? -1 : 0) > 0; ++to) {}
            std::string index = text.substr(from, to - from);
            // the index, or what the local it names was given
            if (const std::size_t given = text.find("uint " + index + " = "); given != std::string::npos) index = text.substr(given, text.find(';', given) - given);
            const bool clamped = index.find("min(") != std::string::npos && index.find("shadow_last") != std::string::npos;
            if (!clamped) std::printf("    %s reads gShadows at %s\n", entry, index.c_str());
            JAGE_CHECK(clamped);
            ++reads;
        }
        JAGE_CHECK(reads > 0);
    }
}

JAGE_TEST(shadergraph, shadow_motion_includes_implicit_and_explicit_view_inputs) {
    for (const char* kind : {"Camera", "ViewDirection", "Position", "Fresnel", "Transform", "ScreenPosition"}) {
        sg::Graph g = sg::new_graph("jage/view", sg::TargetMaterial::Lit);
        std::string error, id, alpha;
        json::Value settings(json::Object{});
        const std::string_view k(kind);
        if (k == "Position") settings.set("space", json::Value("view"));
        if (k == "Transform") settings.set("to", json::Value("screen"));
        JAGE_CHECK(sg::add_node(g, kind, 0, 0, settings, id, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        const int port = k == "Transform" ? 1 : k == "Fresnel" ? 3 : 0;
        JAGE_CHECK(sg::connect(g, id, port, alpha, 0, error));
        const auto gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok && gen.issues.empty() && (gen.requirements & sg::kNeedsShadowAlphaUpdate) != 0);
        if (k == "Camera") {
            JAGE_CHECK(sg::connect(g, id, port, g.vertex_blocks.front(), 0, error));
            JAGE_CHECK((sg::generate(g, {}).requirements & sg::kNeedsShadowPositionUpdate) != 0);
        }
    }
}

JAGE_TEST(shadergraph, a_subgraph_propagates_only_the_inputs_of_the_output_that_clips) {
    sg::Graph sub;
    sub.kind = sg::GraphKind::SubGraph;
    sub.name = "Leaves";
    std::string error, prop, leaf, time, outputs;
    JAGE_CHECK(sg::add_property(sub, "float", "Mask", "_Mask", prop, error));
    JAGE_CHECK(sg::add_node(sub, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(prop)}}), leaf, error));
    JAGE_CHECK(sg::add_node(sub, "Time", 0, 0, json::Value(json::Object{}), time, error));
    const auto port = [](int id, const char* name) { return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value("float")}}); };
    json::Value iface(json::Object{{"outputs", json::Value(json::Array{port(1, "Mask"), port(2, "Pulse")})}});
    JAGE_CHECK(sg::add_node(sub, "SubGraphOutput", 0, 0, iface, outputs, error));
    JAGE_CHECK(sg::connect(sub, leaf, 0, outputs, 1, error) && sg::connect(sub, time, 0, outputs, 2, error));
    iface.set("inputs", json::Value(json::Array{port(0, "Mask")}));
    const json::Value settings(json::Object{{"subgraph", json::Value("leaves")}, {"interface", iface}});
    sg::GenerateOptions options;
    options.resolve_subgraph = [&](const std::string&, sg::Graph& out, std::string&) { out = sub; return true; };
    for (int selected : {1, 2}) {
        sg::Graph g = sg::new_graph("jage/leaves", sg::TargetMaterial::Lit);
        std::string a, b, alpha;
        JAGE_CHECK(sg::add_node(g, "SubGraph", 0, 0, settings, a, error) && sg::add_node(g, "SubGraph", 0, 0, settings, b, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::connect(g, a, selected, b, 0, error) && sg::connect(g, b, 1, alpha, 0, error));
        const auto gen = sg::generate(g, options);
        JAGE_CHECK(gen.ok && gen.issues.empty() && ((gen.requirements & sg::kNeedsShadowAlphaUpdate) != 0) == (selected == 2));
    }
}

JAGE_TEST(shadergraph, a_position_that_follows_a_clock_runs_twice_and_every_other_vertex_stage_once) {
    sg::Graph sub;
    sub.kind = sg::GraphKind::SubGraph;
    sub.name = "Leaves";
    std::string error, prop, leaf, pulse, outputs;
    const auto port = [](int id, const char* name) { return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value("float")}}); };
    json::Value iface(json::Object{{"outputs", json::Value(json::Array{port(1, "Mask"), port(2, "Pulse")})}});
    JAGE_CHECK(sg::add_property(sub, "float", "Mask", "_Mask", prop, error));
    JAGE_CHECK(sg::add_node(sub, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(prop)}}), leaf, error));
    JAGE_CHECK(sg::add_node(sub, "Time", 0, 0, json::Value(json::Object{}), pulse, error) && sg::add_node(sub, "SubGraphOutput", 0, 0, iface, outputs, error));
    JAGE_CHECK(sg::connect(sub, leaf, 0, outputs, 1, error) && sg::connect(sub, pulse, 0, outputs, 2, error));
    iface.set("inputs", json::Value(json::Array{port(0, "Mask")}));
    sg::GenerateOptions options;
    options.resolve_subgraph = [&](const std::string&, sg::Graph& out, std::string&) { out = sub; return true; };
    const auto code = [&](const char* body) {
        return json::Object{{"function", json::Value("Sway")}, {"source_type", json::Value("string")}, {"body", json::Value(body)},
                            {"inputs", json::Value(json::Array{port(0, "In")})}, {"outputs", json::Value(json::Array{port(1, "Out")})}};
    };
    struct Case {
        const char* name;
        const char* kind;
        json::Object settings;
        int output;
        bool position, twice, globals;
    };
    const Case cases[] = {
        {"time", "Time", {}, 0, true, true, false},
        {"delta time", "Time", {}, 3, true, false, false},
        {"time on the normal", "Time", {}, 0, false, false, false},
        {"a value of the material", "Property", {{"property", json::Value("own")}}, 0, true, false, false},
        {"a global", "Property", {{"property", json::Value("wind")}}, 0, true, true, true},
        {"code", "CustomFunction", code("Out = In;"), 1, true, false, false},
        {"code that reads the time", "CustomFunction", code("Out = sin(sg_time.y);"), 1, true, true, false},
        {"code that reads a global", "CustomFunction", code("Out = _Wind;"), 1, true, true, true},
        {"a sub-graph's still output", "SubGraph", {{"subgraph", json::Value("leaves")}, {"interface", iface}}, 1, true, false, false},
        {"a sub-graph's time", "SubGraph", {{"subgraph", json::Value("leaves")}, {"interface", iface}}, 2, true, true, false},
    };
    for (const Case& c : cases) {
        sg::Graph g = sg::new_graph("jage/clock", sg::TargetMaterial::Unlit);
        std::string node;
        const std::string_view name(c.name);
        const bool global = name.find("global") != std::string_view::npos;
        if (global || name.find("material") != std::string_view::npos) {
            sg::Property p;
            p.id = global ? "wind" : "own";
            p.name = global ? "Wind" : "Own";
            p.reference = global ? "_Wind" : "_Own";
            p.type = sg::PropertyType::Float;
            p.declaration = global ? sg::Declaration::Global : sg::Declaration::PerMaterial;
            g.properties.push_back(p);
        }
        JAGE_CHECK(sg::add_node(g, c.kind, 0, 0, json::Value(c.settings), node, error));
        JAGE_CHECK(sg::connect(g, node, c.output, g.vertex_blocks[c.position ? 0 : 1], 0, error));
        const auto gen = sg::generate(g, options);
        const auto count = [&](std::string_view text) { std::size_t n = 0; for (std::size_t at = gen.source.find(text); at != std::string::npos; at = gen.source.find(text, at + 1)) ++n; return n; };
        const std::size_t runs = count("sg_begin_previous("), last = count("load_last_globals();");
        if (!gen.ok || runs != (c.twice ? 1u : 0u) || last != (c.globals ? 1u : 0u)) std::printf("    %s: %zu second runs, %zu loads of the last globals %s\n", c.name, runs, last, error.c_str());
        JAGE_CHECK(gen.ok && gen.issues.empty() && runs == (c.twice ? 1u : 0u) && last == (c.globals ? 1u : 0u));
        if (name.starts_with("code")) {
            // a function in a file runs as often, and so does the record a shipped game holds of that file
            sg::Node& n = *g.find_node(node);
            const std::string function = "void Sway_float(float In, out float Out) { " + n.setting("body") + " }";
            n.settings.set("source_type", json::Value("file"));
            n.settings.set("file", json::Value("sway.hlsl"));
            sg::GeneratedShader made[2];
            for (const bool shipped : {false, true}) {
                options.resolve_include = [&, shipped](const std::string&, std::string& text, std::string&) { text = shipped ? sg::function_metadata(function) : function; return true; };
                made[shipped ? 1 : 0] = sg::generate(g, options);
            }
            for (const auto& m : made) JAGE_CHECK(m.ok && m.hash == made[0].hash && (m.source.find("sg_begin_previous(") != std::string::npos) == c.twice && (m.source.find("load_last_globals();") != std::string::npos) == c.globals);
        }
        if (!c.globals) continue;
        std::string path, report;
        JAGE_CHECK(sg::write_generated(gen, path, error) && sg::compile_generated(path, "spirv", "", report, error));
        if (!error.empty()) std::printf("    %s: %s\n", c.name, error.c_str());
    }
}

JAGE_TEST(shadergraph, shadow_motion_names_texture_samples_that_reach_position_or_alpha) {
    sg::Graph g = sg::new_graph("jage/shadow-texture", sg::TargetMaterial::Lit);
    std::string error, mask, property, sample, lod, uv, alpha;
    const auto bits = [&] {
        const auto gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok && gen.issues.empty());
        return gen.requirements & (sg::kNeedsShadowPositionUpdate | sg::kNeedsShadowAlphaUpdate | sg::kNeedsShadowPositionTexture | sg::kNeedsShadowAlphaTexture);
    };
    JAGE_CHECK(sg::add_property(g, "texture2d", "Mask", "_Mask", mask, error));
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(mask)}}), property, error));
    JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), sample, error));
    JAGE_CHECK(sg::add_node(g, "SampleTexture2DLOD", 0, 0, json::Value(json::Object{}), lod, error));
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(g, property, 0, sample, 1, error) && sg::connect(g, sample, 0, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::connect(g, uv, 0, alpha, 0, error));
    JAGE_CHECK(bits() == 0);
    JAGE_CHECK(sg::connect(g, sample, 7, alpha, 0, error));
    JAGE_CHECK(bits() == sg::kNeedsShadowAlphaTexture);
    JAGE_CHECK(sg::connect(g, lod, 0, g.vertex_blocks.front(), 0, error));
    JAGE_CHECK(bits() == (sg::kNeedsShadowPositionTexture | sg::kNeedsShadowAlphaTexture));
}

// The slots a cutout's alpha is made from: a property's, through a sub-graph too, and an unconnected input's own texture; the colour's stays out.
JAGE_TEST(shadergraph, the_textures_of_a_cutouts_alpha_are_named) {
    sg::Graph sub;
    sub.kind = sg::GraphKind::SubGraph;
    sub.name = "red_of";
    std::string error, in, get, take, out;
    JAGE_CHECK(sg::add_property(sub, "texture2d", "Sheet", "_Sheet", in, error));
    JAGE_CHECK(sg::add_node(sub, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(in)}}), get, error));
    JAGE_CHECK(sg::add_node(sub, "SampleTexture2D", 0, 0, json::Value(json::Object{}), take, error) && sg::connect(sub, get, 0, take, 1, error));
    const auto port = [](int id, const char* name, const char* type) { return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value(type)}}); };
    json::Value iface(json::Object{{"outputs", json::Value(json::Array{port(1, "Red", "float")})}});
    JAGE_CHECK(sg::add_node(sub, "SubGraphOutput", 0, 0, iface, out, error));
    iface.set("inputs", json::Value(json::Array{port(0, "Sheet", "texture2d")}));
    JAGE_CHECK(sg::connect(sub, take, 4, out, 1, error));
    for (const bool nested : {false, true}) {
        sg::Graph g = sg::new_graph("jage/cutout-slots", sg::TargetMaterial::Lit);
        g.target.alpha_clip = true;
        std::string colour, mask, colour_node, mask_node, colour_read, mask_read, own_read, product, alpha;
        JAGE_CHECK(sg::add_property(g, "texture2d", "Colour", "_Colour", colour, error) && sg::add_property(g, "texture2d", "Cut", "_Cut", mask, error));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(colour)}}), colour_node, error));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(mask)}}), mask_node, error));
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), colour_read, error) && sg::connect(g, colour_node, 0, colour_read, 1, error));
        JAGE_CHECK(sg::connect(g, colour_read, 0, g.fragment_blocks.front(), 0, error));
        int red = 4;
        if (nested) {
            JAGE_CHECK(sg::add_node(g, "SubGraph", 0, 0, json::Value(json::Object{{"subgraph", json::Value("red_of")}, {"interface", iface}}), mask_read, error));
            red = 1;
            JAGE_CHECK(sg::connect(g, mask_node, 0, mask_read, 0, error));
        } else {
            JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), mask_read, error) && sg::connect(g, mask_node, 0, mask_read, 1, error));
        }
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), own_read, error) && sg::add_node(g, "Multiply", 0, 0, json::Value(json::Object{}), product, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::connect(g, mask_read, red, product, 0, error) && sg::connect(g, own_read, 7, product, 1, error) && sg::connect(g, product, 2, alpha, 0, error));
        sg::GenerateOptions options;
        options.resolve_subgraph = [&](const std::string&, sg::Graph& to, std::string&) { to = sub; return true; };
        const auto made = sg::generate(g, options);
        for (const std::string& e : made.errors) std::printf("    %s\n", e.c_str());
        JAGE_CHECK(made.ok);
        for (const sg::PropertySlot& s : made.properties) if (s.type == sg::PropertyType::Texture2D) {
            const bool cuts = s.reference == "_Cut" || s.reference.find(own_read) != std::string::npos;
            if (s.cutout != cuts) std::printf("    %s: %s is %s the alpha's\n", nested ? "nested" : "flat", s.reference.c_str(), s.cutout ? "marked as" : "not marked as");
            JAGE_CHECK(s.cutout == cuts);
        }
        JAGE_CHECK(std::ranges::count_if(made.properties, [](const sg::PropertySlot& s) { return s.cutout; }) == 2);
        for (const auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
            options.domain = domain;
            const auto shader = sg::generate(g, options);
            const auto first = shader.source.find("SGSurface graph_shadow_mask(");
            JAGE_CHECK(shader.ok && first != std::string::npos);
            if (first == std::string::npos) continue;
            const auto body = shader.source.substr(first, shader.source.find("\n}", first) - first);
            JAGE_CHECK(body.find("_Cut") != std::string::npos && body.find("_Colour") == std::string::npos);
            JAGE_CHECK(shader.source.find("graph_shadow_mask(sg_surface_inputs(sg_shadow_sample(") != std::string::npos);
            JAGE_CHECK(shader.source.find("graph_shadow_mask(sg_surface_inputs(input, front))") != std::string::npos);
        }
        const auto at = made.source.find("surface.alpha_footprint = max(");
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) continue;
        const std::string line = made.source.substr(at, made.source.find('\n', at) - at);
        JAGE_CHECK(line.contains(own_read) && line.contains(nested ? mask_read : mask_node) && !line.contains("property_" + colour_node + "_"));
        JAGE_CHECK(line.contains(".transformed_uv(") && line.contains(".texel_size.zw"));
        JAGE_CHECK(made.source.contains("out float footprint_1") == nested);
    }
}

JAGE_TEST(shadergraph, keywords_are_compile_time_constants_one_program_per_variant) {
    sg::Graph g = sg::new_graph("keywords", sg::TargetMaterial::Unlit);
    std::string kw, node, error;
    JAGE_CHECK(sg::add_keyword(g, "boolean", "Glow", "_GLOW", kw, error));
    json::Object s;
    s.emplace_back("keyword", json::Value(kw));
    JAGE_CHECK(sg::add_node(g, "Keyword", 0, 0, json::Value(std::move(s)), node, error));
    std::string on, off;
    JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, json::Value(json::Object{}), on, error) && sg::add_node(g, "Vector3", 0, 0, json::Value(json::Object{}), off, error));
    json::Array one;
    one.push_back(num(1));
    JAGE_CHECK(sg::set_input(g, on, 1, json::Value(one), error));
    JAGE_CHECK(sg::connect(g, on, 0, node, 1, error) && sg::connect(g, off, 0, node, 2, error));
    JAGE_CHECK(sg::connect(g, node, 0, g.fragment_blocks.front(), 0, error));
    sg::GenerateOptions o0, o1;
    o1.keywords["_GLOW"] = 1;
    const sg::GeneratedShader glow_off = sg::generate(g, o0), glow_on = sg::generate(g, o1);
    JAGE_CHECK(glow_off.ok && glow_on.ok && glow_off.source != glow_on.source);
    JAGE_CHECK(glow_off.source.find("static const int _GLOW = 0;") != std::string::npos && glow_on.source.find("static const int _GLOW = 1;") != std::string::npos);
    JAGE_CHECK(glow_off.source.find("#define _GLOW") == std::string::npos);
    JAGE_CHECK(glow_on.keywords.size() == 1 && glow_on.keywords[0].first == "_GLOW" && glow_on.keywords[0].second == 1);
}

// ---- editing ------------------------------------------------------------------------------------

JAGE_TEST(shadergraph, editing_operations_validate_and_leave_the_graph_unchanged_on_error) {
    sg::Graph g = sg::new_graph("edit", sg::TargetMaterial::Lit);
    const std::string before = g.write();
    std::string id, error;
    JAGE_CHECK(!sg::add_node(g, "NoSuchNode", 0, 0, json::Value(json::Object{}), id, error) && error.find("NoSuchNode") != std::string::npos);
    JAGE_CHECK(g.write() == before);
    std::string mul, tex, prop;
    JAGE_CHECK(sg::add_node(g, "Multiply", 10, 20, json::Value(json::Object{}), mul, error));
    JAGE_CHECK(sg::add_node(g, "Texture2DAsset", 0, 0, json::Value(json::Object{}), tex, error));
    // a texture does not go into a vector port
    const std::string mid = g.write();
    JAGE_CHECK(!sg::connect(g, tex, 0, mul, 0, error) && g.write() == mid);
    // unknown setting values are rejected
    std::string blend;
    JAGE_CHECK(sg::add_node(g, "Blend", 0, 0, json::Value(json::Object{}), blend, error));
    JAGE_CHECK(!sg::set_setting(g, blend, "mode", json::Value("NoSuchMode"), error));
    JAGE_CHECK(sg::set_setting(g, blend, "mode", json::Value("Screen"), error) && g.find_node(blend)->setting("mode") == "Screen");
    // properties: a Property node reads one; removing the property is refused while a node reads it
    JAGE_CHECK(sg::add_property(g, "color", "Tint", "_Tint", prop, error));
    json::Object ps;
    ps.emplace_back("property", json::Value(prop));
    std::string pnode;
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(ps)), pnode, error));
    JAGE_CHECK(sg::connect(g, pnode, 0, mul, 0, error));
    JAGE_CHECK(sg::connect(g, mul, 2, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::generate(g, {}).ok);
    JAGE_CHECK(sg::move_node(g, mul, 5, 6, error) && g.find_node(mul)->x == 5);
    // removing a node removes its edges
    JAGE_CHECK(sg::remove_node(g, mul, error));
    for (const sg::Edge& e : g.edges) JAGE_CHECK(e.from_node != mul && e.to_node != mul);
    // blocks are not removable through remove_node's ordinary path once they hold the stack's last BaseColor
    JAGE_CHECK(sg::set_target(g, "surface", json::Value("transparent"), error) && g.target.surface == sg::SurfaceType::Transparent);
    JAGE_CHECK(!sg::set_target(g, "surface", json::Value("glass"), error));
    // the depth-normals prepass: in by default and then not in the file, out when the target says so
    JAGE_CHECK(g.target.depth_normals && g.to_json().find("target")->find("depth_normals") == nullptr);
    JAGE_CHECK(sg::set_target(g, "depth_normals", json::Value(false), error) && !g.target.depth_normals && g.to_json().find("target")->find("depth_normals") != nullptr);
    sg::Graph unlit = sg::new_graph("unlit-fog", sg::TargetMaterial::Unlit);
    JAGE_CHECK(unlit.target.fog && unlit.to_json().find("target")->find("fog")->as_bool());
    sg::Graph unlit_roundtrip;
    JAGE_CHECK(unlit_roundtrip.from_json(unlit.to_json(), error));
    JAGE_CHECK(unlit_roundtrip.to_json().find("target")->find("fog") != nullptr);
    const sg::GeneratedShader on_mesh = sg::generate(unlit_roundtrip, {});
    JAGE_CHECK(on_mesh.ok && on_mesh.source.find("sg_forward_unlit(input, front, surface, kSGBlocks, true)") != std::string::npos);
    sg::GenerateOptions terrain_opts;
    terrain_opts.domain = sg::ShaderDomain::Terrain;
    const sg::GeneratedShader on_terrain = sg::generate(unlit_roundtrip, terrain_opts);
    JAGE_CHECK(on_terrain.ok && on_terrain.source.find("sg_terrain_forward_unlit(i.position, i.world_position, i.clip_now, i.clip_prev, surface, true)") != std::string::npos);
    sg::GenerateOptions holes_opts;
    holes_opts.domain = sg::ShaderDomain::TerrainHoles;
    const sg::GeneratedShader on_holes = sg::generate(unlit_roundtrip, holes_opts);
    const std::size_t holes_fn = on_holes.source.find("fsTerrainHoles(");
    JAGE_CHECK(on_holes.ok && holes_fn != std::string::npos
               && on_holes.source.find("sg_terrain_forward_unlit(i.position, i.world_position, i.clip_now, i.clip_prev, surface, true)", holes_fn) != std::string::npos);
    std::string hpath, hreport;
    JAGE_CHECK(sg::write_generated(on_holes, hpath, error));
    JAGE_CHECK(sg::compile_generated(hpath, "metal", "", hreport, error, sg::ShaderDomain::TerrainHoles));
    JAGE_CHECK(hreport.find("diagnostics") == std::string::npos);
    hreport.clear();
    JAGE_CHECK(sg::compile_generated(hpath, "spirv", "low", hreport, error, sg::ShaderDomain::TerrainHoles));
    JAGE_CHECK(hreport.find("diagnostics") == std::string::npos && hreport.find("s, 1 non-uniform") == std::string::npos);
    std::size_t hcount = 0;
    for (std::size_t at = hreport.find(" 0 non-uniform"); at != std::string::npos; at = hreport.find(" 0 non-uniform", at + 1)) ++hcount;
    JAGE_CHECK(hcount == sg::entry_points(sg::ShaderDomain::TerrainHoles).size() + sg::debug_entry_points(sg::ShaderDomain::TerrainHoles).size());
    JAGE_CHECK(sg::set_target(unlit, "fog", json::Value(false), error));
    JAGE_CHECK(unlit_roundtrip.from_json(unlit.to_json(), error) && !unlit_roundtrip.target.fog);
    const auto off_mesh = sg::generate(unlit_roundtrip, {});
    JAGE_CHECK(off_mesh.ok && off_mesh.source.contains("sg_forward_unlit(input, front, surface, kSGBlocks)"));
}

JAGE_TEST(shadergraph, missing_fog_keeps_the_old_picture_and_names_the_switch_once) {
    auto doc = sg::new_graph("night-sky", sg::TargetMaterial::Unlit).to_json();
    JAGE_CHECK(doc.find("target")->erase("fog"));
    std::string error;
    sg::Graph graph;
    int count = 0;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.message.contains("Shader Graphs/night-sky") && d.message.contains("\"fog\": true")) ++*static_cast<int*>(user);
    }, &count, nullptr);
    JAGE_CHECK(graph.from_json(doc, error) && !graph.target.fog);
    JAGE_CHECK(graph.from_json(doc, error) && !graph.target.fog);
    const auto saved = graph.to_json();
    JAGE_CHECK(saved.find("target")->find("fog") && !saved.find("target")->find("fog")->as_bool());
    JAGE_CHECK(graph.from_json(saved, error) && !graph.target.fog);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(count == 1);
}

// ---- graph materials ----------------------------------------------------------------------------

JAGE_TEST(shadergraph, the_material_schema_carries_the_graphs_properties_and_surface_options) {
    const sg::Graph master = load("panel");
    const jage::schema::Type* t = sg::register_material_schema(master, "panel.shadergraph.json");
    JAGE_CHECK(t != nullptr && sg::material_schema_name("panel.shadergraph.json") == "ShaderGraph:panel.shadergraph.json");
    // _BaseMap_ST: only with the property's use_tiling_offset, which panel's textures leave off
    auto has = [&](std::string_view f) { for (const jage::schema::Field& x : t->fields) if (x.name == f) return true; return false; };
    JAGE_CHECK(has("_PanelTint") && !has("_BaseMap_ST") && has("_Surface") && has("_Blend") && has("_AlphaClip") && has("_Cull") && has("_ReceiveShadows") && has("_CastShadows"));
    const json::Value mat = sg::default_material(master, "panel.shadergraph.json", "M");
    JAGE_CHECK(mat.find("shader")->as_string() == "ShaderGraph" && mat.find("graph")->as_string() == "panel.shadergraph.json");
    // overrides: the material's surface options win when the graph allows them
    json::Object props;
    props.emplace_back("_Surface", json::Value("transparent"));
    props.emplace_back("_Cull", json::Value("both"));
    props.emplace_back("_CastShadows", json::Value(false));
    const sg::MaterialOptions o = sg::material_options(master, json::Value(props));
    JAGE_CHECK(o.surface == sg::SurfaceType::Transparent && o.face == sg::RenderFace::Both && !o.cast_shadows && o.material == sg::TargetMaterial::Lit);
    // a graph without overrides keeps its own options
    const sg::Graph additive = load("flash");
    const sg::MaterialOptions a = sg::material_options(additive, json::Value(props));
    JAGE_CHECK(a.surface == sg::SurfaceType::Transparent && a.blend == sg::AlphaMode::Additive && a.material == sg::TargetMaterial::Unlit && a.cast_shadows);
    // colour defaults are linearised (non-HDR); HDR colours stay as they are
    for (const sg::Property& pr : master.properties)
        if (pr.type == sg::PropertyType::Color && !pr.hdr && pr.value[0] > 0.05f && pr.value[0] < 0.95f) { JAGE_CHECK(sg::material_property_value(pr, json::Value(json::Object{}))[0] < pr.value[0]); break; }
    JAGE_CHECK(std::fabs(sg::srgb_to_linear(0.5f) - 0.21404114f) < 1e-5f);
}

// ---- the low profile -------------------------------------------------------------------------

JAGE_TEST(shadergraph, every_test_graph_compiles_for_desktop_and_the_low_profile) {
    const char* const kProfiles[] = {"", "low"};
    for (std::size_t gi = 0; gi < kGraphs.size(); ++gi) {
        const std::string& name = kGraphs[gi];
        const sg::GeneratedShader gen = sg::generate(load(name), {});
        std::string path, error, report;
        JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
        for (std::size_t pi = 0; pi < 2; ++pi) {
            if (!swept({gi, pi}, {kGraphs.size(), 2})) continue;
            const char* profile = kProfiles[pi];
            report.clear();
            const bool ok = sg::compile_generated(path, "spirv", profile, report, error);
            if (!ok) std::printf("    %s %s: %s\n", name.c_str(), profile, error.c_str());
            JAGE_CHECK(ok);
            JAGE_CHECK(report.find("diagnostics") == std::string::npos);
            // every handle is read at the draw's material: no non-uniform resource index (the low profile's rule)
            JAGE_CHECK(report.find(" 0 non-uniform") != std::string::npos && report.find("s, 1 non-uniform") == std::string::npos);
            std::size_t count = 0;
            for (std::size_t at = report.find(" 0 non-uniform"); at != std::string::npos; at = report.find(" 0 non-uniform", at + 1)) ++count;
            JAGE_CHECK(count == sg::entry_points().size() + sg::debug_entry_points().size());
        }
        // fsDepthNormals with JAGE_PREPASS_LAYERS writes a third target (the rendering layers of decals)
        for (std::size_t pi = 0; pi < 2; ++pi) {
            if (!swept({gi, pi}, {2, 2})) continue;
            const char* profile = kProfiles[pi];
            jage::shaders::CompileRequest req;
            req.source_path = path;
            req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
            req.entry = "fsDepthNormals";
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::Spirv;
            req.profile = profile;
            req.defines = {"JAGE_PREPASS_LAYERS=1"};
            req.disabled_warnings = sg::generated_disabled_warnings();
            const jage::shaders::CompileResult r = jage::shaders::compile(req);
            if (!r.ok) std::printf("    %s %s layers: %s\n", name.c_str(), profile, r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            // SGPush has one size on every target: the renderer writes one block (GpuDrawPush) for every backend
            const auto push_size = [](const jage::shaders::CompileResult& c) { for (const jage::shaders::Binding& b : c.bindings) if (b.name == "gPush") return b.size; return 0u; };
            for (const jage::shaders::Target t : {jage::shaders::Target::Metal, jage::shaders::Target::Hlsl}) {
                req.target = t;
                const jage::shaders::CompileResult other = jage::shaders::compile(req);
                if (other.ok && push_size(other) != push_size(r)) std::printf("    %s %s: push block %u bytes on Vulkan, %u on %s\n", name.c_str(), profile, push_size(r), push_size(other), std::string(jage::shaders::target_name(t)).c_str());
                JAGE_CHECK(other.ok && push_size(r) == 48 && push_size(other) == push_size(r));
            }
        }
    }
}

// The generator's code compiles for the GL device (3.3): every test graph on meshes, one on both terrain domains
JAGE_TEST(shadergraph, every_test_graph_compiles_to_glsl_es_in_its_domains) {
    for (const std::string& name : kGraphs) {
        for (const sg::ShaderDomain domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Terrain, sg::ShaderDomain::TerrainHoles}) {
            if ((domain != sg::ShaderDomain::Mesh || jage::test::sanitized()) && name != "panel") continue;
            sg::GenerateOptions options;
            options.domain = domain;
            const sg::GeneratedShader gen = sg::generate(load(name), options);
            std::string path, error, report;
            JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
            const bool ok = sg::compile_generated(path, "glsl-es", "", report, error, domain);
            if (!ok) std::printf("    %s domain %d: %s\n", name.c_str(), static_cast<int>(domain), error.c_str());
            JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
            std::size_t count = 0;
            for (std::size_t at = report.find(" 0 non-uniform"); at != std::string::npos; at = report.find(" 0 non-uniform", at + 1)) ++count;
            JAGE_CHECK(count == sg::entry_points(domain).size() + sg::debug_entry_points(domain).size());
        }
    }
}

// On WGSL a lit graph's 2D units leave room for the pass textures under WebGPU's 16 a stage (manual 07, "Pass textures")
JAGE_TEST(shadergraph, every_fixture_graph_compiles_to_wgsl_in_its_domains) {
    for (const std::string& name : kGraphs) {
        for (const sg::ShaderDomain domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Terrain, sg::ShaderDomain::TerrainHoles}) {
            if ((domain != sg::ShaderDomain::Mesh || jage::test::sanitized()) && name != "S_Master") continue;
            sg::GenerateOptions options;
            options.domain = domain;
            const sg::GeneratedShader gen = sg::generate(load(name), options);
            std::string path, error, report;
            JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
            const bool ok = sg::compile_generated(path, "wgsl", "", report, error, domain);
            if (!ok) std::printf("    %s domain %d: %s\n", name.c_str(), static_cast<int>(domain), error.c_str());
            JAGE_CHECK(ok);
        }
    }
}

// Bug: only the mesh domain had the lying snow's code, so a terrain graph's form with it did not compile; the wetness is written the same
JAGE_TEST(shadergraph, a_lit_graph_compiles_with_the_lying_snow_and_the_wetness_in_every_domain) {
    const sg::Graph lit = sg::new_graph("snow-lit", sg::TargetMaterial::Lit);
    struct Case { sg::ShaderDomain domain; const char* entry; };
    for (const Case& c : {Case{sg::ShaderDomain::Mesh, "fsMain"}, Case{sg::ShaderDomain::Terrain, "fsTerrain"}, Case{sg::ShaderDomain::TerrainHoles, "fsTerrainHoles"}}) {
        sg::GenerateOptions options;
        options.domain = c.domain;
        const sg::GeneratedShader gen = sg::generate(lit, options);
        std::string path, error;
        JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
        // every new graph has a Position block; without an input it moves nothing, and the snow's patches stay on the surface
        JAGE_CHECK((gen.blocks & sg::kBlockMoves) == 0u && (c.domain != sg::ShaderDomain::Mesh || (gen.blocks & sg::kBlockPosition) != 0u));
        for (int on = 0; on < 3; ++on) {
            jage::shaders::CompileRequest req;
            req.source_path = path;
            req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
            req.entry = c.entry;
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::Metal;
            if (c.domain != sg::ShaderDomain::Mesh) req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
            if (on != 0) req.defines.emplace_back(on == 1 ? "JAGE_SNOW=1" : "JAGE_WET=1");
            req.disabled_warnings = sg::generated_disabled_warnings();
            const jage::shaders::CompileResult r = jage::shaders::compile(req);
            if (!r.ok) std::printf("    %s: %s\n", c.entry, r.diagnostics.c_str());
            const std::string code(r.code.begin(), r.code.end());
            JAGE_CHECK(r.ok && (code.find("snow_on") != std::string::npos) == (on == 1) && (code.find("wet_surface") != std::string::npos) == (on == 2));
        }
    }
}

// A generated file's play entries hold no debug view and its Debug entries hold them (manual 15, "Debug views"); an unlit graph's
// Debug entry makes its play entry's call, so the renderer asks every graph's Debug entry alike.
JAGE_TEST(shadergraph, a_generated_file_holds_the_debug_views_in_its_debug_entries_only) {
    const sg::Graph lit = sg::new_graph("debug-lit", sg::TargetMaterial::Lit), unlit = sg::new_graph("debug-unlit", sg::TargetMaterial::Unlit);
    struct Case { sg::ShaderDomain domain; const char* play; const char* debug; const char* call; };
    const Case kCases[] = {{sg::ShaderDomain::Mesh, "fsMain", "fsMainDebug", "sg_forward_lit"},
                           {sg::ShaderDomain::Terrain, "fsTerrain", "fsTerrainDebug", "sg_terrain_forward_lit"},
                           {sg::ShaderDomain::TerrainHoles, "fsTerrainHoles", "fsTerrainHolesDebug", "sg_terrain_forward_lit"}};
    // an entry's text: from its name to the next entry
    auto body = [](const std::string& source, const char* entry) {
        const std::size_t at = source.find(std::string(" ") + entry + "(");
        if (at == std::string::npos) return std::string();
        const std::size_t next = source.find("[shader(", at);
        return source.substr(at, next == std::string::npos ? std::string::npos : next - at);
    };
    for (const Case& c : kCases) {
        const std::span<const sg::EntryPoint> debug = sg::debug_entry_points(c.domain);
        JAGE_CHECK(debug.size() == 1 && debug[0].name == c.debug && !debug[0].vertex);
        for (const sg::EntryPoint& e : sg::entry_points(c.domain)) JAGE_CHECK(e.name != c.debug);
        const auto cap = sg::capture_entry_points(c.domain);
        JAGE_CHECK((c.domain == sg::ShaderDomain::Mesh) ? (cap.size() == 2) : cap.empty());
        for (const sg::EntryPoint& ce : cap) for (const sg::EntryPoint& e : sg::entry_points(c.domain)) JAGE_CHECK(e.name != ce.name);
        sg::GenerateOptions options;
        options.domain = c.domain;
        const sg::GeneratedShader lg = sg::generate(lit, options), ug = sg::generate(unlit, options);
        JAGE_CHECK(lg.ok && ug.ok);
        const std::string lp = body(lg.source, c.play), ld = body(lg.source, c.debug), up = body(ug.source, c.play), ud = body(ug.source, c.debug);
        JAGE_CHECK(lp.find(std::string(" ") + c.call + "(") != std::string::npos && lp.find("_debug(") == std::string::npos);
        JAGE_CHECK(ld.find(std::string(" ") + c.call + "_debug(") != std::string::npos);
        JAGE_CHECK(!up.empty() && !ud.empty() && ud.substr(ud.find('(')) == up.substr(up.find('(')));
        // compiled for Metal: the views are in the Debug entry's code only
        std::string path, error;
        JAGE_CHECK(sg::write_generated(lg, path, error));
        for (const auto& [entry, expect] : {std::pair{c.play, false}, std::pair{c.debug, true}}) {
            jage::shaders::CompileRequest req;
            req.source_path = path;
            req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
            req.entry = entry;
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::Metal;
            if (c.domain != sg::ShaderDomain::Mesh) req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
            req.disabled_warnings = sg::generated_disabled_warnings();
            const jage::shaders::CompileResult r = jage::shaders::compile(req);
            const bool views = r.ok && std::string(r.code.begin(), r.code.end()).find("debug_color") != std::string::npos;
            if (!r.ok || views != expect) std::printf("    %s %s: %s\n", entry, r.ok ? (views ? "carries the debug views" : "lacks the debug views") : "did not compile", r.diagnostics.c_str());
            JAGE_CHECK(r.ok && views == expect);
        }
    }
}

// A generated graph's forward entry writes the motion target's four channels at location 1 (manual 15, "Temporal anti-aliasing"), as
// the library's forward fragments do (shaders vulkan the_forward_fragments_write_four_motion_channels).
JAGE_TEST(shadergraph, a_generated_forward_entry_writes_four_motion_channels) {
    const sg::GeneratedShader gen = sg::generate(load(kGraphs[0]), {});
    std::string path, error;
    JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
    jage::shaders::CompileRequest req;
    req.source_path = path;
    req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
    req.entry = "fsMain";
    req.stage = jage::shaders::Stage::Fragment;
    req.target = jage::shaders::Target::Spirv;
    req.defines = {"JAGE_FORWARD_MOTION=1"};
    req.disabled_warnings = sg::generated_disabled_warnings();
    const jage::shaders::CompileResult r = jage::shaders::compile(req);
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.diagnostics.c_str()); return; }
    std::vector<std::uint32_t> w(r.code.size() / 4);
    std::memcpy(w.data(), r.code.data(), w.size() * 4);
    std::map<std::uint32_t, std::uint32_t> variable_type, pointee, vector_size, locations;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t op = w[at] & 0xFFFFu;
        if (op == 59 && w[at + 3] == 3) variable_type[w[at + 2]] = w[at + 1];
        if (op == 32) pointee[w[at + 1]] = w[at + 3];
        if (op == 23) vector_size[w[at + 1]] = w[at + 3];
        if (op == 71 && w[at + 2] == 30) locations[w[at + 1]] = w[at + 3];
    }
    std::uint32_t channels = 0;
    for (const auto& [id, at] : locations)
        if (at == 1 && variable_type.contains(id)) channels = vector_size[pointee[variable_type[id]]];
    std::printf("    %s's fsMain with the motion targets: %u channels at location 1\n", kGraphs[0].c_str(), channels);
    JAGE_CHECK(channels == 4);
}

JAGE_TEST(shadergraph, texture_arrays_cubemaps_and_3d_textures_compile) {
    sg::Graph g = sg::new_graph("textures", sg::TargetMaterial::Lit);
    std::string error, layers, cube, volume, pl, pc, pv, sl, sc, sv, sv_lod, vblk, interp;
    auto prop_node = [&](const std::string& prop) { json::Object s; s.emplace_back("property", json::Value(prop)); std::string id; JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(s)), id, error)); return id; };
    JAGE_CHECK(sg::add_property(g, "texture2d_array", "Layers", "_Layers", layers, error));
    JAGE_CHECK(sg::add_property(g, "cubemap", "Sky", "_Sky", cube, error));
    JAGE_CHECK(sg::add_property(g, "texture3d", "Volume", "_Volume", volume, error));
    pl = prop_node(layers); pc = prop_node(cube); pv = prop_node(volume);
    JAGE_CHECK(sg::add_node(g, "SampleTexture2DArray", 0, 0, json::Value(json::Object{}), sl, error) && sg::connect(g, pl, 0, sl, 1, error));
    JAGE_CHECK(sg::add_node(g, "SampleCubemap", 0, 0, json::Value(json::Object{}), sc, error) && sg::connect(g, pc, 0, sc, 1, error));
    JAGE_CHECK(sg::add_node(g, "SampleTexture3D", 0, 0, json::Value(json::Object{}), sv, error) && sg::connect(g, pv, 0, sv, 1, error));
    {
        json::Object ls; ls.emplace_back("mip_mode", json::Value("lod"));
        JAGE_CHECK(sg::add_node(g, "SampleTexture3D", 0, 0, json::Value(std::move(ls)), sv_lod, error) && sg::connect(g, pv, 0, sv_lod, 1, error));
        JAGE_CHECK(sg::add_block(g, "VertexDescription.Vol#4", vblk, error) && sg::connect(g, sv_lod, 0, vblk, 0, error));
        json::Object cs; cs.emplace_back("block", json::Value("Vol")); cs.emplace_back("width", json::Value(4));
        JAGE_CHECK(sg::add_node(g, "CustomInterpolator", 0, 0, json::Value(std::move(cs)), interp, error));
    }
    std::string base, emission, alpha, smoothness;
    for (const std::string& b : g.fragment_blocks) {
        const std::string d = g.find_node(b)->setting("descriptor");
        if (d == "SurfaceDescription.BaseColor") base = b;
        if (d == "SurfaceDescription.Emission") emission = b;
        if (d == "SurfaceDescription.Smoothness") smoothness = b;
    }
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::connect(g, sl, 0, base, 0, error) && sg::connect(g, sc, 0, emission, 0, error) && sg::connect(g, sv, 8, alpha, 0, error) && sg::connect(g, interp, 0, smoothness, 0, error));
    const sg::GeneratedShader gen = sg::generate(g, {});
    JAGE_CHECK(gen.ok && (gen.requirements & sg::kNeedsTextureArrays) != 0 && (gen.requirements & sg::kNeedsTexture3D) != 0);
    JAGE_CHECK(gen.source.find("import shadergraph_array;") != std::string::npos && gen.source.find("import shadergraph_volume;") != std::string::npos);
    JAGE_CHECK(gen.source.find("sg_sample_texture3d(") != std::string::npos && gen.source.find("sg_sample_texture3d_lod(") != std::string::npos);
    JAGE_CHECK(gen.source.find("#define JAGE_SLOTS_2D 9") != std::string::npos && gen.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
    JAGE_CHECK(gen.issues.empty());
    std::string path, report;
    JAGE_CHECK(sg::write_generated(gen, path, error));
    for (const char* profile : {"", "low"}) {
        report.clear();
        const bool ok = sg::compile_generated(path, "spirv", profile, report, error);
        if (!ok) std::printf("    %s: %s\n", profile, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
    // on GL arrays and one 3D texture take units of their own: 2D 9, array 3, cube 1, 3D 1
    for (const char* target : {"metal", "glsl-es"}) {
        report.clear();
        const bool ok = sg::compile_generated(path, target, "", report, error);
        if (!ok) std::printf("    %s: %s\n", target, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
    // a 3D-only graph with 1 volume takes 12 2D, 1 cube, 1 3D without pulling in texture arrays
    sg::Graph vol_only = sg::new_graph("volume-only", sg::TargetMaterial::Unlit);
    std::string vp, vpn, vs, vb;
    JAGE_CHECK(sg::add_property(vol_only, "texture3d", "Volume", "_Volume", vp, error));
    { json::Object s; s.emplace_back("property", json::Value(vp)); JAGE_CHECK(sg::add_node(vol_only, "Property", 0, 0, json::Value(std::move(s)), vpn, error)); }
    JAGE_CHECK(sg::add_node(vol_only, "SampleTexture3D", 0, 0, json::Value(json::Object{}), vs, error) && sg::connect(vol_only, vpn, 0, vs, 1, error));
    for (const std::string& b : vol_only.fragment_blocks) if (vol_only.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") vb = b;
    JAGE_CHECK(sg::connect(vol_only, vs, 0, vb, 0, error));
    const sg::GeneratedShader vgen = sg::generate(vol_only, {});
    JAGE_CHECK(vgen.ok && vgen.issues.empty() && (vgen.requirements & sg::kNeedsTexture3D) != 0 && (vgen.requirements & sg::kNeedsTextureArrays) == 0);
    JAGE_CHECK(vgen.source.find("import shadergraph_volume;") != std::string::npos && vgen.source.find("import shadergraph_array;") == std::string::npos);
    JAGE_CHECK(vgen.source.find("#define JAGE_SLOTS_2D 12") != std::string::npos && vgen.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
    std::string vpath;
    JAGE_CHECK(sg::write_generated(vgen, vpath, error));
    for (const auto& [target, profile] : std::vector<std::pair<const char*, const char*>>{{"spirv", ""}, {"spirv", "low"}, {"glsl-es", ""}}) {
        report.clear();
        const bool ok = sg::compile_generated(vpath, target, profile, report, error);
        if (!ok) std::printf("    vol-only %s/%s: %s\n", target, profile, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
    // terrain domain + 1 volume takes 8 2D, 4 array, 1 cube, 1 3D (slots drops unused layer normals) and compiles across desktop, low, metal, glsl-es and glsl-es-indexed
    sg::GenerateOptions terrain_opts;
    terrain_opts.domain = sg::ShaderDomain::Terrain;
    const sg::GeneratedShader tgen = sg::generate(vol_only, terrain_opts);
    JAGE_CHECK(tgen.ok && tgen.issues.empty());
    JAGE_CHECK(tgen.source.find("#define JAGE_SLOTS_2D 8") != std::string::npos && tgen.source.find("#define JAGE_SLOTS_ARRAY 4") != std::string::npos &&
               tgen.source.find("#define JAGE_SLOTS_CUBE 1") != std::string::npos && tgen.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
    std::string tpath;
    JAGE_CHECK(sg::write_generated(tgen, tpath, error));
    for (const auto& [target, profile] : std::vector<std::pair<const char*, const char*>>{{"spirv", ""}, {"spirv", "low"}, {"metal", ""}, {"glsl-es", ""}, {"glsl-es-indexed", ""}}) {
        report.clear();
        const bool ok = sg::compile_generated(tpath, target, profile, report, error, sg::ShaderDomain::Terrain);
        if (!ok) std::printf("    terrain+3D %s/%s: %s\n", target, profile, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
    // Lit terrain-domain graph with TerrainSurface + Texture3D + Texture2D keeps 8 2D / 4 array / 1 cube / 1 3D on Terrain and TerrainHoles
    {
        sg::Graph lit_t = sg::new_graph("terrain-lit-volume", sg::TargetMaterial::Lit);
        std::string ts, p3, p2, pn3, pn2, s3, s2, m1, m2, base_b;
        JAGE_CHECK(sg::add_node(lit_t, "TerrainSurface", 0, 0, json::Value(json::Object{}), ts, error));
        JAGE_CHECK(sg::add_property(lit_t, "texture3d", "Vol", "_Vol", p3, error) && sg::add_property(lit_t, "texture2d", "Detail", "_Detail", p2, error));
        { json::Object s; s.emplace_back("property", json::Value(p3)); JAGE_CHECK(sg::add_node(lit_t, "Property", 0, 0, json::Value(std::move(s)), pn3, error)); }
        { json::Object s; s.emplace_back("property", json::Value(p2)); JAGE_CHECK(sg::add_node(lit_t, "Property", 0, 0, json::Value(std::move(s)), pn2, error)); }
        JAGE_CHECK(sg::add_node(lit_t, "SampleTexture3D", 0, 0, json::Value(json::Object{}), s3, error) && sg::connect(lit_t, pn3, 0, s3, 1, error));
        JAGE_CHECK(sg::add_node(lit_t, "SampleTexture2D", 0, 0, json::Value(json::Object{}), s2, error) && sg::connect(lit_t, pn2, 0, s2, 1, error));
        JAGE_CHECK(sg::connect(lit_t, ts, 7, s2, 2, error));
        JAGE_CHECK(sg::add_node(lit_t, "Multiply", 0, 0, json::Value(json::Object{}), m1, error) && sg::connect(lit_t, ts, 0, m1, 0, error) && sg::connect(lit_t, s3, 0, m1, 1, error));
        JAGE_CHECK(sg::add_node(lit_t, "Multiply", 0, 0, json::Value(json::Object{}), m2, error) && sg::connect(lit_t, m1, 2, m2, 0, error) && sg::connect(lit_t, s2, 0, m2, 1, error));
        for (const std::string& b : lit_t.fragment_blocks) if (lit_t.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_b = b;
        JAGE_CHECK(sg::connect(lit_t, m2, 2, base_b, 0, error));
        for (const sg::ShaderDomain dom : {sg::ShaderDomain::Terrain, sg::ShaderDomain::TerrainHoles}) {
            sg::GenerateOptions opts;
            opts.domain = dom;
            const sg::GeneratedShader lg = sg::generate(lit_t, opts);
            JAGE_CHECK(lg.ok && lg.issues.empty());
            JAGE_CHECK(lg.source.find("#define JAGE_SLOTS_2D 8") != std::string::npos && lg.source.find("#define JAGE_SLOTS_ARRAY 4") != std::string::npos &&
                       lg.source.find("#define JAGE_SLOTS_CUBE 1") != std::string::npos && lg.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
            std::string lpath;
            JAGE_CHECK(sg::write_generated(lg, lpath, error));
            for (const char* target : {"glsl-es", "glsl-es-indexed"}) {
                report.clear();
                const bool ok = sg::compile_generated(lpath, target, "", report, error, dom);
                if (!ok) std::printf("    terrain-lit+3D %s: %s\n", target, error.c_str());
                JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
            }
        }
        // adding 1 graph Texture2DArray shifts 1 unit from 2D to array: 7 2D / 5 array / 1 cube / 1 3D
        std::string pa, pna, sa, m3;
        JAGE_CHECK(sg::add_property(lit_t, "texture2d_array", "Extra", "_ExtraArr", pa, error));
        { json::Object s; s.emplace_back("property", json::Value(pa)); JAGE_CHECK(sg::add_node(lit_t, "Property", 0, 0, json::Value(std::move(s)), pna, error)); }
        JAGE_CHECK(sg::add_node(lit_t, "SampleTexture2DArray", 0, 0, json::Value(json::Object{}), sa, error) && sg::connect(lit_t, pna, 0, sa, 1, error) && sg::connect(lit_t, ts, 7, sa, 2, error));
        JAGE_CHECK(sg::add_node(lit_t, "Multiply", 0, 0, json::Value(json::Object{}), m3, error) && sg::connect(lit_t, m2, 2, m3, 0, error) && sg::connect(lit_t, sa, 0, m3, 1, error));
        JAGE_CHECK(sg::connect(lit_t, m3, 2, base_b, 0, error));
        const sg::GeneratedShader lag = sg::generate(lit_t, terrain_opts);
        JAGE_CHECK(lag.ok && lag.issues.empty());
        JAGE_CHECK(lag.source.find("#define JAGE_SLOTS_2D 7") != std::string::npos && lag.source.find("#define JAGE_SLOTS_ARRAY 5") != std::string::npos &&
                   lag.source.find("#define JAGE_SLOTS_CUBE 1") != std::string::npos && lag.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
        std::string lapath;
        JAGE_CHECK(sg::write_generated(lag, lapath, error));
        report.clear();
        JAGE_CHECK(sg::compile_generated(lapath, "glsl-es", "", report, error, sg::ShaderDomain::Terrain) && report.find("diagnostics") == std::string::npos);
    }
    // 3 distinct Texture3D properties fit on both mesh (10 2D + 3 3D) and terrain (6 2D + 4 array + 1 cube + 3 3D); a 4th clamps terrain to 3
    auto make_n_volumes = [&](int count) {
        sg::Graph ng = sg::new_graph("n-volumes-" + std::to_string(count), sg::TargetMaterial::Unlit);
        std::string sum_node, base_b;
        for (int i = 0; i < count; ++i) {
            std::string pid, pnode, snode;
            const std::string ref = "_Vol" + std::to_string(i);
            JAGE_CHECK(sg::add_property(ng, "texture3d", "Vol" + std::to_string(i), ref, pid, error));
            { json::Object s; s.emplace_back("property", json::Value(pid)); JAGE_CHECK(sg::add_node(ng, "Property", 0, 0, json::Value(std::move(s)), pnode, error)); }
            JAGE_CHECK(sg::add_node(ng, "SampleTexture3D", 0, 0, json::Value(json::Object{}), snode, error) && sg::connect(ng, pnode, 0, snode, 1, error));
            if (i == 0) sum_node = snode;
            else {
                std::string add;
                JAGE_CHECK(sg::add_node(ng, "Add", 0, 0, json::Value(json::Object{}), add, error));
                JAGE_CHECK(sg::connect(ng, sum_node, i == 1 ? 0 : 2, add, 0, error) && sg::connect(ng, snode, 0, add, 1, error));
                sum_node = add;
            }
        }
        for (const std::string& b : ng.fragment_blocks) if (ng.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_b = b;
        JAGE_CHECK(sg::connect(ng, sum_node, 2, base_b, 0, error));
        return ng;
    };
    const sg::Graph three = make_n_volumes(3);
    const sg::GeneratedShader g3_mesh = sg::generate(three, {});
    JAGE_CHECK(g3_mesh.ok && g3_mesh.issues.empty() && g3_mesh.source.find("#define JAGE_SLOTS_2D 10") != std::string::npos && g3_mesh.source.find("#define JAGE_SLOTS_3D 3") != std::string::npos);
    const sg::GeneratedShader g3_terr = sg::generate(three, terrain_opts);
    JAGE_CHECK(g3_terr.ok && g3_terr.issues.empty() && g3_terr.source.find("#define JAGE_SLOTS_2D 6") != std::string::npos &&
               g3_terr.source.find("#define JAGE_SLOTS_ARRAY 4") != std::string::npos && g3_terr.source.find("#define JAGE_SLOTS_3D 3") != std::string::npos);
    const sg::Graph four = make_n_volumes(4);
    const sg::GeneratedShader g4_terr = sg::generate(four, terrain_opts);
    JAGE_CHECK(g4_terr.ok && g4_terr.source.find("#define JAGE_SLOTS_2D 6") != std::string::npos && g4_terr.source.find("#define JAGE_SLOTS_3D 3") != std::string::npos);
    bool capped = false;
    for (const std::string& i : g4_terr.issues) if (i.find("at most 3 3D texture units") != std::string::npos && i.find("4 3D textures") != std::string::npos) capped = true;
    JAGE_CHECK(capped);
}

// Every mip mode of the two sampling nodes names a function the library has, with the camera's mip bias and without it.
JAGE_TEST(shadergraph, every_mip_mode_of_a_texture_sample_compiles_with_and_without_the_cameras_bias) {
    for (const bool array : {false, true}) for (const bool camera_bias : {true, false}) {
        sg::Graph g = sg::new_graph("mip-modes", sg::TargetMaterial::Unlit);
        std::string error, texture, property, sum;
        json::Object p;
        JAGE_CHECK(sg::add_property(g, array ? "texture2d_array" : "texture2d", "Map", "_Map", texture, error));
        p.emplace_back("property", json::Value(texture));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(p)), property, error));
        for (const char* mode : {"standard", "lod", "bias", "gradient"}) {
            json::Object s;
            s.emplace_back("mip_mode", json::Value(mode));
            s.emplace_back("global_mip_bias", json::Value(camera_bias));
            std::string sample, add;
            JAGE_CHECK(sg::add_node(g, array ? "SampleTexture2DArray" : "SampleTexture2D", 0, 0, json::Value(std::move(s)), sample, error) && sg::connect(g, property, 0, sample, 1, error));
            if (sum.empty()) { sum = sample; continue; }
            JAGE_CHECK(sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), add, error) && sg::connect(g, sum, std::string_view(mode) == "lod" ? 0 : 2, add, 0, error) && sg::connect(g, sample, 0, add, 1, error));
            sum = add;
        }
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, sum, 2, b, 0, error));
        const sg::GeneratedShader gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok && gen.issues.empty());
        const std::string name = array ? "sg_sample_texture2d_array" : "sg_sample_texture2d", plain = camera_bias ? "" : "_plain";
        for (const std::string& call : {name + plain + "(", name + "_lod(", name + plain + "_bias(", name + plain + "_grad("}) JAGE_CHECK(gen.source.find(call) != std::string::npos);
        std::string path;
        JAGE_CHECK(sg::write_generated(gen, path, error));
        for (const char* target : {"spirv", "metal", "glsl-es"}) {
            std::string report;
            const bool ok = sg::compile_generated(path, target, "", report, error);
            if (!ok) std::printf("    %s, %s the camera's bias, %s: %s\n", name.c_str(), camera_bias ? "with" : "without", target, error.c_str());
            JAGE_CHECK(ok);
        }
    }
}

JAGE_TEST(shadergraph, custom_function_with_3d_texture_imports_shadergraph_volume_and_compiles) {
    // 1) String Custom Function with an unconnected Texture3D input port (implicit Texture3D property)
    sg::Graph g = sg::new_graph("custom-3d", sg::TargetMaterial::Unlit);
    json::Value s = json::Value(json::Object{});
    s.set("function", json::Value("SampleVol"));
    s.set("source_type", json::Value("string"));
    s.set("body", json::Value("Out = sg_sample_texture3d(Vol.handle, Vol.sampler, float3(0.5, 0.5, 0.5)).rgb;"));
    json::Array ins, outs;
    { json::Value i = json::Value(json::Object{}); i.set("id", json::Value(1)); i.set("name", json::Value("Vol")); i.set("type", json::Value("texture3d")); ins.push_back(i); }
    { json::Value o = json::Value(json::Object{}); o.set("id", json::Value(0)); o.set("name", json::Value("Out")); o.set("type", json::Value("vector3")); outs.push_back(o); }
    s.set("inputs", json::Value(std::move(ins)));
    s.set("outputs", json::Value(std::move(outs)));
    std::string node, base, error, path, report;
    JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, s, node, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
    JAGE_CHECK(sg::connect(g, node, 0, base, 0, error));
    const sg::GeneratedShader gen = sg::generate(g, {});
    JAGE_CHECK(gen.ok && gen.issues.empty() && (gen.requirements & sg::kNeedsTexture3D) != 0);
    JAGE_CHECK(gen.source.find("import shadergraph_volume;") != std::string::npos && gen.source.find("#define JAGE_SLOTS_3D 1") != std::string::npos);
    JAGE_CHECK(sg::write_generated(gen, path, error));
    for (const char* target : {"metal", "glsl-es"}) {
        report.clear();
        const bool ok = sg::compile_generated(path, target, "", report, error);
        if (!ok) std::printf("    custom 3D %s: %s\n", target, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
    // 2) String Custom Function with no Texture3D port whose body references SGTexture3D directly
    sg::Graph g2 = sg::new_graph("custom-3d-body", sg::TargetMaterial::Unlit);
    json::Value s2 = json::Value(json::Object{});
    s2.set("function", json::Value("BodyVol"));
    s2.set("source_type", json::Value("string"));
    s2.set("body", json::Value("SGTexture3D v = sg_texture3d(0u, 0u); Out = sg_sample_texture3d(v.handle, v.sampler, float3(0.5, 0.5, 0.5)).rgb;"));
    json::Array outs2;
    { json::Value o = json::Value(json::Object{}); o.set("id", json::Value(0)); o.set("name", json::Value("Out")); o.set("type", json::Value("vector3")); outs2.push_back(o); }
    s2.set("inputs", json::Value(json::Array{}));
    s2.set("outputs", json::Value(std::move(outs2)));
    std::string node2, base2, path2;
    JAGE_CHECK(sg::add_node(g2, "CustomFunction", 0, 0, s2, node2, error));
    for (const std::string& b : g2.fragment_blocks) if (g2.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base2 = b;
    JAGE_CHECK(sg::connect(g2, node2, 0, base2, 0, error));
    const sg::GeneratedShader gen2 = sg::generate(g2, {});
    JAGE_CHECK(gen2.ok && gen2.issues.empty() && (gen2.requirements & sg::kNeedsTexture3D) != 0 && gen2.source.find("import shadergraph_volume;") != std::string::npos);
    JAGE_CHECK(sg::write_generated(gen2, path2, error));
    for (const char* target : {"metal", "glsl-es"}) {
        report.clear();
        const bool ok = sg::compile_generated(path2, target, "", report, error);
        if (!ok) std::printf("    custom 3D body %s: %s\n", target, error.c_str());
        JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
    }
}

JAGE_TEST(shadergraph, custom_interpolators_carry_vertex_values_to_the_fragment_stage) {
    sg::Graph g = sg::new_graph("interp", sg::TargetMaterial::Unlit);
    std::string block, pos, node, base, error;
    JAGE_CHECK(sg::add_block(g, "VertexDescription.Wave#3", block, error));
    JAGE_CHECK(!sg::add_block(g, "SurfaceDescription.Wave#3", node, error));  // custom interpolators are vertex blocks
    json::Object ps; ps.emplace_back("space", json::Value("world"));
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::connect(g, pos, 0, block, 0, error));
    json::Object s; s.emplace_back("block", json::Value("Wave")); s.emplace_back("width", json::Value(3));
    JAGE_CHECK(sg::add_node(g, "CustomInterpolator", 0, 0, json::Value(std::move(s)), node, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
    JAGE_CHECK(sg::connect(g, node, 0, base, 0, error));
    const sg::GeneratedShader gen = sg::generate(g, {});
    JAGE_CHECK(gen.ok && gen.source.find("vertex.custom0 = ") != std::string::npos && gen.source.find("inputs.custom0.xyz") != std::string::npos);
    std::string path, report;
    JAGE_CHECK(sg::write_generated(gen, path, error));
    for (const char* profile : {"", "low"}) JAGE_CHECK(sg::compile_generated(path, "spirv", profile, report, error));
    // the round trip keeps the block's width
    sg::Graph back;
    json::Value v;
    json::ParseError perr;
    JAGE_CHECK(json::parse(g.write(), v, perr) && back.from_json(v, error) && back.write() == g.write() && sg::custom_interpolator_slot(back, "Wave") == 0);
}

JAGE_TEST(shadergraph, stencil_state_round_trips_through_json_and_material_options) {
    sg::Graph g = sg::new_graph("stencil-graph", sg::TargetMaterial::Lit);
    g.target.stencil_compare = sg::StencilCompare::Always;
    g.target.stencil_ref = 12;
    g.target.stencil_read_mask = 0x0F;
    g.target.stencil_write_mask = 0xF0;
    g.target.stencil_pass = sg::StencilOp::Replace;
    g.target.stencil_fail = sg::StencilOp::Zero;
    g.target.stencil_depth_fail = sg::StencilOp::IncClamp;
    sg::Graph back;
    json::Value v;
    json::ParseError perr;
    std::string error;
    JAGE_CHECK(json::parse(g.write(), v, perr) && back.from_json(v, error) && back.write() == g.write());
    JAGE_CHECK(back.target.stencil_compare == sg::StencilCompare::Always && back.target.stencil_ref == 12 && back.target.stencil_read_mask == 0x0F && back.target.stencil_write_mask == 0xF0 && back.target.stencil_pass == sg::StencilOp::Replace && back.target.stencil_fail == sg::StencilOp::Zero && back.target.stencil_depth_fail == sg::StencilOp::IncClamp);
    const sg::MaterialOptions from_graph = sg::material_options(back, json::Value(json::Object{}));
    JAGE_CHECK(from_graph.stencil_compare == sg::StencilCompare::Always && from_graph.stencil_ref == 12 && from_graph.stencil_read_mask == 0x0F && from_graph.stencil_write_mask == 0xF0 && from_graph.stencil_pass == sg::StencilOp::Replace && from_graph.stencil_fail == sg::StencilOp::Zero && from_graph.stencil_depth_fail == sg::StencilOp::IncClamp);
    json::Object overrides;
    overrides.emplace_back("stencil_ref", json::Value(std::int64_t{8}));
    overrides.emplace_back("stencil_compare", json::Value("equal"));
    const sg::MaterialOptions from_override = sg::material_options(back, json::Value(std::move(overrides)));
    JAGE_CHECK(from_override.stencil_compare == sg::StencilCompare::Equal && from_override.stencil_ref == 8 && from_override.stencil_pass == sg::StencilOp::Replace);
}

// ---- CLI ----------------------------------------------------------------------------------------

// Bug: a Custom Function body's #include and a file reference read any file on disk, and compile_generated returned what Slang quoted of it.
JAGE_TEST(shadergraph, custom_function_code_reads_no_file_outside_the_shader_roots) {
    const jage::test::TempDir dir("shadergraph-roots", true);
    const std::string graphs = p::join(dir.path(), "graphs"), outside = p::join(dir.path(), "outside");
    JAGE_CHECK(p::create_directories(graphs) && p::create_directories(outside));
    const std::string secret = p::join(outside, "secret.hlsl");
    JAGE_CHECK(p::write_text(secret, "machine example.org login SECRET_LINE_GRAPH password hunter2\n"));
    JAGE_CHECK(p::write_text(p::join(graphs, "tint.hlsl"), "void Tint_float(out float3 Out) { Out = float3(0.5, 0.25, 0.125); }\n"));
    auto custom = [&](const std::string& source_type, const std::string& code) {
        sg::Graph g = sg::new_graph("roots", sg::TargetMaterial::Unlit);
        json::Value s = json::Value(json::Object{});
        s.set("function", json::Value("Tint"));
        s.set("source_type", json::Value(source_type));
        s.set(source_type == "file" ? "file" : "body", json::Value(code));
        json::Array outs;
        json::Value o = json::Value(json::Object{}); o.set("id", json::Value(0)); o.set("name", json::Value("Out")); o.set("type", json::Value("vector3")); outs.push_back(o);
        s.set("inputs", json::Value(json::Array{}));
        s.set("outputs", json::Value(std::move(outs)));
        std::string node, base, error;
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, s, node, error));
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
        JAGE_CHECK(sg::connect(g, node, 0, base, 0, error));
        sg::GenerateOptions options;
        options.resolve_include = sg::folder_include_resolver(graphs, {});
        return sg::generate(g, options);
    };
    auto compiled = [&](const sg::GeneratedShader& gen, std::string& error) {
        std::string path, report;
        error.clear();
        if (!sg::write_generated(gen, path, error)) return false;
        return sg::compile_generated(path, "spirv", "", report, error) && report.find("SECRET_LINE_GRAPH") == std::string::npos;
    };
    auto no_secret = [](const std::string& text) { return text.find("SECRET_LINE_GRAPH") == std::string::npos && text.find("hunter2") == std::string::npos; };
    std::string error, up;
    const std::string generated = p::normalize(p::join(jage::shaders::cache_directory(), "shadergraph"));
    for (const char c : generated) if (c == '/') up += "../";
    const std::string climbing = up + (secret.front() == '/' ? secret.substr(1) : secret.substr(secret.find('/') + 1));
    for (const std::string& written : {secret, climbing}) {
        const bool ok = compiled(custom("string", "Out = float3(0.0, 0.0, 0.0);\n#include \"" + written + "\""), error);
        if (ok || error.find("\"" + written + "\" is outside the shader roots") == std::string::npos || !no_secret(error)) std::printf("    body include %s: ok %d, %s\n", written.c_str(), ok ? 1 : 0, error.c_str());
        JAGE_CHECK(!ok && error.find("\"" + written + "\" is outside the shader roots") != std::string::npos && no_secret(error));
    }
    // a file reference that leaves the graph's folder is refused by the resolver, as written and without its text
    for (const std::string& written : {secret, std::string("../outside/secret.hlsl")}) {
        const sg::GeneratedShader gen = custom("file", written);
        std::string issues;
        for (const std::string& i : gen.issues) issues += i + "\n";
        if (gen.source.find("SECRET_LINE_GRAPH") != std::string::npos || issues.find("\"" + written + "\" is outside the graph's folder") == std::string::npos || !no_secret(issues)) std::printf("    file %s: %s\n", written.c_str(), issues.c_str());
        JAGE_CHECK(gen.source.find("SECRET_LINE_GRAPH") == std::string::npos && issues.find("\"" + written + "\" is outside the graph's folder") != std::string::npos && no_secret(issues));
    }
    // a file beside the graph still resolves and compiles
    const sg::GeneratedShader beside = custom("file", "tint.hlsl");
    const bool ok = beside.ok && compiled(beside, error);
    if (!ok) std::printf("    beside: %s\n", error.c_str());
    JAGE_CHECK(ok && beside.source.find("Tint_float") != std::string::npos);
    const std::string file = p::join(graphs, "tint.hlsl");
    // a shipped game's record of the file gives the generated shader's name and requirements, for each resource a function can read
    for (const sg::ResourceName& resource : sg::resource_names()) {
        const std::string function = "void Tint_float(out float3 Out) { Out = " + std::string(resource.name) + "(uv); }";
        JAGE_CHECK(p::write_text(file, function));
        const auto full = custom("file", "tint.hlsl");
        const std::string info = sg::function_metadata(function);
        JAGE_CHECK(info.find("Tint_float") == std::string::npos && p::write_text(file, info));
        const auto indexed = custom("file", "tint.hlsl");
        JAGE_CHECK(full.ok && indexed.ok && full.hash == indexed.hash && full.hash != beside.hash);
        JAGE_CHECK(indexed.requirements == full.requirements && (full.requirements & resource.requirement) != 0);
    }
    // a sub-graph reference that leaves the graph's folder is refused as written; a missing one inside is the loader's own error
    JAGE_CHECK(p::write_text(p::join(outside, "secret.shadergraph.json"), "{\"SECRET_LINE_GRAPH\": \"hunter2\"}\n"));
    const sg::SubGraphResolver subgraphs = sg::folder_subgraph_resolver(graphs, {});
    for (const std::string& written : {p::join(outside, "secret.shadergraph.json"), std::string("../outside/secret.shadergraph.json")}) {
        sg::Graph sub;
        error.clear();
        const bool loaded = subgraphs(written, sub, error);
        if (loaded || error != "\"" + written + "\" is outside the graph's folder (manual 07, \"Shader roots\")") std::printf("    sub-graph %s: %d %s\n", written.c_str(), loaded ? 1 : 0, error.c_str());
        JAGE_CHECK(!loaded && error == "\"" + written + "\" is outside the graph's folder (manual 07, \"Shader roots\")");
    }
    sg::Graph none;
    error.clear();
    JAGE_CHECK(!subgraphs("missing.shadergraph.json", none, error) && !error.empty() && error.find("outside") == std::string::npos);
    // a guid reference is the caller's index, trusted as it maps (manual 21): the mapped file is read wherever it lies
    JAGE_CHECK(p::write_text(p::join(outside, "indexed.hlsl"), "void Indexed_float(out float3 Out) { Out = float3(1.0, 0.0, 0.0); }\n"));
    std::string text;
    error.clear();
    JAGE_CHECK(sg::folder_include_resolver(graphs, std::make_shared<const std::map<std::string, std::string>>(std::map<std::string, std::string>{{"a1b2", p::join(outside, "indexed.hlsl")}}))("guid:a1b2", text, error) && text.find("Indexed_float") != std::string::npos);
}

// A record answers for every function of its file, and moves where the file's code cannot be followed.
JAGE_TEST(shadergraph, the_record_of_a_file_reads_as_the_file_does) {
    constexpr std::string_view kStill = "void Cut_float(float2 In, out float Out) { if (In.x > 0.5) discard; Out = _Leaf_texel_size.x; }\n"
                                        "void Plain_float(float2 In, out float Out) { Out = kEdge * _Own; }\n";
    std::vector<sg::PropertySlot> slots(3);
    slots[0].reference = "_Leaf", slots[0].type = sg::PropertyType::Texture2D;
    slots[1].reference = "_Own";
    slots[2].reference = "kEdge", slots[2].global = true;
    for (const std::string_view first : {"", "#include \"other.slang\"\n", "import other;\n", "void Odd_float(out float Out) {\n#ifdef SOFT\nOut = 1; }\n#else\nOut = 2; }\n#endif\n"}) {
        const std::string code = std::string(first) + std::string(kStill), record = sg::function_metadata(code);
        for (const char* function : {"Cut_float", "Plain_float", "Missing_float"})
            for (const std::size_t known : {0u, 2u, 3u}) {
                const std::span<const sg::PropertySlot> properties = std::span<const sg::PropertySlot>(slots).first(known);
                const sg::CodeReads text = sg::code_reads(code, function, properties), held = sg::code_reads(record, function, properties);
                const bool same = text.frame.empty() == held.frame.empty() && text.texture == held.texture && text.cuts == held.cuts;
                if (!same) std::printf("    %s with %zu properties: '%s' and '%s'\n", function, known, text.frame.c_str(), held.frame.c_str());
                JAGE_CHECK(same);
                if (first.empty() && known == 3) JAGE_CHECK(held.frame.empty() == (std::string_view(function) == "Cut_float") && held.cuts == held.frame.empty() && held.texture == held.cuts);
            }
    }
}

JAGE_TEST(shadergraphcli, generate_check_describe_and_nodes) {
    p::ProcessResult res;
    const std::string graph = graph_file("panel");
    const std::string_view check[] = {"shadergraph", "check", graph, "--target", "spirv", "--profile", "low"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, check, res, 0) && res.stdout_text.find("fsMain") != std::string::npos);
    JAGE_CHECK(res.stdout_text.find("warning: per_material") != std::string::npos && res.stdout_text.find("_PanelTint") != std::string::npos &&
               res.stdout_text.find("Only hybrid_per_instance properties take blocks") != std::string::npos);
    const std::string_view generate[] = {"shadergraph", "generate", graph};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, generate, res, 0) && res.stdout_text.find("graph_surface") != std::string::npos);
    const std::string_view describe[] = {"shadergraph", "describe", graph};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, describe, res, 0) && res.stdout_text.find("\"nodes\"") != std::string::npos);
    const std::string_view nodes[] = {"shadergraph", "nodes"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, nodes, res, 0) && res.stdout_text.find("ParallaxOcclusionMapping") != std::string::npos);
    const jage::test::TempDir cli_dir("shadergraph-cli", false);
    const std::string missing = cli_dir.child("missing.shadergraph.json");
    const std::string_view bad[] = {"shadergraph", "generate", missing};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad, res, 1));
    // a graph named by its bare file name, run in its folder: a Custom Function file beside it resolves
    sg::Graph g = sg::new_graph("bare", sg::TargetMaterial::Unlit);
    json::Value s = json::Value(json::Object{});
    s.set("function", json::Value("Tint"));
    s.set("source_type", json::Value("file"));
    s.set("file", json::Value("tint.hlsl"));
    json::Array outs;
    json::Value o = json::Value(json::Object{}); o.set("id", json::Value(0)); o.set("name", json::Value("Out")); o.set("type", json::Value("vector3")); outs.push_back(o);
    s.set("inputs", json::Value(json::Array{}));
    s.set("outputs", json::Value(std::move(outs)));
    std::string node, base, error;
    JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, s, node, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
    JAGE_CHECK(sg::connect(g, node, 0, base, 0, error));
    JAGE_CHECK(p::create_directories(cli_dir.path()) && p::write_text(cli_dir.child("bare.shadergraph.json"), g.write()));
    JAGE_CHECK(p::write_text(cli_dir.child("tint.hlsl"), "void Tint_float(out float3 Out) { Out = float3(0.5, 0.25, 0.125); }\n"));
    const std::string_view bare[] = {"shadergraph", "generate", "bare.shadergraph.json"};
    const bool ran = jage::test::run_process(JAGE_CLI_BINARY, bare, res, 0, cli_dir.path());
    if (!ran || res.stdout_text.find("float3(0.5, 0.25, 0.125)") == std::string::npos || res.stdout_text.find("outside") != std::string::npos) std::printf("    bare name: %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
    JAGE_CHECK(ran && res.stdout_text.find("float3(0.5, 0.25, 0.125)") != std::string::npos && res.stdout_text.find("outside") == std::string::npos);
}

// ---- Terrain domain -----------------------------------------------------------------------------

JAGE_TEST(shadergraph, terrain_domain_generates_and_compiles_across_targets_and_profiles) {
    // Mesh domain output is unchanged against default options.
    {
        const sg::Graph mesh = load("panel");
        const sg::GeneratedShader def = sg::generate(mesh, {});
        sg::GenerateOptions opt;
        opt.domain = sg::ShaderDomain::Mesh;
        const sg::GeneratedShader explicit_mesh = sg::generate(mesh, opt);
        JAGE_CHECK(def.ok && explicit_mesh.ok && def.hash == explicit_mesh.hash && def.source == explicit_mesh.source);
    }
    // Build an Unlit TerrainSurface graph with Texture2D, Global, and CustomFunction calling sg_main_light.
    sg::Graph g = sg::new_graph("terrain-hook-test", sg::TargetMaterial::Unlit);
    std::string tex_prop, glob_prop, ts_id, pos_id, ptex_id, pglob_id, sample_id, cf_id, base_id, error;
    JAGE_CHECK(sg::add_property(g, "texture2d", "TintMap", "_TintMap", tex_prop, error));
    JAGE_CHECK(sg::add_property(g, "color", "TerrainTint", "_TerrainTint", glob_prop, error));
    if (sg::Property* gp = g.find_property(glob_prop)) gp->declaration = sg::Declaration::Global;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, json::Value(json::Object{}), ts_id, error));
    {
        json::Object s; s.emplace_back("space", json::Value("world"));
        JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(s)), pos_id, error));
    }
    {
        json::Object s; s.emplace_back("property", json::Value(tex_prop));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(s)), ptex_id, error));
    }
    {
        json::Object s; s.emplace_back("property", json::Value(glob_prop));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(s)), pglob_id, error));
    }
    JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), sample_id, error));
    JAGE_CHECK(sg::connect(g, ptex_id, 0, sample_id, 1, error) && sg::connect(g, ts_id, 7, sample_id, 2, error));
    {
        json::Value s = json::Value(json::Object{});
        s.set("function", json::Value("ShadeTerrain"));
        s.set("source_type", json::Value("string"));
        s.set("body", json::Value(
            "float3 lc; float sa;\n"
            "float3 ld = sg_main_light(PosWS, HeightN, lc, sa);\n"
            "float3 tl = sg_light_translucency(PosWS, NormalWS, 0.0, 1.0, 1.0, 0.0, 1.0);\n"
            "float ndl = saturate(dot(normalize(NormalWS + NormalTS * 0.05), ld));\n"
            "Out = Albedo * Tint.rgb * Sample.rgb * (0.1 + ndl * lc * sa + tl * 0.1 + Spec * 0.05 + Smooth * 0.01 + Metal * 0.01 + FarBlend * 0.01);\n"));
        auto make_slot = [](int id, const char* name, const char* type) {
            json::Value v = json::Value(json::Object{});
            v.set("id", json::Value(id)); v.set("name", json::Value(name)); v.set("type", json::Value(type));
            return v;
        };
        json::Array ins, outs;
        ins.push_back(make_slot(0, "Albedo", "vector3"));
        ins.push_back(make_slot(1, "NormalWS", "vector3"));
        ins.push_back(make_slot(2, "NormalTS", "vector3"));
        ins.push_back(make_slot(3, "HeightN", "vector3"));
        ins.push_back(make_slot(4, "Spec", "float"));
        ins.push_back(make_slot(5, "Smooth", "float"));
        ins.push_back(make_slot(6, "Metal", "float"));
        ins.push_back(make_slot(7, "FarBlend", "float"));
        ins.push_back(make_slot(8, "Sample", "vector4"));
        ins.push_back(make_slot(9, "Tint", "vector4"));
        ins.push_back(make_slot(10, "PosWS", "vector3"));
        outs.push_back(make_slot(11, "Out", "vector3"));
        s.set("inputs", json::Value(std::move(ins)));
        s.set("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, s, cf_id, error));
    }
    JAGE_CHECK(sg::connect(g, ts_id, 0, cf_id, 0, error) && sg::connect(g, ts_id, 1, cf_id, 1, error) &&
               sg::connect(g, ts_id, 2, cf_id, 2, error) && sg::connect(g, ts_id, 3, cf_id, 3, error) &&
               sg::connect(g, ts_id, 4, cf_id, 4, error) && sg::connect(g, ts_id, 5, cf_id, 5, error) &&
               sg::connect(g, ts_id, 6, cf_id, 6, error) && sg::connect(g, ts_id, 8, cf_id, 7, error) &&
               sg::connect(g, sample_id, 0, cf_id, 8, error) && sg::connect(g, pglob_id, 0, cf_id, 9, error) &&
               sg::connect(g, pos_id, 0, cf_id, 10, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
    JAGE_CHECK(sg::connect(g, cf_id, 11, base_id, 0, error));

    sg::GenerateOptions topt, hopt;
    topt.domain = sg::ShaderDomain::Terrain;
    hopt.domain = sg::ShaderDomain::TerrainHoles;
    const sg::GeneratedShader tgen = sg::generate(g, topt);
    const sg::GeneratedShader hgen = sg::generate(g, hopt);
    JAGE_CHECK(tgen.ok && hgen.ok && tgen.hash != hgen.hash);
    JAGE_CHECK((tgen.requirements & sg::kNeedsTerrainSurface) != 0u);
    JAGE_CHECK(tgen.source.find("import terrain_cdlod_common;") != std::string::npos);
    JAGE_CHECK(hgen.source.find("fsTerrainHoles") != std::string::npos);
    // In fsTerrainHoles, terrain_cut runs before shading and if (cut) discard; runs after shading (so derivatives stay valid).
    const std::size_t fn_pos = hgen.source.find("fsTerrainHoles(");
    const std::size_t cut_pos = hgen.source.find("terrain_cut(", fn_pos);
    const std::size_t eval_pos = hgen.source.find("terrain_eval_surface(", fn_pos);
    const std::size_t discard_pos = hgen.source.find("if (cut) discard;", fn_pos);
    JAGE_CHECK(fn_pos != std::string::npos && cut_pos != std::string::npos && eval_pos != std::string::npos && discard_pos != std::string::npos && cut_pos < eval_pos && eval_pos < discard_pos);

    std::string tpath, hpath;
    JAGE_CHECK(sg::write_generated(tgen, tpath, error) && sg::write_generated(hgen, hpath, error));
    std::vector<const char*> targets = {"metal", "spirv", "hlsl"};
#ifdef _WIN32
    targets.push_back("dxil");
#endif
    const char* const kProfiles[] = {"", "low"};
    const std::pair<sg::ShaderDomain, std::string> kDomains[] = {{sg::ShaderDomain::Terrain, tpath}, {sg::ShaderDomain::TerrainHoles, hpath}};
    for (std::size_t di = 0; di < 2; ++di) {
        const auto& [domain, path] = kDomains[di];
        for (std::size_t ti = 0; ti < targets.size(); ++ti) {
            const char* target = targets[ti];
            for (std::size_t pi = 0; pi < 2; ++pi) {
                if (!swept({di, ti, pi}, {2, targets.size(), 2})) continue;
                const char* profile = kProfiles[pi];
                std::string report;
                const bool ok = sg::compile_generated(path, target, profile, report, error, domain);
                if (!ok) std::printf("    terrain compile %s %s: %s\n", target, profile, error.c_str());
                JAGE_CHECK(ok);
                JAGE_CHECK(report.find("diagnostics") == std::string::npos);
                JAGE_CHECK(report.find(" 0 non-uniform") != std::string::npos && report.find("s, 1 non-uniform") == std::string::npos);
            }
        }
    }
    // Low-profile reflected bindings on fsTerrain/fsTerrainHoles: no gInstances, no gMaterials, <= 12 parameter buffers.
    for (const auto& [entry, path] : {std::pair{"fsTerrain", tpath}, std::pair{"fsTerrainHoles", hpath}}) {
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
        req.entry = entry;
        req.stage = jage::shaders::Stage::Fragment;
        req.target = jage::shaders::Target::Spirv;
        req.profile = "low";
        req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
        req.disabled_warnings = sg::generated_disabled_warnings();
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        JAGE_CHECK(res.ok && res.non_uniform.empty());
        std::uint32_t param_buffers = 0;
        bool has_instances = false, has_materials = false;
        for (const jage::shaders::Binding& b : res.bindings) {
            if (b.name == "gInstances") has_instances = true;
            if (b.name == "gMaterials") has_materials = true;
            if (b.set == 0 && b.name != "gPush" && (b.kind == jage::shaders::BindingKind::ConstantBuffer || b.kind == jage::shaders::BindingKind::StorageBuffer)) ++param_buffers;
        }
        if (has_instances || has_materials || param_buffers > 12u) std::printf("    %s low bindings: instances=%d materials=%d param_buffers=%u\n", entry, has_instances ? 1 : 0, has_materials ? 1 : 0, param_buffers);
        JAGE_CHECK(!has_instances && !has_materials && param_buffers <= 12u);
    }

    // Lit target in terrain domain (Terrain + TerrainHoles): Texture2D + Global, all targets & low profile, <= 12 parameter buffers.
    {
        sg::Graph lit = sg::new_graph("terrain-lit", sg::TargetMaterial::Lit);
        std::string ltex_prop, lglob_prop, lts_id, lptex_id, lpglob_id, lsample_id, lmul_id;
        JAGE_CHECK(sg::add_property(lit, "texture2d", "ColorMap", "_ColorMap", ltex_prop, error));
        JAGE_CHECK(sg::add_property(lit, "color", "TerrainEmit", "_TerrainEmit", lglob_prop, error));
        if (sg::Property* gp = lit.find_property(lglob_prop)) gp->declaration = sg::Declaration::Global;
        JAGE_CHECK(sg::add_node(lit, "TerrainSurface", 0, 0, json::Value(json::Object{}), lts_id, error));
        { json::Object s; s.emplace_back("property", json::Value(ltex_prop)); JAGE_CHECK(sg::add_node(lit, "Property", 0, 0, json::Value(std::move(s)), lptex_id, error)); }
        { json::Object s; s.emplace_back("property", json::Value(lglob_prop)); JAGE_CHECK(sg::add_node(lit, "Property", 0, 0, json::Value(std::move(s)), lpglob_id, error)); }
        JAGE_CHECK(sg::add_node(lit, "SampleTexture2D", 0, 0, json::Value(json::Object{}), lsample_id, error));
        JAGE_CHECK(sg::add_node(lit, "Multiply", 0, 0, json::Value(json::Object{}), lmul_id, error));
        JAGE_CHECK(sg::connect(lit, lptex_id, 0, lsample_id, 1, error) && sg::connect(lit, lts_id, 7, lsample_id, 2, error));
        JAGE_CHECK(sg::connect(lit, lts_id, 0, lmul_id, 0, error) && sg::connect(lit, lsample_id, 0, lmul_id, 1, error));
        for (const std::string& b : lit.fragment_blocks) {
            const std::string desc = lit.find_node(b)->setting("descriptor");
            if (desc == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(lit, lmul_id, 2, b, 0, error));
            else if (desc == "SurfaceDescription.NormalTS") JAGE_CHECK(sg::connect(lit, lts_id, 2, b, 0, error));
            else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(lit, lts_id, 5, b, 0, error));
            else if (desc == "SurfaceDescription.Metallic") JAGE_CHECK(sg::connect(lit, lts_id, 6, b, 0, error));
            else if (desc == "SurfaceDescription.Emission") JAGE_CHECK(sg::connect(lit, lpglob_id, 0, b, 0, error));
        }
        const sg::GeneratedShader ltgen = sg::generate(lit, topt);
        const sg::GeneratedShader lhgen = sg::generate(lit, hopt);
        JAGE_CHECK(ltgen.ok && lhgen.ok && ltgen.hash != lhgen.hash);
        JAGE_CHECK((ltgen.requirements & sg::kNeedsTerrainSurface) != 0u);
        JAGE_CHECK(ltgen.source.find("sg_terrain_forward_lit(") != std::string::npos);
        const std::size_t lfn = lhgen.source.find("fsTerrainHoles(");
        const std::size_t lcut = lhgen.source.find("terrain_cut(", lfn);
        const std::size_t leval = lhgen.source.find("terrain_eval_surface(", lfn);
        const std::size_t lfwd = lhgen.source.find("sg_terrain_forward_lit(", lfn);
        const std::size_t ldisc = lhgen.source.find("if (cut) discard;", lfn);
        JAGE_CHECK(lfn != std::string::npos && lcut < leval && leval < lfwd && lfwd < ldisc);
        std::string ltpath, lhpath;
        JAGE_CHECK(sg::write_generated(ltgen, ltpath, error) && sg::write_generated(lhgen, lhpath, error));
        const std::pair<sg::ShaderDomain, std::string> kLitDomains[] = {{sg::ShaderDomain::Terrain, ltpath}, {sg::ShaderDomain::TerrainHoles, lhpath}};
        for (std::size_t di = 0; di < 2; ++di) {
            const auto& [domain, path] = kLitDomains[di];
            for (std::size_t ti = 0; ti < targets.size(); ++ti) {
                const char* target = targets[ti];
                for (std::size_t pi = 0; pi < 2; ++pi) {
                    if (!swept({di, ti, pi}, {2, targets.size(), 2})) continue;
                    const char* profile = kProfiles[pi];
                    std::string report;
                    const bool ok = sg::compile_generated(path, target, profile, report, error, domain);
                    if (!ok) std::printf("    terrain lit compile %s %s: %s\n", target, profile, error.c_str());
                    JAGE_CHECK(ok);
                    JAGE_CHECK(report.find("diagnostics") == std::string::npos);
                    JAGE_CHECK(report.find(" 0 non-uniform") != std::string::npos && report.find("s, 1 non-uniform") == std::string::npos);
                }
            }
        }
        for (const auto& [entry, path] : {std::pair{"fsTerrain", ltpath}, std::pair{"fsTerrainHoles", lhpath}}) {
            jage::shaders::CompileRequest req;
            req.source_path = path;
            req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
            req.entry = entry;
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::Spirv;
            req.profile = "low";
            req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
            req.disabled_warnings = sg::generated_disabled_warnings();
            const jage::shaders::CompileResult res = jage::shaders::compile(req);
            JAGE_CHECK(res.ok && res.non_uniform.empty());
            std::uint32_t param_buffers = 0;
            bool has_instances = false, has_materials = false;
            for (const jage::shaders::Binding& b : res.bindings) {
                if (b.name == "gInstances") has_instances = true;
                if (b.name == "gMaterials") has_materials = true;
                if (b.set == 0 && b.name != "gPush" && (b.kind == jage::shaders::BindingKind::ConstantBuffer || b.kind == jage::shaders::BindingKind::StorageBuffer)) ++param_buffers;
            }
            if (has_instances || has_materials || param_buffers > 12u) std::printf("    %s lit low bindings: instances=%d materials=%d param_buffers=%u\n", entry, has_instances ? 1 : 0, has_materials ? 1 : 0, param_buffers);
            JAGE_CHECK(!has_instances && !has_materials && param_buffers <= 12u);
        }
    }
    // Rejections: Object node in terrain domain, vertex-stage TerrainSurface.
    {
        sg::Graph with_obj = sg::new_graph("terrain-obj-reject", sg::TargetMaterial::Unlit);
        std::string oid, bid;
        JAGE_CHECK(sg::add_node(with_obj, "Object", 0, 0, json::Value(json::Object{}), oid, error));
        for (const std::string& b : with_obj.fragment_blocks) if (with_obj.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") bid = b;
        JAGE_CHECK(sg::connect(with_obj, oid, 0, bid, 0, error));
        const sg::GeneratedShader r = sg::generate(with_obj, topt);
        JAGE_CHECK(!r.ok && !r.errors.empty());
    }
    {
        sg::Graph vtx = sg::new_graph("terrain-vtx-reject", sg::TargetMaterial::Unlit);
        std::string tid, vpos;
        JAGE_CHECK(sg::add_node(vtx, "TerrainSurface", 0, 0, json::Value(json::Object{}), tid, error));
        for (const std::string& b : vtx.vertex_blocks) if (vtx.find_node(b)->setting("descriptor") == "VertexDescription.Position") vpos = b;
        JAGE_CHECK(sg::connect(vtx, tid, 0, vpos, 0, error));
        const sg::GeneratedShader r = sg::generate(vtx, topt);
        JAGE_CHECK(!r.ok && !r.errors.empty());
    }
    // CLI check --domain terrain and --domain terrain-holes.
    {
        const jage::test::TempDir cli_dir("shadergraph-terrain-cli", true);
        const std::string gpath = cli_dir.child("terrain_hook.shadergraph.json");
        JAGE_CHECK(p::write_text(gpath, g.write()));
        p::ProcessResult res;
        const std::string_view c1[] = {"shadergraph", "check", gpath, "--domain", "terrain", "--target", "spirv", "--profile", "low"};
        const std::string_view c2[] = {"shadergraph", "check", gpath, "--domain", "terrain-holes", "--target", "metal", "--profile", "desktop"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c1, res, 0) && res.stdout_text.find("fsTerrain") != std::string::npos);
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c2, res, 0) && res.stdout_text.find("fsTerrainHoles") != std::string::npos);
    }
}

JAGE_TEST(shadergraph, uv2_and_uv3_request_optional_stream_and_compile_across_targets) {
    std::string error;
    auto make_uv_graph = [&](int channel) {
        sg::Graph g = sg::new_graph("uv-ch-" + std::to_string(channel), sg::TargetMaterial::Unlit);
        json::Object s;
        s.emplace_back("channel", json::Value(static_cast<std::int64_t>(channel)));
        std::string uv_id;
        JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(std::move(s)), uv_id, error));
        JAGE_CHECK(sg::connect(g, uv_id, 0, g.fragment_blocks.front(), 0, error));
        return g;
    };
    const sg::GeneratedShader g0 = sg::generate(make_uv_graph(0), {});
    const sg::GeneratedShader g1 = sg::generate(make_uv_graph(1), {});
    const sg::GeneratedShader g2 = sg::generate(make_uv_graph(2), {});
    const sg::GeneratedShader g3 = sg::generate(make_uv_graph(3), {});
    JAGE_CHECK(g0.ok && g1.ok && g2.ok && g3.ok);
    JAGE_CHECK((g0.requirements & sg::kNeedsUv23) == 0u && (g1.requirements & sg::kNeedsUv23) == 0u);
    JAGE_CHECK((g2.requirements & sg::kNeedsUv23) != 0u && (g3.requirements & sg::kNeedsUv23) != 0u);
    JAGE_CHECK(g0.source.find("jage-uv23") == std::string::npos && g2.source.find("jage-uv23") != std::string::npos && g3.source.find("jage-uv23") != std::string::npos);
    // Inline Binding::UV ports (PortValue::channel) set kNeedsUv23 only when effective channel is 2 or 3.
    {
        auto make_inline_uv = [&](std::uint8_t ch) {
            sg::Graph g = sg::new_graph("inline-uv-" + std::to_string(ch), sg::TargetMaterial::Unlit);
            std::string to_id;
            JAGE_CHECK(sg::add_node(g, "TilingAndOffset", 0, 0, json::Value(json::Object{}), to_id, error));
            sg::Node* n = g.find_node(to_id);
            JAGE_CHECK(n != nullptr);
            if (n != nullptr) { sg::PortValue pv; pv.channel = ch; n->inputs[0] = pv; }
            JAGE_CHECK(sg::connect(g, to_id, 3, g.fragment_blocks.front(), 0, error));
            return g;
        };
        const sg::GeneratedShader i1 = sg::generate(make_inline_uv(1), {});
        const sg::GeneratedShader i2 = sg::generate(make_inline_uv(2), {});
        const sg::GeneratedShader i3 = sg::generate(make_inline_uv(3), {});
        JAGE_CHECK(i1.ok && i2.ok && i3.ok);
        JAGE_CHECK((i1.requirements & sg::kNeedsUv23) == 0u && (i2.requirements & sg::kNeedsUv23) != 0u && (i3.requirements & sg::kNeedsUv23) != 0u);
        JAGE_CHECK(i2.source.find("jage-uv23") != std::string::npos && i2.source.find("inputs.uv2.xy") != std::string::npos);
        JAGE_CHECK(i3.source.find("jage-uv23") != std::string::npos && i3.source.find("inputs.uv3.xy") != std::string::npos);
        // Overriding BakedGI port 4 (default channel 2) to channel 0 must not request kNeedsUv23.
        sg::Graph bgi = sg::new_graph("bgi-uv0", sg::TargetMaterial::Unlit);
        std::string bgi_id;
        JAGE_CHECK(sg::add_node(bgi, "BakedGI", 0, 0, json::Value(json::Object{}), bgi_id, error));
        if (sg::Node* n = bgi.find_node(bgi_id)) { sg::PortValue pv; pv.channel = 0; n->inputs[4] = pv; }
        JAGE_CHECK(sg::connect(bgi, bgi_id, 1, bgi.fragment_blocks.front(), 0, error));
        const sg::GeneratedShader bg = sg::generate(bgi, {});
        JAGE_CHECK(bg.ok && (bg.requirements & sg::kNeedsUv23) == 0u);
    }
    // Combined UV2 + UV3 graph compiles cleanly across all targets and both profiles.
    sg::Graph both = sg::new_graph("uv23-both", sg::TargetMaterial::Lit);
    std::string u2, u3, add_id;
    {
        json::Object s2; s2.emplace_back("channel", json::Value(static_cast<std::int64_t>(2)));
        json::Object s3; s3.emplace_back("channel", json::Value(static_cast<std::int64_t>(3)));
        JAGE_CHECK(sg::add_node(both, "UV", 0, 0, json::Value(std::move(s2)), u2, error));
        JAGE_CHECK(sg::add_node(both, "UV", 0, 0, json::Value(std::move(s3)), u3, error));
        JAGE_CHECK(sg::add_node(both, "Add", 0, 0, json::Value(json::Object{}), add_id, error));
        JAGE_CHECK(sg::connect(both, u2, 0, add_id, 0, error) && sg::connect(both, u3, 0, add_id, 1, error));
        JAGE_CHECK(sg::connect(both, add_id, 2, both.fragment_blocks.front(), 0, error));
    }
    const sg::GeneratedShader gen = sg::generate(both, {});
    JAGE_CHECK(gen.ok && (gen.requirements & sg::kNeedsUv23) != 0u);
    std::string path;
    JAGE_CHECK(sg::write_generated(gen, path, error));
    std::vector<const char*> targets = {"metal", "spirv", "hlsl"};
#ifdef _WIN32
    targets.push_back("dxil");
#endif
    for (std::size_t ti = 0; ti < targets.size(); ++ti) {
        const char* target = targets[ti];
        for (std::size_t pi = 0; pi < 2; ++pi) {
            if (!swept({ti, pi}, {targets.size(), 2})) continue;
            const char* profile = pi == 0 ? "" : "low";
            std::string report;
            const bool ok = sg::compile_generated(path, target, profile, report, error);
            if (!ok) std::printf("    uv23 compile %s %s: %s\n", target, profile, error.c_str());
            JAGE_CHECK(ok);
            JAGE_CHECK(report.find("diagnostics") == std::string::npos);
        }
    }
}

JAGE_TEST(shadergraph, terrain_surface_at_position_compiles_for_all_targets_and_profiles_within_buffer_budget) {
    std::string error;

    // Plain Lit graph without the node: no shadergraph_terrain import, no gTexturesArray binding.
    {
        sg::Graph plain = sg::new_graph("plain-no-terrain-sample", sg::TargetMaterial::Lit);
        const sg::GeneratedShader pgen = sg::generate(plain, {});
        JAGE_CHECK(pgen.ok && (pgen.requirements & sg::kNeedsTerrainSample) == 0u);
        JAGE_CHECK(pgen.source.find("import shadergraph_terrain;") == std::string::npos);
        std::string ppath;
        JAGE_CHECK(sg::write_generated(pgen, ppath, error));
        jage::shaders::CompileRequest req;
        req.source_path = ppath;
        req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
        req.entry = "fsMain";
        req.stage = jage::shaders::Stage::Fragment;
        req.target = jage::shaders::Target::Spirv;
        req.profile = "low";
        req.disabled_warnings = sg::generated_disabled_warnings();
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        JAGE_CHECK(res.ok && res.non_uniform.empty());
        bool has_tex_array = false;
        for (const jage::shaders::Binding& b : res.bindings) if (b.name == "gTexturesArray") has_tex_array = true;
        JAGE_CHECK(!has_tex_array);
    }

    auto make_heavy_lit = [&](bool with_terrain_sample) {
        sg::Graph g = sg::new_graph(with_terrain_sample ? "lit-terrain-sample" : "lit-heavy-base", sg::TargetMaterial::Lit);
        std::string arr_prop, glob_prop, parr_id, pglob_id, sarr_id, add_id;
        JAGE_CHECK(sg::add_property(g, "texture2d_array", "Arr", "_Arr", arr_prop, error));
        JAGE_CHECK(sg::add_property(g, "color", "Tint", "_Tint", glob_prop, error));
        if (sg::Property* gp = g.find_property(glob_prop)) gp->declaration = sg::Declaration::Global;
        { json::Object s; s.emplace_back("property", json::Value(arr_prop)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(s)), parr_id, error)); }
        { json::Object s; s.emplace_back("property", json::Value(glob_prop)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(s)), pglob_id, error)); }
        JAGE_CHECK(sg::add_node(g, "SampleTexture2DArray", 0, 0, json::Value(json::Object{}), sarr_id, error));
        JAGE_CHECK(sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), add_id, error));
        JAGE_CHECK(sg::connect(g, parr_id, 0, sarr_id, 1, error));
        JAGE_CHECK(sg::connect(g, sarr_id, 0, add_id, 0, error) && sg::connect(g, pglob_id, 0, add_id, 1, error));
        std::string color_src = add_id;
        int color_port = 2;
        if (with_terrain_sample) {
            std::string ts_id, mix_id;
            JAGE_CHECK(sg::add_node(g, "TerrainSurfaceAtPosition", 0, 0, json::Value(json::Object{}), ts_id, error));
            JAGE_CHECK(sg::add_node(g, "Lerp", 0, 0, json::Value(json::Object{}), mix_id, error));
            JAGE_CHECK(sg::connect(g, add_id, 2, mix_id, 0, error) && sg::connect(g, ts_id, 1, mix_id, 1, error) && sg::connect(g, ts_id, 4, mix_id, 2, error));
            color_src = mix_id;
            color_port = 3;
            // Also exercise gradient mode in the vertex stage (StageMask::All).
            std::string vts_id, vpos_id, vadd_id;
            json::Object gs; gs.emplace_back("footprint", json::Value("gradient"));
            JAGE_CHECK(sg::add_node(g, "TerrainSurfaceAtPosition", 0, 0, json::Value(std::move(gs)), vts_id, error));
            JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(json::Object{}), vpos_id, error));
            JAGE_CHECK(sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), vadd_id, error));
            JAGE_CHECK(sg::connect(g, vpos_id, 0, vadd_id, 0, error) && sg::connect(g, vts_id, 0, vadd_id, 1, error));
            for (const std::string& b : g.vertex_blocks)
                if (g.find_node(b)->setting("descriptor") == "VertexDescription.Position") JAGE_CHECK(sg::connect(g, vadd_id, 2, b, 0, error));
            for (const std::string& b : g.fragment_blocks) {
                const std::string desc = g.find_node(b)->setting("descriptor");
                if (desc == "SurfaceDescription.NormalTS") JAGE_CHECK(sg::connect(g, ts_id, 5, b, 0, error));
                else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(g, ts_id, 3, b, 0, error));
                else if (desc == "SurfaceDescription.Metallic") JAGE_CHECK(sg::connect(g, ts_id, 8, b, 0, error));
                else if (desc == "SurfaceDescription.Occlusion") JAGE_CHECK(sg::connect(g, ts_id, 17, b, 0, error));
            }
        }
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, color_src, color_port, b, 0, error));
        return g;
    };

    const auto count_low_param_buffers = [&](const std::string& path, bool& ok_out) -> std::uint32_t {
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.search_paths = {p::join(jage::shaders::engine_library_path(), "rhi"), p::join(jage::shaders::engine_library_path(), "renderer")};
        req.entry = "fsMain";
        req.stage = jage::shaders::Stage::Fragment;
        req.target = jage::shaders::Target::Spirv;
        req.profile = "low";
        req.disabled_warnings = sg::generated_disabled_warnings();
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        ok_out = res.ok && res.non_uniform.empty();
        std::uint32_t param_buffers = 0;
        for (const jage::shaders::Binding& b : res.bindings)
            if (b.set == 0 && b.name != "gPush" && (b.kind == jage::shaders::BindingKind::ConstantBuffer || b.kind == jage::shaders::BindingKind::StorageBuffer)) ++param_buffers;
        return param_buffers;
    };

    const sg::GeneratedShader base_gen = sg::generate(make_heavy_lit(false), {});
    const sg::GeneratedShader ts_gen = sg::generate(make_heavy_lit(true), {});
    JAGE_CHECK(base_gen.ok && ts_gen.ok);
    JAGE_CHECK((base_gen.requirements & sg::kNeedsTerrainSample) == 0u && (ts_gen.requirements & sg::kNeedsTerrainSample) != 0u);
    JAGE_CHECK(base_gen.source.find("import shadergraph_terrain;") == std::string::npos);
    JAGE_CHECK(ts_gen.source.find("import shadergraph_terrain;") != std::string::npos);

    std::string base_path, ts_path;
    JAGE_CHECK(sg::write_generated(base_gen, base_path, error) && sg::write_generated(ts_gen, ts_path, error));
    bool base_ok = false, ts_ok = false;
    const std::uint32_t base_buffers = count_low_param_buffers(base_path, base_ok);
    const std::uint32_t ts_buffers = count_low_param_buffers(ts_path, ts_ok);
    std::printf("    TerrainSurfaceAtPosition low param buffers: base=%u with_node=%u (limit 12)\n", base_buffers, ts_buffers);
    JAGE_CHECK(base_ok && ts_ok && ts_buffers <= 12u && ts_buffers == base_buffers);

    std::vector<const char*> targets = {"metal", "spirv", "hlsl"};
#ifdef _WIN32
    targets.push_back("dxil");
#endif
    for (std::size_t ti = 0; ti < targets.size(); ++ti) {
        const char* target = targets[ti];
        for (std::size_t pi = 0; pi < 2; ++pi) {
            if (!swept({ti, pi}, {targets.size(), 2})) continue;
            const char* profile = pi == 0 ? "" : "low";
            std::string report;
            const bool ok = sg::compile_generated(ts_path, target, profile, report, error);
            if (!ok) std::printf("    terrain_sample compile %s %s: %s\n", target, profile, error.c_str());
            JAGE_CHECK(ok);
            JAGE_CHECK(report.contains("vsMain: ") && report.contains("vsMain with the terrain's cells: ") == (pi == 0));
            JAGE_CHECK(report.find("diagnostics") == std::string::npos);
            JAGE_CHECK(report.find(" 0 non-uniform") != std::string::npos && report.find("s, 1 non-uniform") == std::string::npos);
        }
    }

    // Custom Function calling sg_terrain_surface_at_position sets kNeedsTerrainSample and compiles cleanly.
    {
        sg::Graph cf = sg::new_graph("cf-terrain-sample", sg::TargetMaterial::Unlit);
        json::Object s;
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("function", json::Value("SampleGround"));
        s.emplace_back("body", json::Value("SGTerrainAt t = sg_terrain_surface_at_position(Pos, 1.0); Out = t.albedo * t.terrain;"));
        json::Array ins, outs;
        { json::Object o; o.emplace_back("id", json::Value(0)); o.emplace_back("name", json::Value("Pos")); o.emplace_back("type", json::Value("vector3")); ins.push_back(json::Value(std::move(o))); }
        { json::Object o; o.emplace_back("id", json::Value(1)); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.push_back(json::Value(std::move(o))); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        s.emplace_back("outputs", json::Value(std::move(outs)));
        std::string cf_id, pos_id;
        JAGE_CHECK(sg::add_node(cf, "Position", 0, 0, json::Value(json::Object{}), pos_id, error));
        JAGE_CHECK(sg::add_node(cf, "CustomFunction", 0, 0, json::Value(std::move(s)), cf_id, error));
        JAGE_CHECK(sg::connect(cf, pos_id, 0, cf_id, 0, error));
        JAGE_CHECK(sg::connect(cf, cf_id, 1, cf.fragment_blocks.front(), 0, error));
        const sg::GeneratedShader cf_gen = sg::generate(cf, {});
        JAGE_CHECK(cf_gen.ok && (cf_gen.requirements & sg::kNeedsTerrainSample) != 0u);
        JAGE_CHECK(cf_gen.source.find("import shadergraph_terrain;") != std::string::npos);
        std::string cf_path, report;
        JAGE_CHECK(sg::write_generated(cf_gen, cf_path, error) && sg::compile_generated(cf_path, "metal", "", report, error));
        for (const char* target : {"glsl-es-indexed", "wgsl"}) {
            report.clear();
            const bool ok = sg::compile_generated(cf_path, target, "", report, error);
            if (!ok) std::printf("    terrain sample on %s: %s\n", target, error.c_str());
            JAGE_CHECK(ok && report.contains("vsMain: ") && !report.contains("with the terrain's cells"));
        }
    }

    // Terrain-domain graph with TerrainSurfaceAtPosition compiles cleanly across all targets and profiles.
    {
        sg::Graph td = sg::new_graph("terrain-domain-sample-at", sg::TargetMaterial::Unlit);
        std::string ts_id;
        JAGE_CHECK(sg::add_node(td, "TerrainSurfaceAtPosition", 0, 0, json::Value(json::Object{}), ts_id, error));
        JAGE_CHECK(sg::connect(td, ts_id, 1, td.fragment_blocks.front(), 0, error));
        sg::GenerateOptions topt;
        topt.domain = sg::ShaderDomain::Terrain;
        const sg::GeneratedShader td_gen = sg::generate(td, topt);
        JAGE_CHECK(td_gen.ok && (td_gen.requirements & sg::kNeedsTerrainSample) != 0u);
        std::string td_path;
        JAGE_CHECK(sg::write_generated(td_gen, td_path, error));
        for (std::size_t ti = 0; ti < targets.size(); ++ti) {
            const char* target = targets[ti];
            for (std::size_t pi = 0; pi < 2; ++pi) {
                if (!swept({ti, pi}, {targets.size(), 2})) continue;
                const char* profile = pi == 0 ? "" : "low";
                std::string report;
                const bool ok = sg::compile_generated(td_path, target, profile, report, error, sg::ShaderDomain::Terrain);
                if (!ok) std::printf("    terrain-domain sample_at %s %s: %s\n", target, profile, error.c_str());
                JAGE_CHECK(ok);
            }
        }
    }
}

JAGE_TEST(shadergraph, lit_cards_can_use_the_shading_normal_as_the_shadow_receiver_plane) {
    sg::Graph card = sg::new_graph("grass", sg::TargetMaterial::Lit);
    card.target.alpha_clip = true;
    card.target.cast_shadows = false;
    card.target.render_face = sg::RenderFace::Both;
    const std::string original = card.write();
    const sg::GeneratedShader geometric = sg::generate(card, {});
    JAGE_CHECK(geometric.ok && geometric.source.find("sg_forward_lit(input, front, surface, kSGBlocks)") != std::string::npos);
    JAGE_CHECK(card.to_json().find("target")->find("shadow_receiver_plane") == nullptr);
    std::string error;
    JAGE_CHECK(!sg::set_target(card, "shadow_receiver_plane", json::Value("invalid"), error));
    JAGE_CHECK(card.write() == original);
    JAGE_CHECK(sg::set_target(card, "shadow_receiver_plane", json::Value("shading_normal"), error));
    sg::Graph loaded;
    JAGE_CHECK(loaded.from_json(card.to_json(), error));
    const sg::GeneratedShader shading = sg::generate(loaded, {});
    JAGE_CHECK(shading.ok && shading.source.find("sg_forward_lit(input, front, surface, kSGBlocks, true)") != std::string::npos);
    JAGE_CHECK(shading.source.find("sg_forward_lit_debug(input, front, surface, kSGBlocks, true)") != std::string::npos);
    sg::Graph leaf = loaded;
    JAGE_CHECK(sg::set_target(leaf, "subsurface", json::Value("transmission"), error));
    const sg::GeneratedShader leaf_shading = sg::generate(leaf, {});
    JAGE_CHECK(leaf_shading.ok && leaf_shading.source.find("sg_forward_lit_skin<false>(input, front, surface, kSGBlocks, true)") != std::string::npos);
    JAGE_CHECK(leaf_shading.source.find("sg_forward_lit_skin_debug<false>(input, front, surface, kSGBlocks, true)") != std::string::npos);
    JAGE_CHECK(loaded.target.receive_shadows && !loaded.target.cast_shadows);
    std::string path, report;
    JAGE_CHECK(sg::write_generated(shading, path, error));
    JAGE_CHECK(sg::compile_generated(path, "metal", "", report, error));
    JAGE_CHECK(sg::set_target(loaded, "shadow_receiver_plane", json::Value("geometric"), error));
    JAGE_CHECK(loaded.write() == original && sg::generate(loaded, {}).source == geometric.source);
}

JAGE_TEST(shadergraph, lit_fog_max_round_trips_validates_reserves_and_registers_schema) {
    std::string error;
    // Target::fog_max omitted at default 1.0, round-trips when != 1.0, defaults to 1.0 when absent, normalises -0.0.
    sg::Graph g = sg::new_graph("fog-max-unit", sg::TargetMaterial::Lit);
    JAGE_CHECK(g.target.fog_max == 1.0f);
    json::Value def_doc = g.to_json();
    JAGE_CHECK(def_doc.find("target")->find("fog_max") == nullptr);
    sg::Graph loaded_def;
    JAGE_CHECK(loaded_def.from_json(def_doc, error) && loaded_def.target.fog_max == 1.0f);

    JAGE_CHECK(sg::set_target(g, "fog_max", json::Value(0.85), error));
    JAGE_CHECK(std::fabs(g.target.fog_max - 0.85f) < 1e-6f);
    json::Value cap_doc = g.to_json();
    JAGE_CHECK(cap_doc.find("target")->find("fog_max") != nullptr);
    sg::Graph loaded_cap;
    JAGE_CHECK(loaded_cap.from_json(cap_doc, error) && std::fabs(loaded_cap.target.fog_max - 0.85f) < 1e-6f);

    // -0.0 normalises to +0.0 and never writes "-0.0".
    JAGE_CHECK(sg::set_target(g, "fog_max", json::Value(-0.0), error));
    JAGE_CHECK(g.target.fog_max == 0.0f && !std::signbit(g.target.fog_max));
    JAGE_CHECK(json::write(g.to_json()).find("-0") == std::string::npos);

    // Invalid target fog_max values rejected cleanly.
    JAGE_CHECK(!sg::set_target(g, "fog_max", json::Value(-0.1), error));
    JAGE_CHECK(!sg::set_target(g, "fog_max", json::Value(1.1), error));
    JAGE_CHECK(!sg::set_target(g, "fog_max", json::Value("bad"), error));
    {
        json::Value bad_nan = g.to_json();
        bad_nan.find("target")->set("fog_max", json::Value(std::numeric_limits<double>::quiet_NaN()));
        sg::Graph tmp;
        JAGE_CHECK(!tmp.from_json(bad_nan, error));
    }

    // Reserved name "fog_max" rejected for both keywords and properties (add_keyword and from_json).
    std::string kw_id;
    JAGE_CHECK(!sg::add_keyword(g, "boolean", "FogMax", "fog_max", kw_id, error));
    {
        json::Value kw_doc = g.to_json();
        json::Object kw;
        kw.emplace_back("id", json::Value("k1"));
        kw.emplace_back("name", json::Value("FogMax"));
        kw.emplace_back("reference", json::Value("fog_max"));
        kw.emplace_back("kind", json::Value("boolean"));
        kw_doc.find("keywords")->as_array().push_back(json::Value(std::move(kw)));
        sg::Graph tmp;
        JAGE_CHECK(!tmp.from_json(kw_doc, error));
    }
    {
        json::Value pr_doc = g.to_json();
        json::Object pr;
        pr.emplace_back("id", json::Value("p1"));
        pr.emplace_back("name", json::Value("FogMax"));
        pr.emplace_back("reference", json::Value("fog_max"));
        pr.emplace_back("type", json::Value("float"));
        pr_doc.find("properties")->as_array().push_back(json::Value(std::move(pr)));
        sg::Graph tmp;
        JAGE_CHECK(!tmp.from_json(pr_doc, error));
    }

    // material_options: overrides even when allow_material_override == false, clamps out of range, stays 1.0 on Unlit.
    sg::Graph lit_no_ov = sg::new_graph("fog-max-lit-no-ov", sg::TargetMaterial::Lit);
    lit_no_ov.target.allow_material_override = false;
    lit_no_ov.target.fog_max = 0.7f;
    JAGE_CHECK(std::fabs(sg::material_options(lit_no_ov, json::Value(json::Object{})).fog_max - 0.7f) < 1e-6f);
    {
        json::Object p; p.emplace_back("fog_max", json::Value(0.85));
        JAGE_CHECK(std::fabs(sg::material_options(lit_no_ov, json::Value(std::move(p))).fog_max - 0.85f) < 1e-6f);
    }
    {
        json::Object p; p.emplace_back("fog_max", json::Value(-2.0));
        JAGE_CHECK(sg::material_options(lit_no_ov, json::Value(std::move(p))).fog_max == 0.0f);
    }
    {
        json::Object p; p.emplace_back("fog_max", json::Value(3.0));
        JAGE_CHECK(sg::material_options(lit_no_ov, json::Value(std::move(p))).fog_max == 1.0f);
    }
    sg::Graph unlit = sg::new_graph("fog-max-unlit", sg::TargetMaterial::Unlit);
    unlit.target.fog_max = 0.5f;
    {
        json::Object p; p.emplace_back("fog_max", json::Value(0.25));
        JAGE_CHECK(sg::material_options(unlit, json::Value(std::move(p))).fog_max == 1.0f);
    }

    // Schema registration: present on Lit regardless of allow_material_override, absent on Unlit.
    const jage::schema::Type* lit_schema = sg::register_material_schema(lit_no_ov, "tests/fog-max-lit.shadergraph.json");
    const jage::schema::Type* unlit_schema = sg::register_material_schema(unlit, "tests/fog-max-unlit.shadergraph.json");
    JAGE_CHECK(lit_schema != nullptr && unlit_schema != nullptr);
    const jage::schema::Field* lit_f = nullptr;
    const jage::schema::Field* unlit_f = nullptr;
    if (lit_schema != nullptr) for (const auto& f : lit_schema->fields) if (f.name == "fog_max") lit_f = &f;
    if (unlit_schema != nullptr) for (const auto& f : unlit_schema->fields) if (f.name == "fog_max") unlit_f = &f;
    JAGE_CHECK(lit_f != nullptr && lit_f->kind == jage::schema::Kind::F32 && lit_f->has_min && lit_f->min == 0.0 && lit_f->has_max && lit_f->max == 1.0);
    JAGE_CHECK(unlit_f == nullptr);

    // default_material omits fog_max when Target::fog_max == 1.0 even when stencil_* is non-default.
    sg::Graph lit_stencil = sg::new_graph("fog-max-stencil", sg::TargetMaterial::Lit);
    lit_stencil.target.allow_material_override = true;
    lit_stencil.target.stencil_compare = sg::StencilCompare::Always;
    lit_stencil.target.stencil_ref = 4;
    lit_stencil.target.fog_max = 1.0f;
    const json::Value dm_def = sg::default_material(lit_stencil, "tests/fog-max-stencil.shadergraph.json", "StencilMat");
    JAGE_CHECK(dm_def.find("properties")->find("stencil_compare") != nullptr);
    JAGE_CHECK(dm_def.find("properties")->find("fog_max") == nullptr);
    lit_stencil.target.fog_max = 0.85f;
    const json::Value dm_cap = sg::default_material(lit_stencil, "tests/fog-max-stencil-cap.shadergraph.json", "StencilCapMat");
    JAGE_CHECK(dm_cap.find("properties")->find("fog_max") != nullptr);
}

// The Stochastic Sample node (manual 21): its ports and settings, one library call per mode, and the graph compiles for every target
JAGE_TEST(shadergraph, the_stochastic_sample_node_calls_the_library_and_compiles_for_every_target) {
    const sg::NodeKind* nk = sg::find_node_kind("StochasticSample");
    JAGE_CHECK(nk != nullptr && nk->stages == sg::StageMask::Fragment && nk->settings.size() == 3u);
    if (nk == nullptr) return;
    const char* const kRotations[] = {"free", "quarter", "none"};
    const char* const kMeans[] = {"mip", "input"};
    const char* const kTargets[] = {"metal", "spirv", "hlsl", "glsl-es"};
    for (std::size_t ri = 0; ri < 3; ++ri) {
        for (std::size_t mi = 0; mi < 2; ++mi) {
            const char* rotation = kRotations[ri];
            const char* mean = kMeans[mi];
            sg::Graph g = sg::new_graph("stochastic-node-test", sg::TargetMaterial::Unlit);
            std::string tex_prop, ptex_id, sample_id, base_id, error;
            JAGE_CHECK(sg::add_property(g, "texture2d", "GroundMap", "_GroundMap", tex_prop, error));
            json::Object ps;
            ps.emplace_back("property", json::Value(tex_prop));
            JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(ps)), ptex_id, error));
            json::Object ss;
            ss.emplace_back("rotation", json::Value(rotation));
            ss.emplace_back("mean", json::Value(mean));
            const bool normal = (ri + mi) % 2 == 1;
            ss.emplace_back("type", json::Value(normal ? "normal" : "default"));
            JAGE_CHECK(sg::add_node(g, "StochasticSample", 0, 0, json::Value(std::move(ss)), sample_id, error));
            const sg::Node* node = g.find_node(sample_id);
            JAGE_CHECK(node != nullptr && sg::node_ports(*nk, *node, g).size() == (std::string_view(mean) == "input" ? 12u : 11u));
            JAGE_CHECK(sg::connect(g, ptex_id, 0, sample_id, 1, error));
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
            JAGE_CHECK(sg::connect(g, sample_id, 0, base_id, 0, error));
            const sg::GeneratedShader gen = sg::generate(g, {});
            const std::string mode = std::string_view(rotation) == "none" ? "2u" : std::string_view(rotation) == "quarter" ? "1u" : "0u";
            JAGE_CHECK(gen.ok && gen.source.find("sg_stochastic_sample(") != std::string::npos && gen.source.find(", " + mode + ", ") != std::string::npos);
            JAGE_CHECK((gen.source.find("float4(0.0, 0.0, 0.0, -1.0)") != std::string::npos) == (std::string_view(mean) == "mip"));
            JAGE_CHECK(gen.source.find(normal ? ", true)" : ", false)") != std::string::npos);
            std::string path;
            JAGE_CHECK(sg::write_generated(gen, path, error));
            for (std::size_t ti = 0; ti < 4; ++ti) {
                if (!swept({ri, mi, ti}, {3, 2, 4})) continue;
                const char* target = kTargets[ti];
                std::string report;
                const bool ok = sg::compile_generated(path, target, "", report, error);
                if (!ok) std::printf("    %s %s %s: %s\n", rotation, mean, target, error.c_str());
                JAGE_CHECK(ok && report.find("diagnostics") == std::string::npos);
            }
        }
    }
}

// Lit target subsurface modes (skin, transmission) and SurfaceDescription.Thickness block: codegen, schema and compilation across desktop and low/slots.
JAGE_TEST(shadergraph, lit_subsurface_skin_and_transmission_modes_generate_and_compile) {
    // Plain Lit (subsurface=none) does not call sg_forward_lit_skin or set kNeedsSkin.
    {
        sg::Graph plain = sg::new_graph("lit-sub-none", sg::TargetMaterial::Lit);
        const sg::GeneratedShader gen = sg::generate(plain, {});
        JAGE_CHECK(gen.ok);
        JAGE_CHECK((gen.requirements & sg::kNeedsSkin) == 0u);
        JAGE_CHECK(gen.source.find("sg_forward_lit(") != std::string::npos);
        JAGE_CHECK(gen.source.find("sg_forward_lit_skin") == std::string::npos);
    }

    // Target round-trip and invalid value rejection.
    {
        sg::Graph g = sg::new_graph("lit-sub-rt", sg::TargetMaterial::Lit);
        std::string err;
        JAGE_CHECK(sg::set_target(g, "subsurface", json::Value("skin"), err));
        JAGE_CHECK(g.target.subsurface == sg::SubsurfaceMode::Skin);
        sg::Graph back;
        JAGE_CHECK(back.from_json(g.to_json(), err) && back.target.subsurface == sg::SubsurfaceMode::Skin);
        JAGE_CHECK(sg::set_target(g, "subsurface", json::Value("transmission"), err));
        JAGE_CHECK(back.from_json(g.to_json(), err) && back.target.subsurface == sg::SubsurfaceMode::Transmission);
        JAGE_CHECK(!sg::set_target(g, "subsurface", json::Value("bogus"), err));
    }

    // Both modes (skin and transmission) with SurfaceDescription.Thickness connected compile for desktop and low/slots.
    struct ModeCase { const char* name; sg::SubsurfaceMode mode; const char* call; bool needs_skin; bool has_lobes; };
    const ModeCase kCases[] = {
        {"skin", sg::SubsurfaceMode::Skin, "sg_forward_lit_skin<true>", true, true},
        {"transmission", sg::SubsurfaceMode::Transmission, "sg_forward_lit_skin<false>", false, false},
    };
    for (std::size_t mi = 0; mi < 2; ++mi) {
        const ModeCase& tc = kCases[mi];
        sg::Graph g = sg::new_graph(std::string("lit-sub-") + tc.name, sg::TargetMaterial::Lit);
        std::string err, thick_block, thick_prop, prop_node;
        JAGE_CHECK(sg::set_target(g, "subsurface", json::Value(tc.name), err));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Thickness", thick_block, err));
        JAGE_CHECK(sg::add_property(g, "float", "Thick", "_Thick", thick_prop, err));
        json::Object ps;
        ps.emplace_back("property", json::Value(thick_prop));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(ps)), prop_node, err));
        JAGE_CHECK(sg::connect(g, prop_node, 0, thick_block, 0, err));

        // Schema registers diffusion_profile for both modes, and skin lobes only for skin.
        const std::string ref = std::string("tests/sub-") + tc.name + ".shadergraph.json";
        const jage::schema::Type* st = sg::register_material_schema(g, ref);
        JAGE_CHECK(st != nullptr);
        bool found_profile = false, found_lobes = false;
        if (st != nullptr) {
            for (const jage::schema::Field& f : st->fields) {
                if (f.name == "diffusion_profile") found_profile = true;
                if (f.name == "skin_lobe_sharp") found_lobes = true;
            }
        }
        JAGE_CHECK(found_profile && found_lobes == tc.has_lobes);

        const sg::GeneratedShader gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok);
        JAGE_CHECK((gen.blocks & sg::kBlockThickness) != 0u);
        JAGE_CHECK(((gen.requirements & sg::kNeedsSkin) != 0u) == tc.needs_skin);
        JAGE_CHECK(gen.source.find(tc.call) != std::string::npos);
        JAGE_CHECK(gen.source.find("surface.thickness = ") != std::string::npos);

        std::string path;
        JAGE_CHECK(sg::write_generated(gen, path, err));
        const std::pair<const char*, const char*> kCompiles[] = {{"metal", ""}, {"spirv", ""}, {"hlsl", ""}, {"metal", "low"}, {"spirv", "low"}, {"glsl-es", ""}};
        for (std::size_t ci = 0; ci < 6; ++ci) {
            if (!swept({mi, ci}, {2, 6})) continue;
            const auto& [target, profile] = kCompiles[ci];
            std::string report;
            const bool ok = sg::compile_generated(path, target, profile, report, err);
            if (!ok) std::printf("    subsurface=%s %s (%s): %s\n", tc.name, target, profile, err.c_str());
            JAGE_CHECK(ok);
        }
    }
}

// The Lit target's leaf mode: the target round-trips, meshes and plants call the leaf pass with its distance, no diffusion profile, and every backend compiles it.
JAGE_TEST(shadergraph, lit_leaf_mode_generates_and_compiles_for_meshes_and_plants) {
    sg::Graph g = sg::new_graph("lit-leaf", sg::TargetMaterial::Lit);
    std::string err, block;
    JAGE_CHECK(sg::set_target(g, "subsurface", json::Value("leaf"), err) && sg::set_target(g, "translucency_distance", json::Value(30.0), err));
    JAGE_CHECK(!sg::set_target(g, "translucency_distance", json::Value(-1.0), err));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Translucency", block, err));
    sg::Graph back;
    JAGE_CHECK(back.from_json(g.to_json(), err) && back.target.subsurface == sg::SubsurfaceMode::Leaf && back.target.translucency_distance == 30.0f);
    const jage::schema::Type* st = sg::register_material_schema(g, "tests/lit-leaf.shadergraph.json");
    JAGE_CHECK(st != nullptr);
    if (st != nullptr) for (const jage::schema::Field& f : st->fields) JAGE_CHECK(f.name != "diffusion_profile");
    for (const sg::ShaderDomain domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Vegetation}) {
        sg::GenerateOptions options;
        options.domain = domain;
        const sg::GeneratedShader gen = sg::generate(g, options);
        JAGE_CHECK(gen.ok && (gen.blocks & sg::kBlockTranslucency) != 0u && (gen.requirements & sg::kNeedsSkin) == 0u);
        JAGE_CHECK(gen.source.find("sg_forward_leaf(input, front, surface, kSGBlocks, 30.0)") != std::string::npos);
        JAGE_CHECK(gen.source.find("sg_forward_leaf_debug(input, front, surface, kSGBlocks, 30.0)") != std::string::npos);
        std::string path;
        JAGE_CHECK(sg::write_generated(gen, path, err));
        for (const auto& [target, profile] : {std::pair<const char*, const char*>{"metal", ""}, {"spirv", ""}, {"hlsl", ""}, {"metal", "low"}, {"glsl-es", ""}}) {
            std::string report;
            const bool ok = sg::compile_generated(path, target, profile, report, err);
            if (!ok) std::printf("    leaf %s (%s): %s\n", target, profile, err.c_str());
            JAGE_CHECK(ok);
        }
    }
}

// A terrain-domain surface graph calling TerrainSurface and TerrainSurfaceAtPosition compiles to DXIL with and without JAGE_TERRAIN_CELLS=1.
JAGE_TEST(shadergraph, terrain_surface_graph_with_stochastic_cells_compiles_to_dxil) {
    if (std::string why; !jage::shaders::target_compiles(jage::shaders::Target::Dxil, why)) { std::printf("    dxil: skipped (%s)\n", why.c_str()); return; }
    const jage::test::TempDir cache_tmp("shadergraph-terrain-cells-dxil", false);
    const std::string previous_cache = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(cache_tmp.path());
    std::string error;
    sg::Graph g = sg::new_graph("terrain-cells-dxil", sg::TargetMaterial::Lit);
    std::string ts_id, tsa_id, pos_id, cf_id;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, json::Value(json::Object{}), ts_id, error));
    JAGE_CHECK(sg::add_node(g, "TerrainSurfaceAtPosition", 0, 0, json::Value(json::Object{}), tsa_id, error));
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(json::Object{}), pos_id, error));
    {
        json::Object s;
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("function", json::Value("CombineTerrain"));
        s.emplace_back("body", json::Value("SGTerrainAt s = sg_terrain_surface_at_position(Pos, 1.0); Out = BaseAlbedo * 0.5 + AtAlbedo * 0.25 + s.albedo * (0.25 * s.terrain);"));
        json::Array ins, outs;
        { json::Object o; o.emplace_back("id", json::Value(0)); o.emplace_back("name", json::Value("BaseAlbedo")); o.emplace_back("type", json::Value("vector3")); ins.push_back(json::Value(std::move(o))); }
        { json::Object o; o.emplace_back("id", json::Value(1)); o.emplace_back("name", json::Value("AtAlbedo")); o.emplace_back("type", json::Value("vector3")); ins.push_back(json::Value(std::move(o))); }
        { json::Object o; o.emplace_back("id", json::Value(2)); o.emplace_back("name", json::Value("Pos")); o.emplace_back("type", json::Value("vector3")); ins.push_back(json::Value(std::move(o))); }
        { json::Object o; o.emplace_back("id", json::Value(3)); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.push_back(json::Value(std::move(o))); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        s.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(s)), cf_id, error));
    }
    JAGE_CHECK(sg::connect(g, ts_id, 0, cf_id, 0, error));
    JAGE_CHECK(sg::connect(g, tsa_id, 1, cf_id, 1, error));
    JAGE_CHECK(sg::connect(g, pos_id, 0, cf_id, 2, error));
    for (const std::string& b : g.fragment_blocks) {
        const std::string desc = g.find_node(b)->setting("descriptor");
        if (desc == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, cf_id, 3, b, 0, error));
        else if (desc == "SurfaceDescription.NormalTS") JAGE_CHECK(sg::connect(g, ts_id, 2, b, 0, error));
        else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(g, ts_id, 5, b, 0, error));
        else if (desc == "SurfaceDescription.Metallic") JAGE_CHECK(sg::connect(g, ts_id, 6, b, 0, error));
    }
    sg::GenerateOptions topt, hopt;
    topt.domain = sg::ShaderDomain::Terrain;
    hopt.domain = sg::ShaderDomain::TerrainHoles;
    const sg::GeneratedShader tgen = sg::generate(g, topt);
    const sg::GeneratedShader hgen = sg::generate(g, hopt);
    JAGE_CHECK(tgen.ok && hgen.ok);
    JAGE_CHECK((tgen.requirements & sg::kNeedsTerrainSurface) != 0u && (tgen.requirements & sg::kNeedsTerrainSample) != 0u);
    std::string tpath, hpath;
    JAGE_CHECK(sg::write_generated(tgen, tpath, error) && sg::write_generated(hgen, hpath, error));
    const std::string lib = jage::shaders::engine_library_path();
    for (const auto& [entry, path] : {std::pair{"fsTerrain", tpath}, std::pair{"fsTerrainHoles", hpath}}) {
        for (const bool cells : {false, true}) {
            jage::shaders::CompileRequest req;
            req.source_path = path;
            req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
            req.entry = entry;
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::Dxil;
            req.defines.emplace_back("JAGE_TERRAIN_DOMAIN=1");
            if (cells) req.defines.emplace_back("JAGE_TERRAIN_CELLS=1");
            req.disabled_warnings = sg::generated_disabled_warnings();
            const jage::shaders::CompileResult res = jage::shaders::compile(req);
            if (!res.ok) std::printf("    %s cells=%d: %s\n", entry, cells ? 1 : 0, res.diagnostics.c_str());
            else std::printf("    %s cells=%d: dxil %zu bytes\n", entry, cells ? 1 : 0, res.code.size());
            JAGE_CHECK(res.ok && !res.code.empty());
        }
    }
    jage::shaders::set_cache_directory(previous_cache);
}

JAGE_TEST(shadergraph, a_relative_subgraph_generates_without_spurious_block_issues) {
    const jage::test::TempDir tmp("sg-rel-subgraph");
    const std::string dir = tmp.path();
    std::string prop_id, nid, error;
    sg::Graph sub;
    sub.name = "RelHalf";
    sub.kind = sg::GraphKind::SubGraph;
    JAGE_CHECK(sg::add_property(sub, "float", "Scale", "_Scale", prop_id, error));
    json::Value pset = json::Value(json::Object{});
    pset.set("property", json::Value(prop_id));
    JAGE_CHECK(sg::add_node(sub, "Property", 0, 0, pset, nid, error));
    const std::string prop_node = nid;
    json::Array sub_outs;
    json::Value so = json::Value(json::Object{});
    so.set("id", json::Value(1)); so.set("name", json::Value("Out")); so.set("type", json::Value("float"));
    sub_outs.push_back(so);
    json::Value oset = json::Value(json::Object{});
    oset.set("outputs", json::Value(std::move(sub_outs)));
    JAGE_CHECK(sg::add_node(sub, "SubGraphOutput", 0, 0, oset, nid, error));
    JAGE_CHECK(sg::connect(sub, prop_node, 0, nid, 1, error));
    JAGE_CHECK(sg::save_graph(p::join(dir, "rel_half.shadergraph.json"), sub, error));

    sg::Graph master = sg::new_graph("RelMaster", sg::TargetMaterial::Unlit);
    json::Value sg_set = json::Value(json::Object{});
    sg_set.set("subgraph", json::Value("rel_half.shadergraph.json"));
    json::Value iface = json::Value(json::Object{});
    json::Array sg_ins, sg_outs;
    json::Value gi = json::Value(json::Object{}); gi.set("id", json::Value(0)); gi.set("name", json::Value("Scale")); gi.set("type", json::Value("float")); sg_ins.push_back(gi);
    json::Value go = json::Value(json::Object{}); go.set("id", json::Value(1)); go.set("name", json::Value("Out")); go.set("type", json::Value("float")); sg_outs.push_back(go);
    iface.set("inputs", json::Value(std::move(sg_ins)));
    iface.set("outputs", json::Value(std::move(sg_outs)));
    sg_set.set("interface", std::move(iface));
    json::Value pp = json::Value(json::Object{}); pp.set(prop_id, json::Value(0));
    sg_set.set("property_ports", std::move(pp));
    JAGE_CHECK(sg::add_node(master, "SubGraph", 0, 0, sg_set, nid, error));
    const std::string sg_node = nid;
    JAGE_CHECK(sg::set_input(master, sg_node, 0, json::Value(0.5), error));
    for (const std::string& b : master.fragment_blocks) {
        if (master.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor")
            JAGE_CHECK(sg::connect(master, sg_node, 1, b, 0, error));
    }
    sg::GenerateOptions opt;
    opt.resolve_subgraph = sg::folder_subgraph_resolver(dir, {});
    const sg::GeneratedShader gen = sg::generate(master, opt);
    for (const std::string& iss : gen.issues) std::printf("    issue: %s\n", iss.c_str());
    JAGE_CHECK(gen.ok && gen.errors.empty() && gen.issues.empty());
}

JAGE_TEST(shadergraph, gi_albedo_round_trips_and_has_a_bounded_inspector_field) {
    std::string error;
    sg::Graph g = sg::new_graph("indirect", sg::TargetMaterial::Lit);
    JAGE_CHECK(g.to_json().find("target")->find("gi_albedo") == nullptr);
    JAGE_CHECK(sg::set_target(g, "gi_albedo", json::Value(0.25), error));
    sg::Graph copy;
    JAGE_CHECK(copy.from_json(g.to_json(), error));
    const auto doc = copy.to_json();
    const auto* v = doc.find("target")->find("gi_albedo");
    JAGE_CHECK(v && v->as_double() == 0.25);
    for (const json::Value& invalid : {json::Value(-0.1), json::Value(1.1), json::Value("red"), json::Value(false)})
        JAGE_CHECK(!sg::set_target(g, "gi_albedo", invalid, error));
    const auto* type = sg::register_material_schema(copy, "tests/indirect.shadergraph.json");
    const jage::schema::Field* row = nullptr;
    if (type) for (const auto& f : type->fields) if (f.name == "gi_albedo") row = &f;
    JAGE_CHECK(row && row->kind == jage::schema::Kind::F32 && row->has_min && row->min == 0.0 && row->has_max && row->max == 1.0);
    const auto mat = sg::default_material(copy, "tests/indirect.shadergraph.json", "indirect");
    const auto* fallback = mat.find("properties")->find("gi_albedo");
    JAGE_CHECK(fallback && fallback->as_double() == 0.25);
}

JAGE_TEST(shadergraph, terrain_graph_keeps_the_cell_search_out_of_the_plain_fragment) {
    auto g = sg::new_graph("terrain-cell-variants", sg::TargetMaterial::Lit);
    std::string terrain, path, error;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, json::Value(json::Object{}), terrain, error));
    for (const auto& id : g.fragment_blocks) {
        if (g.find_node(id)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, terrain, 0, id, 0, error));
    }
    sg::GenerateOptions opt;
    opt.domain = sg::ShaderDomain::Terrain;
    const auto shader = sg::generate(g, opt);
    JAGE_CHECK(shader.ok && sg::write_generated(shader, path, error));
    namespace sh = jage::shaders;
    sh::CompileRequest req;
    req.source_path = path;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi"), p::join(sh::engine_library_path(), "renderer")};
    req.entry = "fsTerrain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    req.defines = {"JAGE_TERRAIN_DOMAIN=1"};
    req.disabled_warnings = sg::generated_disabled_warnings();
    for (bool cells : {false, true}) {
        if (cells) req.defines.emplace_back("JAGE_TERRAIN_CELLS=1");
        const auto result = sh::compile(req);
        JAGE_CHECK(result.ok);
        const std::string code(result.code.begin(), result.code.end());
        JAGE_CHECK((code.find("stochastic_cells_at") != std::string::npos) == cells);
    }
}

// Every mip mode of every sample node compiles cleanly across every graphics shader target.
JAGE_TEST(shadergraph, every_mip_mode_of_every_sample_node_compiles_for_every_target) {
    // one graph holds them all: each sample goes into a sum for the pixel, and one for the vertex where the mode is made there too
    sg::Graph g = sg::new_graph("mip-modes", sg::TargetMaterial::Unlit);
    std::string error;
    const auto add = [&](std::string_view kind, json::Object settings) { std::string id; JAGE_CHECK(sg::add_node(g, kind, 0, 0, json::Value(std::move(settings)), id, error)); return id; };
    const auto into = [&](std::string& sum, const std::string& sample, int port) {
        if (sum.empty()) { sum = sample + ":" + std::to_string(port); return; }
        const std::size_t colon = sum.rfind(':');
        const std::string both = add("Add", {});
        JAGE_CHECK(sg::connect(g, sum.substr(0, colon), std::stoi(sum.substr(colon + 1)), both, 0, error) && sg::connect(g, sample, port, both, 1, error));
        sum = both + ":2";
    };
    const auto wire = [&](const std::string& sum, const std::string& block) { const std::size_t colon = sum.rfind(':'); JAGE_CHECK(sg::connect(g, sum.substr(0, colon), std::stoi(sum.substr(colon + 1)), block, 0, error)); };
    std::string pixels, vertices;
    std::size_t nodes = 0, modes = 0;
    for (const sg::NodeKind& nk : sg::node_kinds()) {
        const auto setting = std::ranges::find(nk.settings, "mip_mode", &sg::SettingDef::name);
        if (setting == nk.settings.end()) continue;
        ++nodes;
        std::string map;
        for (const auto part : std::views::split(std::string_view(setting->choices), ',')) {
            const std::string mode(part.begin(), part.end());
            ++modes;
            for (const bool vertex : {false, true}) {
                const std::string sample = add(nk.name, {{"mip_mode", json::Value(mode)}});
                sg::Node& node = *g.find_node(sample);
                int texture = -1, out = -1;
                bool in_vertex = false;
                const char* type = "";
                for (const sg::PortDef& pd : sg::node_ports(nk, node, g)) {
                    if (pd.output && out < 0) { out = pd.id; in_vertex = (static_cast<std::uint8_t>(pd.stage) & static_cast<std::uint8_t>(sg::StageMask::Vertex)) != 0; }
                    const char* const holds = pd.type == sg::ValueType::Texture2D ? "texture2d" : pd.type == sg::ValueType::Texture2DArray ? "texture2d_array" : pd.type == sg::ValueType::Texture3D ? "texture3d" : pd.type == sg::ValueType::Cubemap ? "cubemap" : "";
                    if (!pd.output && texture < 0 && holds[0] != '\0') { texture = pd.id; type = holds; }
                    if (pd.name == "Bias" || pd.name == "LOD" || pd.name == "Index") node.inputs[pd.id].value = {1.0f};
                    if (pd.name == "DDX" || pd.name == "DDY") node.inputs[pd.id].value = {0.01f, 0.02f};
                }
                JAGE_CHECK(texture >= 0 && out >= 0);
                if (vertex && !in_vertex) { JAGE_CHECK(sg::remove_node(g, sample, error)); continue; }
                if (map.empty()) {
                    std::string property;
                    JAGE_CHECK(sg::add_property(g, type, std::string(nk.name), "_Map" + std::to_string(nodes), property, error));
                    map = add("Property", {{"property", json::Value(property)}});
                }
                JAGE_CHECK(sg::connect(g, map, 0, sample, texture, error));
                into(vertex ? vertices : pixels, sample, out);
            }
        }
    }
    JAGE_CHECK(nodes >= 3u && modes >= 10u && !vertices.empty());
    std::string moved, alpha;
    JAGE_CHECK(sg::add_block(g, "VertexDescription.MipV#4", moved, error) && sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    wire(vertices, moved);
    JAGE_CHECK(sg::connect(g, add("CustomInterpolator", {{"block", json::Value("MipV")}, {"width", json::Value(4)}}), 0, alpha, 0, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") wire(pixels, b);
    const sg::GeneratedShader gen = sg::generate(g, {});
    std::string path;
    JAGE_CHECK(gen.ok && gen.issues.empty() && sg::write_generated(gen, path, error));
    for (const std::string& target : targets_built_here()) JAGE_CHECK(entry_compiles(path, "vsMain", true, target) && entry_compiles(path, "fsMain", false, target));
}

// Every node kind in each of its choices with its inputs left alone: groups of them, each summed into one pixel, compile for the first target and one more in turn
JAGE_TEST(shadergraph, every_node_kind_compiles_in_each_of_its_choices) {
    std::string error, left, group;
    const auto colour = [](const sg::Graph& of) { for (const std::string& b : of.fragment_blocks) if (of.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") return b; return std::string(); };
    const auto fresh = [] { return sg::new_graph("node-group", sg::TargetMaterial::Unlit); };
    sg::Graph g = fresh();
    std::string sum;
    int sum_port = 0;
    std::size_t kinds = 0, forms = 0, held = 0, groups = 0;
    const std::vector<std::string> targets = targets_built_here();
    const auto compile = [&] {
        if (held == 0) return;
        JAGE_CHECK(sg::connect(g, sum, sum_port, colour(g), 0, error));
        const sg::GeneratedShader gen = sg::generate(g, {});
        std::string path;
        bool good = gen.ok && gen.issues.empty() && sg::write_generated(gen, path, error);
        for (const std::string& e : gen.errors) std::printf("    %s\n", e.c_str());
        for (const std::string& e : gen.issues) std::printf("    %s\n", e.c_str());
        const std::size_t other = 1 + groups++ % (targets.size() - 1);
        if (good) for (const std::size_t t : {std::size_t{0}, other}) good = entry_compiles(path, "fsMain", false, targets[t], sg::ShaderDomain::Mesh, true) && good;
        if (!good) std::printf("    in this group:%s\n", group.c_str());
        JAGE_CHECK(good);
        g = fresh(); sum.clear(); group.clear(); held = 0;
    };
    for (const sg::NodeKind& nk : sg::node_kinds()) {
        if ((nk.requirements & (sg::kNeedsTerrainSurface | sg::kNeedsTerrainSample)) != 0u) continue;  // the terrain's own domain holds them
        std::vector<json::Object> choices(1);
        for (const sg::SettingDef& s : nk.settings) {
            if (s.type == "enum") for (const auto part : std::views::split(s.choices, ',')) choices.push_back({{std::string(s.name), json::Value(std::string(part.begin(), part.end()))}});
            if (s.type == "bool") for (const bool on : {false, true}) choices.push_back({{std::string(s.name), json::Value(on)}});
        }
        const std::size_t before = forms;
        for (const json::Object& choice : choices) {
            sg::Graph one = fresh();
            std::string node, both;
            if (!sg::add_node(one, nk.name, 0, 0, json::Value(choice), node, error)) continue;
            const std::vector<sg::PortDef> ports = sg::node_ports(nk, *one.find_node(node), one);
            const auto out = std::ranges::find_if(ports, [](const sg::PortDef& p) { return p.output && (sg::is_vector(p.type) || p.type == sg::ValueType::DynamicVector || p.type == sg::ValueType::DynamicValue) && p.stage != sg::StageMask::Vertex; });
            if (out == ports.end() || !sg::connect(one, node, out->id, colour(one), 0, error)) continue;
            const sg::GeneratedShader gen = sg::generate(one, {});
            if (!gen.ok || !gen.issues.empty() || !gen.unsupported.empty()) continue;  // it asks for a property, a sub-graph or a terrain
            ++forms; ++held;
            group += " " + std::string(nk.name);
            JAGE_CHECK(sg::add_node(g, nk.name, 0, 0, json::Value(choice), node, error));
            if (sum.empty()) { sum = node; sum_port = out->id; continue; }
            JAGE_CHECK(sg::add_node(g, "Add", 0, 0, json::Value(json::Object{}), both, error));
            JAGE_CHECK(sg::connect(g, sum, sum_port, both, 0, error) && sg::connect(g, node, out->id, both, 1, error));
            sum = both; sum_port = 2;
            if (held == 24) compile();
        }
        if (forms != before) ++kinds; else left += " " + std::string(nk.name);
    }
    compile();
    std::printf("    %zu kinds in %zu forms; left out:%s\n", kinds, forms, left.c_str());
    JAGE_CHECK(kinds >= 150 && groups >= targets.size() - 1);
}

// Bug: an open Screen Position input of two channels got four, so Dither and Scene Depth Difference failed to compile until something was connected
JAGE_TEST(shadergraph, a_node_with_an_open_two_channel_screen_position_compiles) {
    struct Case { const char* node; const char* mode; int out; };
    for (const Case& c : {Case{"Dither", "", 2}, Case{"SceneDepthDifference", "linear01", 0}, Case{"SceneDepthDifference", "raw", 0}, Case{"SceneDepthDifference", "eye", 0}}) {
        sg::Graph g = sg::new_graph(std::string("open-") + c.node + c.mode, sg::TargetMaterial::Unlit);
        std::string node, base, path, error;
        json::Value settings = json::Value(json::Object{});
        if (*c.mode != '\0') settings.set("mode", json::Value(c.mode));
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
        JAGE_CHECK(sg::add_node(g, c.node, 0, 0, settings, node, error) && sg::connect(g, node, c.out, base, 0, error));
        const sg::GeneratedShader gen = sg::generate(g, {});
        JAGE_CHECK(gen.ok && sg::write_generated(gen, path, error));
        for (const std::string& target : targets_built_here()) JAGE_CHECK(entry_compiles(path, "fsMain", false, target));
    }
}

// A graph nobody has edited passes the check on every target the check lists
JAGE_TEST(shadergraph, a_new_graph_compiles_for_every_listed_target) {
    struct Case { const char* name; sg::TargetMaterial material; sg::ShaderDomain domain; const char* entry; };
    const std::vector<std::string> targets = targets_built_here();
    JAGE_CHECK(targets.size() >= jage::shaders::targets().size() - 1);
    for (const Case& c : {Case{"new-lit", sg::TargetMaterial::Lit, sg::ShaderDomain::Mesh, "fsMain"}, Case{"new-unlit", sg::TargetMaterial::Unlit, sg::ShaderDomain::Mesh, "fsMain"}, Case{"new-terrain", sg::TargetMaterial::Lit, sg::ShaderDomain::Terrain, "fsTerrain"}}) {
        sg::GenerateOptions options;
        options.domain = c.domain;
        const sg::GeneratedShader gen = sg::generate(sg::new_graph(c.name, c.material), options);
        std::string path, error;
        JAGE_CHECK(gen.ok && gen.issues.empty() && sg::write_generated(gen, path, error));
        // the lit one on every target, the others on the one with a translator of its own: the sweeps above have them on the rest
        for (const std::string& target : targets)
            if (std::string_view(c.name) == "new-lit" || target == "metal-via-spirv") JAGE_CHECK(entry_compiles(path, c.entry, false, target, c.domain));
    }
}
