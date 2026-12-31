// Shader graph materials in the renderer (manual chapter 21): records, .mat conversion and the large-world scene.
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/shader_internal.hpp"

namespace rn = jage::renderer;
namespace sg = jage::shadergraph;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {
sg::Graph fixture_graph(const std::string& name) {
    sg::Graph g;
    std::string error;
    JAGE_CHECK(sg::load_graph(p::join(std::string(JAGE_GRAPH_FIXTURES), name + ".shadergraph.json"), g, error));
    return g;
}

// While one lives, the user's cache and the shader cache in it lie in `folder`.
struct UserCache {
    explicit UserCache(const std::string& folder) {
        had_ = p::get_env("JAGE_USER_CACHE_DIR", before_);
        JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", folder));
        jage::shaders::set_cache_directory(p::join(p::engine_cache_directory(), "shaders"));
    }
    ~UserCache() {
        (void)(had_ ? p::set_env("JAGE_USER_CACHE_DIR", before_) : p::unset_env("JAGE_USER_CACHE_DIR"));
        jage::shaders::set_cache_directory(shaders_);
    }
    UserCache(const UserCache&) = delete;
    UserCache& operator=(const UserCache&) = delete;
    std::string shaders_ = jage::shaders::cache_directory(), before_;
    bool had_ = false;
};

// Hands out the lowest free slot, so a new allocation takes the address the last freed one had.
struct SlotArena {
    static constexpr std::size_t kSlotBytes = 16384;
    std::array<std::array<std::max_align_t, kSlotBytes / sizeof(std::max_align_t)>, 3> slots{};
    std::array<bool, 3> used{};
    int misses = 0;
};
template <typename T> struct SlotAllocator {
    using value_type = T;
    SlotArena* arena;
    explicit SlotAllocator(SlotArena* a) noexcept : arena(a) {}
    template <typename U> SlotAllocator(const SlotAllocator<U>& o) noexcept : arena(o.arena) {}
    T* allocate(std::size_t n) {
        for (std::size_t i = 0; i < arena->slots.size(); ++i) {
            if (!arena->used[i] && n * sizeof(T) <= SlotArena::kSlotBytes) { arena->used[i] = true; return reinterpret_cast<T*>(arena->slots[i].data()); }
        }
        ++arena->misses;
        return static_cast<T*>(::operator new(n * sizeof(T)));
    }
    void deallocate(T* ptr, std::size_t) noexcept {
        for (std::size_t i = 0; i < arena->slots.size(); ++i) {
            if (static_cast<void*>(ptr) == static_cast<void*>(arena->slots[i].data())) { arena->used[i] = false; return; }
        }
        ::operator delete(ptr);
    }
    template <typename U> bool operator==(const SlotAllocator<U>& o) const noexcept { return arena == o.arena; }
};
}  // namespace

JAGE_TEST(shadergraphmaterials, records_follow_the_graphs_surface_options) {
    // flash: Unlit, transparent, additive, both faces: source alpha times colour plus what stands there, no depth write, no culling
    const sg::MaterialOptions additive = sg::material_options(fixture_graph("flash"), json::Value(json::Object{}));
    const rn::GpuMaterial a = rn::graph_material_record(additive);
    JAGE_CHECK((a.flags & rn::kUnlit) != 0 && (a.flags & rn::kTransparent) != 0 && (a.flags & rn::kDoubleSided) != 0 && (a.flags & rn::kAlphaPremultiply) == 0);
    const rn::RenderState rs = rn::unpack_render_state(a.render_state);
    JAGE_CHECK(rs.blend && rs.src_color == jage::rhi::BlendFactor::SrcAlpha && rs.dst_color == jage::rhi::BlendFactor::One && !rs.depth_write && rs.cull == 0);
    // panel with material overrides: alpha clip, transparent preserve-specular alpha, no shadows cast or received
    const sg::Graph master = fixture_graph("panel");
    json::Object props;
    props.emplace_back("_Surface", json::Value("transparent"));
    props.emplace_back("_AlphaClip", json::Value(true));
    props.emplace_back("_CastShadows", json::Value(false));
    props.emplace_back("_ReceiveShadows", json::Value(false));
    props.emplace_back("_WorkflowMode", json::Value("specular"));
    const rn::GpuMaterial m = rn::graph_material_record(sg::material_options(master, json::Value(props)));
    JAGE_CHECK((m.flags & rn::kTransparent) != 0 && (m.flags & rn::kAlphaClip) != 0 && (m.flags & rn::kShadowCastOff) != 0 && (m.flags & rn::kReceiveShadowsOff) != 0);
    JAGE_CHECK((m.flags & rn::kSpecularWorkflow) != 0 && (m.flags & rn::kAlphaPremultiply) != 0 && (m.flags & rn::kUnlit) == 0);
    const rn::RenderState ms = rn::unpack_render_state(m.render_state);
    JAGE_CHECK(ms.blend && ms.src_color == jage::rhi::BlendFactor::One && ms.dst_color == jage::rhi::BlendFactor::OneMinusSrcAlpha && !ms.depth_write);
    // ZWrite control forces the depth write
    props.emplace_back("_ZWriteControl", json::Value("force_enabled"));
    JAGE_CHECK(rn::unpack_render_state(rn::graph_material_record(sg::material_options(master, json::Value(props))).render_state).depth_write);
    // a graph whose target leaves the depth-normals prepass: the record says so to the renderer
    JAGE_CHECK((m.features & rn::GpuMaterial::kFeatureNoDepthNormals) == 0);
    sg::Graph out_of_prepass = master;
    out_of_prepass.target.depth_normals = false;
    JAGE_CHECK((rn::graph_material_record(sg::material_options(out_of_prepass, json::Value(props))).features & rn::GpuMaterial::kFeatureNoDepthNormals) != 0);
}

