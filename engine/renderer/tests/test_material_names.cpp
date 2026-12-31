// The names a material file may use: what the scan says of the others, and the reference made from the slots the binder reads (manual 15,
// "Names a shader does not know").
#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/material_names.hpp"
#include "jage/test/test.hpp"

#include "../src/material_slots.hpp"

namespace a = jage::assets;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace rn = jage::renderer;

namespace {
struct Project {
    jage::test::TempDir dir;
    explicit Project(const char* tag) : dir(tag) { JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), R"({"format":"jage-project","version":1,"name":"names"})")); }
    [[nodiscard]] std::string file(std::string_view path) const { return p::join(p::join(dir.path(), "assets"), path); }
    void write(std::string_view path, std::string_view text) const { JAGE_CHECK(p::create_directories(std::string(p::parent_path(file(path)))) && p::write_text(file(path), std::string(text))); }
    // every issue of a scan, "<path>: <reason>"
    [[nodiscard]] std::vector<std::string> scan() const {
        std::vector<std::string> out;
        a::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::Issue& i : db.issues()) out.push_back(i.path + ": " + i.reason);
        JAGE_CHECK(db.save());
        std::sort(out.begin(), out.end());
        for (const std::string& s : out) std::printf("    %s\n", s.c_str());
        return out;
    }
};

std::string lit(std::string_view properties, std::string_view textures = "") {
    return "{\"format\":\"jage-material\",\"version\":2,\"name\":\"m\",\"shader\":\"Lit\",\"properties\":{" + std::string(properties) + "},\"textures\":{" + std::string(textures) + "}}";
}

constexpr std::string_view kGraph = R"({"format":"jage-shadergraph","version":1,"name":"tint","target":{"material":"unlit"},"properties":[{"id":"t","name":"Tint","reference":"_Tint","type":"color","value":[1,1,1,1]},{"id":"m","name":"Map","reference":"_Map","type":"texture2d"}],"nodes":[],"edges":[]})";
std::string of_graph(std::string_view properties, std::string_view textures = "") {
    return "{\"format\":\"jage-material\",\"version\":2,\"name\":\"m\",\"shader\":\"ShaderGraph\",\"graph\":\"shaders/tint.shadergraph.json\",\"properties\":{" + std::string(properties) + "},\"textures\":{" + std::string(textures) + "}}";
}
}  // namespace

JAGE_TEST(materials, a_scan_names_what_a_built_in_shader_does_not_know_and_keeps_the_file) {
    const Project project("material-names");
    const std::string known = lit(R"("_BaseColor":[1,0,0,1],"_Smoothness":0.2,"_Stochastic":{"enabled":true})", R"("_BumpMap":"","_DetailMask":"")");
    const std::string typo = lit(R"("_Bogus":1.0,"_Smothness":0.2,"_StencilRef":3,"_BumpMap":1,"_Stochastic":{"bandd":0.1})", R"("_BmpMap":"","_Bogus":"")");
    project.write("materials/known.material.json", known);
    project.write("materials/typo.material.json", typo);
    const std::vector<std::string> said = project.scan();
    const std::string at = "materials/typo.material.json: unknown ";
    JAGE_CHECK(said == (std::vector<std::string>{at + "property \"_Bogus\" of shader Lit, ignored: the closest known name is \"_Blend\"",
                                                 at + "property \"_BumpMap\" of shader Lit, ignored: it is a texture slot and belongs under \"textures\"",
                                                 at + "property \"_Smothness\" of shader Lit, ignored: the closest known name is \"_Smoothness\"",
                                                 at + "property \"_StencilRef\" of shader Lit, ignored: the closest known name is \"stencil_ref\"",
                                                 at + "property \"bandd\" of shader Lit, ignored: the closest known name is \"band\"",
                                                 at + "texture slot \"_BmpMap\" of shader Lit, ignored: the closest known name is \"_BumpMap\"",
                                                 at + "texture slot \"_Bogus\" of shader Lit, ignored: the closest known name is \"_BaseMap\""}));
    std::string kept;
    JAGE_CHECK(p::read_text(project.file("materials/typo.material.json"), kept) && kept == typo);
    // the command line: the same lines, no error
    for (const std::string_view verb : {"scan", "status"}) {
        const std::string_view args[] = {"assets", verb, project.dir.path()};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 0));
        JAGE_CHECK(res.stdout_text.find("1 with issues") != std::string::npos && res.stdout_text.find("issue " + at + "property \"_Smothness\"") != std::string::npos);
    }
    // one file imported by itself says it too, and a corrected file says nothing
    project.write("materials/late.material.json", typo);
    a::Database db(project.dir.path());
    JAGE_CHECK(db.open());
    db.scan_of({"materials/late.material.json"});
    const auto late = db.find_path("materials/late.material.json");
    const j::Value* warnings = late != nullptr && late->imported ? late->metadata.find("warnings") : nullptr;
    JAGE_CHECK(warnings != nullptr && warnings->type() == j::Type::Array && warnings->as_array().size() == 7);
    project.write("materials/late.material.json", known);
    project.write("materials/typo.material.json", known);
    JAGE_CHECK(project.scan().empty());
}