// A session held to its project draws a graph for the first time: the shader the engine generated for it is found in the engine's cache and compiles.
JAGE_TEST(shadergraphmaterials, a_confined_session_compiles_a_graph_no_run_has_compiled) {
    const jage::test::TempDir project("sg-confined", false);
    const jage::test::TempDir user_cache("sg-cache");   // of this case alone, not the one in the build folder
    const UserCache moved(user_cache.path());
    sg::GeneratedShader shader = sg::generate(fixture_graph("panel"));
    JAGE_CHECK(shader.ok);
    const std::string mark = "// " + project.path() + "\n";   // no run before this one had this text
    shader.source += mark;
    for (const char c : mark) shader.hash = (shader.hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    const p::ConfinementScope held(p::Confinement{.folders = {project.path()}, .read = {jage::shaders::engine_library_path()}});
    std::string path, error;
    JAGE_CHECK(sg::write_generated(shader, path, error));
    JAGE_CHECK(rn::renderer_shader_path(path) == path);
    const std::string named = p::join(p::join(p::parent_path(path), "../shadergraph"), p::file_name(path));   // as a document of the project could write it
    JAGE_CHECK(rn::renderer_shader_path(named) != named);
    jage::shaders::CompileRequest req;
    req.source_path = path;
    req.search_paths = jage::shaders::library_search_paths(path);
    req.entry = "fsMain";
    req.stage = jage::shaders::Stage::Fragment;
    req.target = jage::shaders::Target::Metal;
    const jage::shaders::CompileResult r = jage::shaders::compile(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const p::EngineRootAccess own(p::EngineRoot::ShaderCache, p::parent_path(path), p::EngineFolderOnly{});
    JAGE_CHECK(p::remove_file(path));
}

// _AlphaToMask on an opaque cutout: the render state and the record carry alpha to coverage; without the clip or on a transparent, nothing does.
JAGE_TEST(shadergraphmaterials, alpha_to_mask_of_an_opaque_cutout_sets_alpha_to_coverage) {
    const sg::Graph master = fixture_graph("panel");
    const auto record = [&](bool clip, bool mask, const char* surface) {
        json::Object props;
        props.emplace_back("_Surface", json::Value(surface));
        props.emplace_back("_AlphaClip", json::Value(clip));
        props.emplace_back("_AlphaToMask", json::Value(mask));
        return rn::graph_material_record(sg::material_options(master, json::Value(props)));
    };
    const auto covered = [](const rn::GpuMaterial& m) { return rn::unpack_render_state(m.render_state).alpha_to_coverage && (m.features & rn::GpuMaterial::kFeatureAlphaToCoverage) != 0; };
    const auto plain = [](const rn::GpuMaterial& m) { return !rn::unpack_render_state(m.render_state).alpha_to_coverage && (m.features & rn::GpuMaterial::kFeatureAlphaToCoverage) == 0; };
    const rn::GpuMaterial cutout = record(true, true, "opaque");
    JAGE_CHECK(covered(cutout) && plain(record(true, false, "opaque")) && plain(record(false, true, "opaque")) && plain(record(true, true, "transparent")));
    // the flag keeps the rest of the state
    rn::RenderState rs = rn::unpack_render_state(cutout.render_state);
    rs.alpha_to_coverage = false;
    JAGE_CHECK(rn::make_render_state(rs) == record(true, false, "opaque").render_state && cutout.render_state != record(true, false, "opaque").render_state);
}

JAGE_TEST(shadergraphmaterials, fog_max_packs_into_gpu_material_and_runtime_material) {
    JAGE_CHECK(sizeof(rn::GpuMaterial) == 448u && offsetof(rn::GpuMaterial, fog_max) == 432u);
    const sg::Graph lit = fixture_graph("panel");
    const sg::Graph unlit = fixture_graph("flash");
    json::Object props;
    props.emplace_back("fog_max", json::Value(0.85));
    const rn::GpuMaterial lit_rec = rn::graph_material_record(sg::material_options(lit, json::Value(props)));
    const rn::GpuMaterial unlit_rec = rn::graph_material_record(sg::material_options(unlit, json::Value(props)));
    JAGE_CHECK(std::fabs(lit_rec.fog_max - 0.85f) < 1e-6f);
    JAGE_CHECK(unlit_rec.fog_max == 1.0f);

    // RuntimeMaterial::set_float / get_float on Lit vs Unlit graph materials.
    auto lit_src = std::make_shared<rn::GraphMaterialSource>(rn::GraphMaterialSource{std::string(JAGE_GRAPH_FIXTURES), lit, std::make_shared<const rn::GraphGuidMap>()});
    rn::RuntimeMaterial rm_lit(lit_src, sg::default_material(lit, "panel.shadergraph.json", "panel"));
    float v = 0.0f;
    JAGE_CHECK(rm_lit.get_float("fog_max", v) && v == 1.0f);
    const std::uint64_t rv0 = rm_lit.record_version();
    JAGE_CHECK(rm_lit.set_float("fog_max", 0.85f));
    JAGE_CHECK(rm_lit.record_version() > rv0);
    JAGE_CHECK(rm_lit.get_float("fog_max", v) && std::fabs(v - 0.85f) < 1e-6f);
    JAGE_CHECK(rm_lit.set_float("fog_max", 2.0f) && rm_lit.get_float("fog_max", v) && v == 1.0f);
    JAGE_CHECK(rm_lit.set_float("fog_max", -0.5f) && rm_lit.get_float("fog_max", v) && v == 0.0f);
    JAGE_CHECK(!rm_lit.set_float("fog_max", std::numeric_limits<float>::quiet_NaN()));

    auto unlit_src = std::make_shared<rn::GraphMaterialSource>(rn::GraphMaterialSource{std::string(JAGE_GRAPH_FIXTURES), unlit, std::make_shared<const rn::GraphGuidMap>()});
    rn::RuntimeMaterial rm_unlit(unlit_src, sg::default_material(unlit, "flash.shadergraph.json", "flash"));
    JAGE_CHECK(!rm_unlit.get_float("fog_max", v));
    JAGE_CHECK(!rm_unlit.set_float("fog_max", 0.5f));
}

// load_graph_material and prepare_graph_material resolve guid: sub-graphs and includes from the project manifest.
JAGE_TEST(shadergraphmaterials, load_and_prepare_graph_material_resolve_guid_subgraphs_and_includes) {
    const jage::test::TempDir tmp("sg-guid-runtime", false);
    const std::string assets_dir = tmp.child("assets");
    const std::string graphs_dir = p::join(assets_dir, "graphs");
    const std::string shared_dir = p::join(assets_dir, "shared");
    JAGE_CHECK(p::create_directories(graphs_dir) && p::create_directories(shared_dir));

    // Custom HLSL include and sub-graph live in a sibling folder, referenced only by guid: from the master graph.
    const std::string inc_rel = "shared/tint.hlsl";
    JAGE_CHECK(p::write_text(p::join(assets_dir, inc_rel), "void GuidTint_float(float s, out float3 Out) { Out = float3(s, 0.25, 0.5); }\n"));

    sg::Graph sub;
    sub.name = "GuidHalf";
    sub.kind = sg::GraphKind::SubGraph;
    std::string prop_id, nid, error;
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
    const std::string sub_out = nid;
    JAGE_CHECK(sg::connect(sub, prop_node, 0, sub_out, 1, error));
    const std::string sub_rel = "shared/guid_half.shadergraph.json";
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, sub_rel), sub, error));

    const std::string sub_guid = "aaaa1111222233334444555566667777";
    const std::string inc_guid = "bbbb1111222233334444555566667777";

    sg::Graph master = sg::new_graph("GuidMaster", sg::TargetMaterial::Unlit);
    json::Value sg_set = json::Value(json::Object{});
    sg_set.set("subgraph", json::Value("guid:" + sub_guid));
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
    JAGE_CHECK(sg::set_input(master, sg_node, 0, json::Value(0.75), error));

    json::Value cf_set = json::Value(json::Object{});
    cf_set.set("function", json::Value("GuidTint"));
    cf_set.set("source_type", json::Value("file"));
    cf_set.set("file", json::Value("guid:" + inc_guid));
    json::Array cf_ins, cf_outs;
    json::Value ci = json::Value(json::Object{}); ci.set("id", json::Value(0)); ci.set("name", json::Value("s")); ci.set("type", json::Value("float")); cf_ins.push_back(ci);
    json::Value co = json::Value(json::Object{}); co.set("id", json::Value(1)); co.set("name", json::Value("Out")); co.set("type", json::Value("vector3")); cf_outs.push_back(co);
    cf_set.set("inputs", json::Value(std::move(cf_ins)));
    cf_set.set("outputs", json::Value(std::move(cf_outs)));
    JAGE_CHECK(sg::add_node(master, "CustomFunction", 0, 0, cf_set, nid, error));
    const std::string cf_node = nid;

    std::string base_block;
    for (const std::string& b : master.fragment_blocks)
        if (master.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty());
    JAGE_CHECK(sg::connect(master, sg_node, 1, cf_node, 0, error));
    JAGE_CHECK(sg::connect(master, cf_node, 1, base_block, 0, error));

    const std::string master_rel = "graphs/guid_master.shadergraph.json";
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, master_rel), master, error));

    jage::assets::Manifest manifest;
    JAGE_CHECK(manifest.load(tmp.child("assets.manifest.json")));
    jage::assets::ManifestEntry e_sub;
    e_sub.id = jage::assets::AssetId{0x1976000000000001ull};
    e_sub.path = sub_rel;
    e_sub.legacy_id = sub_guid;
    e_sub.licence = "proprietary";
    manifest.add(e_sub);
    jage::assets::ManifestEntry e_inc;
    e_inc.id = jage::assets::AssetId{0x1976000000000002ull};
    e_inc.path = inc_rel;
    e_inc.legacy_id = inc_guid;
    e_inc.licence = "proprietary";
    manifest.add(e_inc);
    JAGE_CHECK(manifest.save());

    const json::Value mat = sg::default_material(master, master_rel, "GuidMaster");
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore materials(*dev);
    std::string warnings;
    void* prev_user = nullptr;
    const auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity >= jage::core::Severity::Warning) static_cast<std::string*>(u)->append(d.message).append("\n");
    }, &warnings);
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    const std::uint32_t idx = rn::load_graph_material(materials, textures, "test/guid-master", mat, assets_dir, none, issues);
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    if (!warnings.empty()) std::printf("    load warnings:\n%s", warnings.c_str());
    for (const std::string& iss : issues) std::printf("    load issue: %s\n", iss.c_str());
    JAGE_CHECK(warnings.empty() && issues.empty() && materials.shader_of(idx).starts_with("ShaderGraph:"));

    rn::PreparedGraphMaterial prep;
    const bool prep_ok = rn::prepare_graph_material("test/guid-master-prep", mat, assets_dir, [](std::string_view, int def) { return def; }, prep);
    for (const std::string& iss : prep.generated.issues) std::printf("    prep generated issue: %s\n", iss.c_str());
    JAGE_CHECK(prep_ok && prep.ok && prep.issues.empty() && prep.generated.issues.empty());
    JAGE_CHECK(prep.generated.source.find("float3(s, 0.25, 0.5)") != std::string::npos);
}

// Bug: a graph material of a project opened through a link listed none of its files, so a saved sub-graph showed nowhere until the next start.
JAGE_TEST(shadergraphmaterials, a_graph_of_a_project_opened_through_a_link_lists_the_files_it_read) {
    const jage::test::TempDir tmp("sg-link-files", false);
    const std::string project = tmp.child("project"), opened = tmp.child("opened"), folder = p::join(project, "assets/paint");
    JAGE_CHECK(p::create_directories(folder) && p::create_directory_link(project, opened));
    JAGE_CHECK(p::write_text(p::join(folder, "tone.shadergraph.json"), R"({"format": "jage-shadergraph", "version": 1, "name": "Tone", "kind": "subgraph", "properties": [], "edges": [], "nodes": [{"id": "o", "kind": "SubGraphOutput", "position": [0.0, 0.0],
        "settings": {"outputs": [{"id": 1, "name": "Out", "type": "float"}]}, "inputs": {"1": {"value": [0.5]}}}]})"));
    JAGE_CHECK(p::write_text(p::join(folder, "paint.shadergraph.json"), R"({"format": "jage-shadergraph", "version": 1, "name": "Paint", "kind": "shader", "target": {"material": "unlit", "surface": "opaque"}, "properties": [], "fragment_blocks": ["b"],
        "nodes": [{"id": "b", "kind": "Block", "position": [0.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
                  {"id": "t", "kind": "SubGraph", "position": [0.0, 0.0], "settings": {"subgraph": "tone.shadergraph.json", "interface": {"inputs": [], "outputs": [{"id": 1, "name": "Out", "type": "float"}]}}, "inputs": {}}],
        "edges": [{"from": ["t", 1], "to": ["b", 0]}]})"));
    const json::Value material(json::Object{{"shader", json::Value("ShaderGraph")}, {"graph", json::Value("paint/paint.shadergraph.json")}});
    for (const std::string& root : {project, opened}) {
        rn::PreparedGraphMaterial prep;
        JAGE_CHECK(rn::prepare_graph_material("paint", material, p::join(root, "assets"), {}, prep));
        std::printf("    %s: %zu files\n", std::string(p::file_name(root)).c_str(), prep.files.size());
        JAGE_CHECK(prep.files == (std::vector<std::string>{"paint/paint.shadergraph.json", "paint/tone.shadergraph.json"}));
    }
}

// After two manifest swaps between reads a snapshot may sit at the first one's address; its guid still names the new path.
JAGE_TEST(shadergraphmaterials, guid_cache_follows_two_manifest_swaps_to_the_new_path) {
    const jage::test::TempDir tmp("sg-guid-cache", false);
    const std::string assets_dir = tmp.child("assets");
    JAGE_CHECK(p::create_directories(assets_dir));
    const std::string guid = "3172aaaa3172bbbb3172cccc3172dddd";
    SlotArena arena;
    const auto snapshot = [&](const std::string& path) {
        jage::assets::Manifest m;
        jage::assets::ManifestEntry e;
        e.id = jage::assets::AssetId{0x3172000000000001ull};
        e.path = path;
        e.legacy_id = guid;
        e.licence = "proprietary";
        m.add(e);
        return std::allocate_shared<const jage::assets::Manifest>(SlotAllocator<jage::assets::Manifest>(&arena), std::move(m));
    };
    const auto path_of = [&](const rn::GraphGuidMap& map) {
        const auto it = map.find(guid);
        return it != map.end() ? it->second : std::string();
    };
    rn::GraphGuidCache cache;
    std::shared_ptr<const jage::assets::Manifest> first = snapshot("shared/old.shadergraph.json");
    const jage::assets::Manifest* first_address = first.get();
    JAGE_CHECK(path_of(*cache.get(first, assets_dir)).ends_with("old.shadergraph.json"));
    std::shared_ptr<const jage::assets::Manifest> second = snapshot("shared/mid.shadergraph.json");
    first.reset();
    std::shared_ptr<const jage::assets::Manifest> third = snapshot("shared/new.shadergraph.json");
    second.reset();
    JAGE_CHECK(arena.misses == 0);
    if (third.get() == first_address) std::printf("    the third snapshot took the first one's address\n");
    const std::string resolved = path_of(*cache.get(third, assets_dir));
    if (!resolved.ends_with("new.shadergraph.json")) std::printf("    guid resolved to %s\n", resolved.c_str());
    JAGE_CHECK(resolved.ends_with("new.shadergraph.json"));
    JAGE_CHECK(cache.get(third, assets_dir) == cache.get(third, assets_dir));
}

// Bug: every graph material without a map handed in, the terrain's surface and the vegetation's bake each read the project's whole manifest
// again and resolved the links of every file it lists, on the frame thread.
JAGE_TEST(shadergraphmaterials, a_projects_manifest_is_read_once_for_its_guids_until_a_write_changes_it) {
    const jage::test::TempDir tmp("sg-guids-kept", false);
    const std::string assets_dir = tmp.child("assets"), file = tmp.child("assets.manifest.json");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/rock.shadergraph.json"), "{}") && p::write_text(p::join(assets_dir, "graphs/rock.png"), "png"));
    std::uint64_t next = 0x3596000000000001ull;
    const auto list = [&](std::initializer_list<const char*> paths) {
        jage::assets::Manifest m;
        JAGE_CHECK(m.load(file));
        for (const char* path : paths) {
            jage::assets::ManifestEntry e;
            e.id = jage::assets::AssetId{next++};
            e.path = path;
            e.legacy_id = std::string("old-") + path;
            e.licence = "proprietary";
            m.add(e);
        }
        JAGE_CHECK(m.save());
        p::sleep_ns(30'000'000);
    };
    list({"graphs/rock.shadergraph.json", "graphs/rock.png"});
    const std::uint64_t before = rn::project_graph_guids_read();
    const std::shared_ptr<const rn::GraphGuidMap> first = rn::project_graph_guids(assets_dir);
    JAGE_CHECK(first->contains("old-graphs/rock.shadergraph.json") && first->contains("3596000000000001"));
    JAGE_CHECK(!first->contains("old-graphs/rock.png"));  // a picture is no graph and no shader text
    p::FileIdentity id;
    const bool shows = p::file_identity(file, id) && p::read_holds(id, p::wall_ns()) && p::on_local_volume(file);  // else it is read each time
    JAGE_CHECK((rn::project_graph_guids(assets_dir) == first) == shows);
    JAGE_CHECK(rn::project_graph_guids_read() == before + (shows ? 1 : 2));
    list({"graphs/sand.shadergraph.json"});
    JAGE_CHECK(rn::project_graph_guids(assets_dir)->size() > first->size());
    JAGE_CHECK(rn::project_graph_guids(tmp.child("elsewhere/assets"))->empty());
}

JAGE_TEST(shadergraphmaterials, load_graph_material_reports_missing_guid_and_guid_cycle) {
    const jage::test::TempDir tmp("sg-guid-errors", false);
    const std::string assets_dir = tmp.child("assets");
    const std::string graphs_dir = p::join(assets_dir, "graphs");
    const std::string shared_dir = p::join(assets_dir, "shared");
    JAGE_CHECK(p::create_directories(graphs_dir) && p::create_directories(shared_dir));

    const auto make_sub_calling = [](std::string_view name, const std::string& target_ref) {
        sg::Graph sub;
        sub.name = std::string(name);
        sub.kind = sg::GraphKind::SubGraph;
        std::string nid, err;
        json::Value sg_set = json::Value(json::Object{});
        sg_set.set("subgraph", json::Value(target_ref));
        json::Value iface = json::Value(json::Object{});
        json::Array sg_outs;
        json::Value go = json::Value(json::Object{}); go.set("id", json::Value(1)); go.set("name", json::Value("Out")); go.set("type", json::Value("float")); sg_outs.push_back(go);
        iface.set("inputs", json::Value(json::Array{}));
        iface.set("outputs", json::Value(std::move(sg_outs)));
        sg_set.set("interface", std::move(iface));
        (void)sg::add_node(sub, "SubGraph", 0, 0, sg_set, nid, err);
        const std::string call_node = nid;
        json::Array sub_outs;
        json::Value so = json::Value(json::Object{}); so.set("id", json::Value(1)); so.set("name", json::Value("Out")); so.set("type", json::Value("float")); sub_outs.push_back(so);
        json::Value oset = json::Value(json::Object{}); oset.set("outputs", json::Value(std::move(sub_outs)));
        (void)sg::add_node(sub, "SubGraphOutput", 0, 0, oset, nid, err);
        (void)sg::connect(sub, call_node, 1, nid, 1, err);
        return sub;
    };

    const std::string guid_a = "1111aaaa2222bbbb3333cccc4444dddd";
    const std::string guid_b = "5555aaaa6666bbbb7777cccc8888dddd";
    const std::string guid_missing = "9999dead9999dead9999dead9999dead";
    std::string error;
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "shared/a.shadergraph.json"), make_sub_calling("CycleA", "guid:" + guid_b), error));
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "shared/b.shadergraph.json"), make_sub_calling("CycleB", "guid:" + guid_a), error));

    jage::assets::Manifest manifest;
    JAGE_CHECK(manifest.load(tmp.child("assets.manifest.json")));
    for (const auto& [id, rel, legacy] : std::vector<std::tuple<std::uint64_t, std::string, std::string>>{
             {0x1976000000000011ull, "shared/a.shadergraph.json", guid_a},
             {0x1976000000000012ull, "shared/b.shadergraph.json", guid_b},
         }) {
        jage::assets::ManifestEntry e;
        e.id = jage::assets::AssetId{id};
        e.path = rel;
        e.legacy_id = legacy;
        e.licence = "proprietary";
        manifest.add(e);
    }
    JAGE_CHECK(manifest.save());

    const auto make_master = [&](std::string_view name, const std::string& target_ref, const std::string& rel) {
        sg::Graph master = sg::new_graph(name, sg::TargetMaterial::Unlit);
        std::string nid, err;
        json::Value sg_set = json::Value(json::Object{});
        sg_set.set("subgraph", json::Value(target_ref));
        json::Value iface = json::Value(json::Object{});
        json::Array sg_outs;
        json::Value go = json::Value(json::Object{}); go.set("id", json::Value(1)); go.set("name", json::Value("Out")); go.set("type", json::Value("float")); sg_outs.push_back(go);
        iface.set("inputs", json::Value(json::Array{}));
        iface.set("outputs", json::Value(std::move(sg_outs)));
        sg_set.set("interface", std::move(iface));
        JAGE_CHECK(sg::add_node(master, "SubGraph", 0, 0, sg_set, nid, err));
        for (const std::string& b : master.fragment_blocks) {
            if (master.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor")
                JAGE_CHECK(sg::connect(master, nid, 1, b, 0, err));
        }
        JAGE_CHECK(sg::save_graph(p::join(assets_dir, rel), master, err));
        return sg::default_material(master, rel, name);
    };

    const json::Value mat_missing = make_master("MissingMaster", "guid:" + guid_missing, "graphs/missing.shadergraph.json");
    const json::Value mat_cycle = make_master("CycleMaster", "guid:" + guid_a, "graphs/cycle.shadergraph.json");

    const auto collect_issues = [](const rn::PreparedGraphMaterial& prep) {
        std::string all;
        for (const std::string& e : prep.generated.errors) all += e + "; ";
        for (const std::string& e : prep.generated.issues) all += e + "; ";
        for (const std::string& e : prep.issues) all += e + "; ";
        return all;
    };

    rn::PreparedGraphMaterial prep_missing;
    (void)rn::prepare_graph_material("test/guid-missing", mat_missing, assets_dir, [](std::string_view, int def) { return def; }, prep_missing);
    const std::string missing_joined = collect_issues(prep_missing);
    if (missing_joined.find("unknown sub-graph guid:" + guid_missing) == std::string::npos)
        std::printf("    missing_joined: %s\n", missing_joined.c_str());
    JAGE_CHECK(missing_joined.find("unknown sub-graph guid:" + guid_missing) != std::string::npos);

    rn::PreparedGraphMaterial prep_cycle;
    (void)rn::prepare_graph_material("test/guid-cycle", mat_cycle, assets_dir, [](std::string_view, int def) { return def; }, prep_cycle);
    const std::string cycle_joined = collect_issues(prep_cycle);
    if (cycle_joined.find("sub-graph cycle at guid:" + guid_a) == std::string::npos)
        std::printf("    cycle_joined: %s\n", cycle_joined.c_str());
    JAGE_CHECK(cycle_joined.find("sub-graph cycle at guid:" + guid_a) != std::string::npos);
}