JAGE_TEST(materials, lit_recognises_the_mask_and_names_a_misspelling_once) {
    const Project project("lit-mask");
    project.write("materials/edge.material.json", lit(R"("_AlphaClip":true,"_AlphaToMask":1.0,"_AlphaToMsk":true)", ""));
    const auto said = project.scan();
    JAGE_CHECK(said.size() == 1 && said.front().find("_AlphaToMsk") != std::string::npos && said.front().find("_AlphaToMask") != std::string::npos);
    for (const char* mask : {"true", "1.0", "false", "0"}) {
        j::Value doc;
        j::ParseError why;
        JAGE_CHECK(j::parse(lit(std::string(R"("_AlphaClip":true,"_Smoothness":0.25,"_AlphaToMask":)") + mask, ""), doc, why));
        rn::MaterialAsset a;
        std::string error;
        JAGE_CHECK(a.from_json(doc, error));
        JAGE_CHECK(a.surface.smoothness == 0.25f);
        const auto m = a.record();
        const bool enabled = *mask == 't' || *mask == '1';
        JAGE_CHECK(rn::unpack_render_state(m.render_state).alpha_to_coverage == enabled);
        JAGE_CHECK(((m.features & rn::GpuMaterial::kFeatureAlphaToCoverage) != 0) == enabled);
        a.surface.surface = rn::SurfaceType::Transparent;
        JAGE_CHECK(!rn::unpack_render_state(a.record().render_state).alpha_to_coverage);
        a.surface.surface = rn::SurfaceType::Opaque;
        a.surface.alpha_clip = false;
        JAGE_CHECK(!rn::unpack_render_state(a.record().render_state).alpha_to_coverage);
    }
}

JAGE_TEST(materials, a_sky_typo_names_the_allowed_properties_and_textures_once) {
    const Project project("sky-fields");
    project.write("materials/dawn.skybox.json", R"({"format":"jage-material","version":1,"shader":"JAGE/PanoramaSky","properties":{"_Exposure":2},"textures":{"panorama":""}})");
    const auto said = project.scan();
    JAGE_CHECK(said.size() == 1 && said.front().find("_Exposure") != std::string::npos && said.front().find("tint exposure") != std::string::npos &&
               said.front().find("rotation layout span mirror_back stereo") != std::string::npos && said.front().find("textures: panorama") != std::string::npos);
}

JAGE_TEST(materials, a_name_many_layers_hold_and_the_names_of_another_shader_take_one_line) {
    j::Value doc;
    j::ParseError error;
    JAGE_CHECK(j::parse(R"({"format":"jage-material","version":2,"shader":"TerrainLit","properties":{"layers":[{"m_Metalic":1},{"m_Metalic":1},{"m_Metallic":1}]},"textures":{"_Splat0":"","_Splt2":"","_Control":"","_Control1":"","_Control0":"","_Mask12":""}})", doc, error));
    std::vector<std::string> said = rn::material_name_issues(doc, {});
    for (const std::string& s : said) std::printf("    %s\n", s.c_str());
    JAGE_CHECK(said == (std::vector<std::string>{"unknown property \"m_Metalic\" of shader TerrainLit, ignored: the closest known name is \"m_Metallic\"",
                                                 "unknown texture slot \"_Splt2\" of shader TerrainLit, ignored: the closest known name is \"_Splat2\"",
                                                 "unknown texture slot \"_Control0\" of shader TerrainLit, ignored: the closest known name is \"_Control\""}));
    // a change of the shader keeps what the material held
    rn::MaterialAsset material;
    material.shader = "Lit";
    doc = material.to_json();
    doc.set("shader", j::Value("ParticlesLit"));
    doc.set("textures", j::Value(j::Object{{"_OcclusionMap", j::Value("a.png")}}));
    said = rn::material_name_issues(doc, {});
    for (const std::string& s : said) std::printf("    %s\n", s.c_str());
    JAGE_CHECK(!said.empty() && said.back().starts_with("names of other shaders, ignored by shader ParticlesLit: ") && said.back().find("\"_OcclusionStrength\" (Lit)") != std::string::npos);
}