JAGE_TEST(shadergraphmaterials, a_link_to_shared_project_assets_keeps_the_graph_and_stencil) {
    const jage::test::TempDir tmp("graph-shared");
    const std::string assets = tmp.child("assets"), shared = tmp.child("shared");
    JAGE_CHECK(p::create_directories(assets) && p::create_directories(shared));
    sg::Graph graph = sg::new_graph("Shared", sg::TargetMaterial::Unlit);
    graph.target.stencil_compare = sg::StencilCompare::Always;
    graph.target.stencil_pass = sg::StencilOp::Replace;
    std::string path, error;
    JAGE_CHECK(sg::save_graph(p::join(shared, "shared.json"), graph, error));
    JAGE_CHECK(p::write_text(p::join(shared, "shared.material.json"), R"({"shader":"ShaderGraph","graph":"shared/shared.json"})"));
    JAGE_CHECK(p::create_directory_link(shared, p::join(assets, "shared")));
    JAGE_CHECK(p::create_directory_link(assets, p::join(shared, "cycle")));
    JAGE_CHECK(rn::resolve_material_graph_path(assets, "shared/shared.json", path, error) && p::exists(path));
    JAGE_CHECK(rn::project_uses_stencil(tmp.path()));
    JAGE_CHECK(rn::project_uses_stencil(tmp.path()));
}

// The kept answers name no folder: a project that moved, its file times kept, reads no material and no graph again.
JAGE_TEST(shadergraphmaterials, the_stencil_answers_of_a_moved_project_hold_for_its_graph_materials) {
    const jage::test::TempDir tmp("sg-stencil-moved", false);
    const std::string first = tmp.child("first"), second = tmp.child("second");
    JAGE_CHECK(p::create_directories(p::join(first, "assets")));
    sg::Graph graph = sg::new_graph("Moved", sg::TargetMaterial::Unlit);
    graph.target.stencil_compare = sg::StencilCompare::Always;
    graph.target.stencil_pass = sg::StencilOp::Replace;
    std::string error, kept;
    JAGE_CHECK(sg::save_graph(p::join(first, "assets/moved.json"), graph, error));
    JAGE_CHECK(p::write_text(p::join(first, "assets/moved.material.json"), R"({"shader":"ShaderGraph","graph":"moved.json"})"));
    JAGE_CHECK(rn::project_uses_stencil(first) && p::read_text(p::join(first, "cache/stencil-scan.json"), kept));
    JAGE_CHECK(kept.find("\"assets/moved.json\"") != std::string::npos && kept.find(first) == std::string::npos);
    rn::forget_project_stencil_scans();
    JAGE_CHECK(p::rename(first, second));
    const std::uint64_t before = rn::project_stencil_reads();
    JAGE_CHECK(rn::project_uses_stencil(second) && rn::project_stencil_reads() == before);
}