JAGE_TEST(materials, a_graph_material_is_read_against_its_graph) {
    const Project project("material-names-graph");
    project.write("shaders/tint.shadergraph.json", kGraph);
    project.write("materials/known.material.json", of_graph(R"("_Tint":[1,1,1,1],"_Map_ST":[1,1,0,0],"_Surface":"opaque","gi_albedo":0.5,"_StencilRef":1)", R"("_Map":"")"));
    project.write("materials/typo.material.json", of_graph(R"("_Tnt":[1,1,1,1])", R"("_Mop":"")"));
    const std::string at = "materials/typo.material.json: unknown ", graph = " of shader graph shaders/tint.shadergraph.json, ignored: the closest known name is ";
    JAGE_CHECK(project.scan() == (std::vector<std::string>{at + "property \"_Tnt\"" + graph + "\"_Tint\"", at + "texture slot \"_Mop\"" + graph + "\"_Map\""}));
    // the graph learns the names: its materials are read again, the one that knew them before is wrong now
    std::string changed(kGraph);
    for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{"_Tint", "_Tnt"}, {"_Map", "_Mop"}}) changed.replace(changed.find(from), from.size(), to);
    project.write("shaders/tint.shadergraph.json", changed);
    const std::vector<std::string> now = project.scan();
    JAGE_CHECK(now.size() == 3 && std::all_of(now.begin(), now.end(), [](const std::string& s) { return s.starts_with("materials/known.material.json: unknown "); }));
    // without its graph a material gives that message alone
    JAGE_CHECK(p::remove_file(project.file("shaders/tint.shadergraph.json")));
    const std::vector<std::string> gone = project.scan();
    std::size_t materials = 0;
    for (const std::string& s : gone) if (s.starts_with("materials/")) { ++materials; JAGE_CHECK(s.find(": shader graph shaders/tint.shadergraph.json did not load") != std::string::npos); }
    JAGE_CHECK(materials == 2);
}

JAGE_TEST(materials, no_shader_reports_a_name_the_engine_writes) {
    for (const std::string_view shader : rn::material_shaders()) {
        rn::MaterialAsset m;
        m.shader = std::string(shader);
        m.skybox.shader = m.shader;
        for (const rn::SkyValue& v : rn::kSkyValues) if (m.family() == rn::MaterialFamily::Skybox && rn::sky_value_in(v, shader)) { if (v.color) m.skybox.colors[std::string(v.name)] = v.fallback; else m.skybox.floats[std::string(v.name)] = v.fallback[0]; }
        m.terrain.layers.resize(5);
        m.surface.skin = m.particle.six_way = true;
        j::Value doc = m.family() == rn::MaterialFamily::Skybox ? m.skybox.to_json() : m.to_json();
        j::Object textures;
        for (const std::string& slot : m.texture_slots()) textures.emplace_back(slot, j::Value(""));
        if (m.family() == rn::MaterialFamily::Terrain) for (const char* control : {"_Control", "_Control1"}) textures.emplace_back(control, j::Value(""));
        doc.set("textures", j::Value(std::move(textures)));
        const std::vector<std::string> said = rn::material_name_issues(doc, {});
        for (const std::string& s : said) std::printf("    %s: %s\n", m.shader.c_str(), s.c_str());
        JAGE_CHECK(said.empty());
    }
    // a JSON file of another tool that shares the name is no material of ours
    j::Value foreign;
    j::ParseError error;
    JAGE_CHECK(j::parse(R"({"shader":"Lit","properties":{"_Bogus":1}})", foreign, error) && rn::material_name_issues(foreign, {}).empty());
}

JAGE_TEST(materials, the_reference_lists_every_slot_the_binder_reads) {
    std::string page;
    for (const auto& section : jage::core::docs_sections()) if (section.file == "materials.md") section.fn(page);
    std::size_t rows = 0;
    const auto line_with = [&](const std::string& start) {
        const std::size_t from = page.find("\n" + start);
        return from == std::string::npos ? std::string() : page.substr(from + 1, page.find('\n', from + 1) - from - 1);
    };
    for (const std::string_view shader : rn::material_shaders()) {
        const std::string row = line_with("| `" + std::string(shader) + "` |");
        JAGE_CHECK(!row.empty());
        rn::MaterialAsset m;
        m.shader = std::string(shader);
        m.terrain.layers.resize(2);
        for (const std::string& key : m.texture_slots()) {
            const rn::MaterialTextureSlot* slot = rn::find_texture_slot(m.family(), key);
            JAGE_CHECK(slot != nullptr);
            if (slot == nullptr) continue;
            // the shader's row names it when its picture shows it, and the family's table says what it holds
            if (rn::slot_shows_in(*slot, shader)) JAGE_CHECK(row.find("`" + key + "`") != std::string::npos);
            const std::string line = "`" + key + "`";
            JAGE_CHECK(page.find(line) != std::string::npos && page.find(std::string(slot->holds) + " | " + std::string(slot->channels) + " | " + (slot->srgb ? "sRGB" : "linear") + " | " + std::string(slot->without)) != std::string::npos);
            ++rows;
        }
    }
    for (const rn::MaterialTextureSlot& s : rn::kMaterialTextureSlots) JAGE_CHECK(!s.holds.empty() && !s.channels.empty() && !s.without.empty() && !s.shaders[0].empty());
    std::printf("    %zu slots of %zu shaders\n", rows, rn::material_shaders().size());
}