// Bug: the shader census, which reads no texture, called every own texture of a terrain surface graph missing.
JAGE_TEST(shadergraphmaterials, a_terrain_graph_made_without_a_loader_calls_no_texture_missing) {
    const jage::test::TempDir tmp("terrain-graph-textures");
    JAGE_CHECK(p::write_text(tmp.child("ground.shadergraph.json"), R"({"format": "jage-shadergraph", "version": 1, "name": "Ground", "kind": "shader",
        "target": {"material": "lit", "surface": "opaque"}, "properties": [{"id": "p_own", "name": "Own", "reference": "_Own", "type": "texture2d"}], "fragment_blocks": ["b_base"],
        "nodes": [{"id": "b_base", "kind": "Block", "position": [480.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
                  {"id": "n_own", "kind": "Property", "position": [0.0, 0.0], "settings": {"property": "p_own"}},
                  {"id": "n_colour", "kind": "SampleTexture2D", "position": [240.0, 0.0]}],
        "edges": [{"from": ["n_own", 0], "to": ["n_colour", 1]}, {"from": ["n_colour", 0], "to": ["b_base", 0]}]})"));
    const json::Value material(json::Object{{"shader", json::Value("ShaderGraph")}, {"graph", json::Value("ground.shadergraph.json")}, {"textures", json::Value(json::Object{{"_Own", json::Value("own.png")}})}});
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    rn::MaterialStore materials(*dev);
    rn::TextureStore textures(*dev);
    const rn::MaterialTextureLoader refuses = [](const std::string&, jage::assets::Image&) { return false; };
    int missing = 0;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) { if (d.message.find("_Own: texture own.png did not load") != std::string_view::npos) ++*static_cast<int*>(to); }, &missing);
    std::uint32_t index = 0;
    std::string error;
    const bool shaders = rn::load_terrain_graph_material(materials, textures, "ground", material, tmp.path(), {}, sg::ShaderDomain::Terrain, {}, {}, index, error);
    const int unread = missing;
    const bool drawn = rn::load_terrain_graph_material(materials, textures, "ground-drawn", material, tmp.path(), refuses, sg::ShaderDomain::Terrain, {}, {}, index, error);
    jage::core::replace_diagnostic_sink(before, user);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(shaders && drawn && unread == 0 && missing == 1);
}

JAGE_TEST(shadergraphmaterials, a_material_graph_reference_outside_the_assets_folder_is_refused_as_missing) {
    const jage::test::TempDir tmp("sg-mat-roots", false);
    const std::string base = tmp.child("project");
    const std::string assets = p::join(base, "assets"), outside = tmp.child("outside");
    JAGE_CHECK(p::create_directories(assets) && p::create_directories(outside));
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(std::string(JAGE_GRAPH_FIXTURES), "flash.shadergraph.json"), graph_text));
    sg::Graph stencil = sg::new_graph("Stencil", sg::TargetMaterial::Unlit);
    stencil.target.stencil_compare = sg::StencilCompare::Always;
    stencil.target.stencil_pass = sg::StencilOp::Replace;
    std::string error;
    JAGE_CHECK(sg::save_graph(p::join(outside, "stencil.shadergraph.json"), stencil, error));
    JAGE_CHECK(p::write_text(p::join(assets, "stencil.material.json"), R"({"shader":"ShaderGraph","graph":"../../outside/stencil.shadergraph.json"})"));
    JAGE_CHECK(!rn::project_uses_stencil(base));
    JAGE_CHECK(p::create_directory_link(outside, p::join(assets, "link_out")));
    JAGE_CHECK(!rn::project_uses_stencil(base));
    JAGE_CHECK(sg::save_graph(p::join(assets, "stencil.json"), stencil, error));
    JAGE_CHECK(p::write_text(p::join(assets, "stencil.material.json"), R"({"shader":"ShaderGraph","graph":"stencil.json"})"));
    JAGE_CHECK(rn::project_uses_stencil(base));
    JAGE_CHECK(rn::project_uses_stencil(base));
    const std::string outside_graph = p::join(outside, "secret.shadergraph.json");
    const std::string inside_graph = p::join(assets, "inside.shadergraph.json");
    JAGE_CHECK(p::write_text(outside_graph, graph_text) && p::write_text(inside_graph, graph_text));
    const auto make_mat = [](const std::string& ref, bool texture = true) {
        const json::Value maps(json::Object{{"_MainTex", json::Value("main.png")}});
        return json::Value(json::Object{{"textures", texture ? maps : json::Value(json::Object{})}, {"format", json::Value("jage-material")}, {"shader", json::Value("ShaderGraph")}, {"graph", json::Value(ref)}});
    };
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    rn::MaterialStore materials(*dev);
    rn::TextureStore textures(*dev);
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    const std::vector<std::string> refused = {"link_out/secret.shadergraph.json", "../outside/secret.shadergraph.json", "../../outside/secret.shadergraph.json", "../../outside/missing.shadergraph.json", outside_graph, "/inside.shadergraph.json", "C:/inside.shadergraph.json"};
    const std::string linked = p::join(base, "linked_assets");
    JAGE_CHECK(p::create_directory_link(outside, linked));
    JAGE_CHECK(rn::graph_material_textures(make_mat("secret.shadergraph.json"), linked).empty());
    for (const std::string& ref : refused) {
        JAGE_CHECK(rn::graph_material_textures(make_mat(ref), assets).empty());
        std::uint32_t terrain = 0;
        JAGE_CHECK(!rn::load_terrain_graph_material(materials, textures, "terrain/" + ref, make_mat(ref), assets, none, sg::ShaderDomain::Terrain, {}, {}, terrain, error));
        JAGE_CHECK(error == "terrain surface shader graph " + ref + " did not load: cannot read " + p::join(assets, ref));
        std::vector<std::string> issues;
        bool missing_called = false;
        const std::uint32_t idx = rn::load_graph_material(materials, textures, "k/" + ref, make_mat(ref), assets, none, issues, {}, nullptr,
                                                          [&](std::string_view kind, std::string_view r) { if (kind == "graph" && r == ref) missing_called = true; });
        const std::string want = "shader graph " + ref + " did not load: cannot read " + p::join(assets, ref);
        if (idx != materials.default_material() || issues.size() != 1 || issues[0] != want)
            std::printf("    load_graph_material(%s): idx=%u issues=%zu (%s)\n", ref.c_str(), idx, issues.size(), issues.empty() ? "" : issues[0].c_str());
        JAGE_CHECK(idx == materials.default_material() && missing_called && issues.size() == 1 && issues[0] == want);
        rn::PreparedGraphMaterial prep;
        bool prep_missing = false;
        const bool prep_ok = rn::prepare_graph_material("k/" + ref, make_mat(ref), assets, {}, prep,
                                                        [&](std::string_view kind, std::string_view r) { if (kind == "graph" && r == ref) prep_missing = true; });
        if (prep_ok || prep.issues.size() != 1 || prep.issues[0] != want)
            std::printf("    prepare_graph_material(%s): ok=%d issues=%zu (%s)\n", ref.c_str(), prep_ok ? 1 : 0, prep.issues.size(), prep.issues.empty() ? "" : prep.issues[0].c_str());
        JAGE_CHECK(!prep_ok && prep_missing && prep.issues.size() == 1 && prep.issues[0] == want);
    }
    JAGE_CHECK(!rn::graph_material_textures(make_mat("inside.shadergraph.json"), assets).empty());
    std::vector<std::string> ok_issues;
    const std::uint32_t ok_idx = rn::load_graph_material(materials, textures, "k/inside", make_mat("inside.shadergraph.json", false), assets, none, ok_issues);
    JAGE_CHECK(ok_idx != materials.default_material() && ok_issues.empty());
    rn::PreparedGraphMaterial ok_prep;
    JAGE_CHECK(rn::prepare_graph_material("k/inside", make_mat("inside.shadergraph.json", false), assets, {}, ok_prep) && ok_prep.ok);
    (void)p::remove_directory(base);
}

