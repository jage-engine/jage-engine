#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "material_variants.hpp"
#include "jage/assets/assets.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace s = jage::scene;
namespace sg = jage::shadergraph;

namespace {

j::Value parse_json(std::string_view text) {
    j::Value v;
    j::ParseError pe;
    JAGE_CHECK(j::parse(text, v, pe));
    return v;
}

std::string make_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(p::join(root, "csharp")));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"),
                             "{\"platform\": \"" + b::host_platform() +
                                 "\", \"graphics\": \"none\", \"commit\": \"" + b::engine_commit_name() +
                                 "\", \"version\": \"" + b::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player"), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(root, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    return root;
}

void write_project_settings(const std::string& root, const std::string& build_json) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text));
    j::Value doc = parse_json(text);
    j::Value* settings = doc.find("settings");
    if (settings == nullptr || settings->type() != j::Type::Object) {
        doc.set("settings", j::Value(j::Object{}));
        settings = doc.find("settings");
    }
    settings->set("build", parse_json(build_json));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(doc) + "\n"));
}

void scan_assets(const std::string& root) {
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
}

sg::Graph make_keyword_graph(sg::KeywordDefinition def) {
    sg::Graph g;
    g.name = "VariantTest";
    g.target.material = sg::TargetMaterial::Lit;
    sg::Keyword wet;
    wet.id = "kw_wet";
    wet.name = "Wet";
    wet.reference = "_WET_ON";
    wet.kind = sg::KeywordKind::Boolean;
    wet.definition = def;
    wet.scope = sg::KeywordScope::Local;
    wet.value = 0;
    g.keywords.push_back(std::move(wet));

    sg::Keyword mode;
    mode.id = "kw_mode";
    mode.name = "Mode";
    mode.reference = "_MODE";
    mode.kind = sg::KeywordKind::Enum;
    mode.definition = def;
    mode.scope = sg::KeywordScope::Local;
    mode.entries = {{0, "Dry", "DRY"}, {1, "Rain", "RAIN"}, {2, "Snow", "SNOW"}};
    mode.value = 0;
    g.keywords.push_back(std::move(mode));
    return g;
}

void write_scene_material_ref(const s::Project& proj, std::string_view scene_name, std::string_view entity_name,
                              std::string_view material_id) {
    s::Document doc;
    doc.set_name(scene_name);
    s::Entity& e = doc.create(entity_name, s::LocalId{});
    e.components["Transform"] = j::Value(j::Object{});
    j::Object mr;
    mr.emplace_back("material", j::Value(std::string(material_id)));
    e.components["MeshRenderer"] = j::Value(std::move(mr));
    std::vector<s::Issue> issues;
    std::string error;
    JAGE_CHECK(proj.save_document(scene_name, doc, issues, error) && issues.empty());
}

}  // namespace

JAGE_TEST(material_variants, repeated_census_keywords_deduplicate_for_plain_and_graph_materials) {
    jage::test::TempDir td("mat-variants-dedup");
    const std::string root = p::join(td.path(), "proj");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "DedupTest", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/graphs")));

    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/hero.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Hero",
        "shader": "Lit"
    })"));

    const sg::Graph graph = make_keyword_graph(sg::KeywordDefinition::ShaderFeature);
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/graphs/surface.shadergraph.json"), graph, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/surface.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Surface",
        "shader": "ShaderGraph",
        "graph": "graphs/surface.shadergraph.json",
        "properties": {}
    })"));

    // Duplicate sets, reordered keywords, default-off overrides and inapplicable keywords must deduplicate.
    write_project_settings(root, R"({
        "shader_census": {
            "keywords": [
                ["_ALPHATEST_ON"],
                ["_ALPHATEST_ON"],
                ["!_ALPHATEST_ON"],
                ["_CLEARCOAT"],
                ["_SOFTPARTICLES_ON"],
                ["_WET_ON"],
                ["_WET_ON"],
                ["_MODE_RAIN"],
                ["_MODE_DRY"]
            ]
        }
    })");
    scan_assets(root);

    b::MaterialVariantReport rep;
    JAGE_CHECK(b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(rep.max_variants_per_material == 0);
    JAGE_CHECK(rep.warnings.empty());
    JAGE_CHECK(rep.materials.size() == 2);
    // hero: base, _ALPHATEST_ON, _CLEARCOAT -> 3 distinct; surface: base, _WET_ON, _MODE=RAIN -> 3 distinct.
    JAGE_CHECK(rep.materials[0].material == "assets/materials/hero.material.json" && rep.materials[0].shader == "Lit" && rep.materials[0].variants == 3);
    JAGE_CHECK(rep.materials[1].material == "assets/materials/surface.material.json" && rep.materials[1].shader == "ShaderGraph" && rep.materials[1].variants == 3);
    JAGE_CHECK(rep.total_variants == 6);
}

JAGE_TEST(material_variants, exact_limit_build_succeeds_and_exposes_counts_in_report_and_cli) {
    jage::test::TempDir td("mat-variants-exact");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out_api = p::join(td.path(), "out-api");
    const std::string out_cli = p::join(td.path(), "out-cli");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "ExactLimit", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));

    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/hero.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Hero",
        "shader": "Lit"
    })"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/smoke.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Smoke",
        "shader": "ParticlesLit"
    })"));
    // Lit honours _ALPHATEST_ON and _CLEARCOAT (3 variants); ParticlesLit honours _ALPHATEST_ON only (2 variants).
    write_project_settings(root, R"({
        "max_variants_per_material": 3,
        "shader_census": {
            "keywords": [
                ["_ALPHATEST_ON"],
                ["_CLEARCOAT"],
                ["_ALPHATEST_ON"]
            ]
        }
    })");
    scan_assets(root);

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out_api;
    o.runtime = runtime;
    b::BuildResult r;
    const bool built = b::build_project(o, r, error);
    if (!built) std::printf("exact-limit build failed: %s\n", error.c_str());
    JAGE_CHECK(built);
    JAGE_CHECK(p::exists(p::join(r.layout, "manifest.json")));
    JAGE_CHECK(r.max_variants_per_material == 3);
    JAGE_CHECK(r.total_material_variants == 5);
    JAGE_CHECK(r.material_variants.size() == 2);
    JAGE_CHECK(r.material_variants[0].material == "assets/materials/hero.material.json" && r.material_variants[0].variants == 3);
    JAGE_CHECK(r.material_variants[1].material == "assets/materials/smoke.material.json" && r.material_variants[1].variants == 2);

    p::ProcessResult pr;
    const std::string_view build_args[] = {"build", root, "--platform", o.platform, "--out", out_cli, "--runtime", runtime, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, build_args, pr, 0));
    const j::Value doc = parse_json(pr.stdout_text);
    const j::Value* shaders = doc.find("shaders");
    JAGE_CHECK(shaders != nullptr && shaders->type() == j::Type::Object);
    if (shaders != nullptr) {
        const j::Value* limit = shaders->find("max_variants_per_material");
        const j::Value* total = shaders->find("material_variants_total");
        const j::Value* list = shaders->find("material_variants");
        JAGE_CHECK(limit != nullptr && limit->as_int() == 3);
        JAGE_CHECK(total != nullptr && total->as_int() == 5);
        JAGE_CHECK(list != nullptr && list->type() == j::Type::Array && list->as_array().size() == 2);
        if (list != nullptr && list->as_array().size() == 2) {
            JAGE_CHECK(list->as_array()[0].find("material")->as_string() == "assets/materials/hero.material.json");
            JAGE_CHECK(list->as_array()[0].find("variants")->as_int() == 3);
            JAGE_CHECK(list->as_array()[1].find("material")->as_string() == "assets/materials/smoke.material.json");
            JAGE_CHECK(list->as_array()[1].find("variants")->as_int() == 2);
        }
    }

    p::ProcessResult vpr;
    const std::string_view var_args[] = {"build", "variants", root, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, var_args, vpr, 0));
    const j::Value vdoc = parse_json(vpr.stdout_text);
    JAGE_CHECK(vdoc.find("within_limit") != nullptr && vdoc.find("within_limit")->as_bool());
    JAGE_CHECK(vdoc.find("max_variants_per_material") != nullptr && vdoc.find("max_variants_per_material")->as_int() == 3);
    JAGE_CHECK(vdoc.find("total_variants") != nullptr && vdoc.find("total_variants")->as_int() == 5);
    JAGE_CHECK(vdoc.find("materials") != nullptr && vdoc.find("materials")->as_array().size() == 2);
}

JAGE_TEST(material_variants, one_over_limit_fails_before_packaging_naming_material_and_counts) {
    jage::test::TempDir td("mat-variants-over");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out_api = p::join(td.path(), "out-over-api");
    const std::string out_cli = p::join(td.path(), "out-over-cli");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "OverLimit", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));

    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/hero.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Hero",
        "shader": "Lit"
    })"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/smoke.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Smoke",
        "shader": "ParticlesLit"
    })"));
    // hero gets 4 variants (base, _ALPHATEST_ON, _CLEARCOAT, both) against limit 3; smoke gets 2.
    write_project_settings(root, R"({
        "max_variants_per_material": 3,
        "shader_census": {
            "keywords": [
                ["_ALPHATEST_ON"],
                ["_CLEARCOAT"],
                ["_ALPHATEST_ON", "_CLEARCOAT"]
            ]
        }
    })");
    scan_assets(root);

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out_api;
    o.runtime = runtime;
    b::BuildResult r;
    const bool built = b::build_project(o, r, error);
    JAGE_CHECK(!built);
    JAGE_CHECK(error.find("assets/materials/hero.material.json") != std::string::npos);
    JAGE_CHECK(error.find("4 variants") != std::string::npos);
    JAGE_CHECK(error.find("limit 3") != std::string::npos);
    JAGE_CHECK(error.find("total 6") != std::string::npos);
    // Must fail before packaging: no output directory, no manifest, no packs.
    JAGE_CHECK(!p::exists(out_api));
    JAGE_CHECK(r.packs.empty() && r.files.empty());
    JAGE_CHECK(r.max_variants_per_material == 3 && r.total_material_variants == 6);

    p::ProcessResult bpr;
    const std::string_view build_args[] = {"build", root, "--platform", o.platform, "--out", out_cli, "--runtime", runtime};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, build_args, bpr, 1));
    JAGE_CHECK(bpr.stdout_text.find("assets/materials/hero.material.json") != std::string::npos);
    JAGE_CHECK(bpr.stdout_text.find("4 variants") != std::string::npos);
    JAGE_CHECK(bpr.stdout_text.find("limit 3") != std::string::npos);
    JAGE_CHECK(!p::exists(out_cli));

    p::ProcessResult vpr;
    const std::string_view var_args[] = {"build", "variants", root, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, var_args, vpr, 1));
    const j::Value vdoc = parse_json(vpr.stdout_text);
    JAGE_CHECK(vdoc.find("within_limit") != nullptr && !vdoc.find("within_limit")->as_bool());
    JAGE_CHECK(vdoc.find("total_variants") != nullptr && vdoc.find("total_variants")->as_int() == 6);
    JAGE_CHECK(vdoc.find("error") != nullptr && vdoc.find("error")->as_string().find("assets/materials/hero.material.json") != std::string::npos);
}

JAGE_TEST(material_variants, policy_validation_and_shadergraph_multi_compile_enforcement) {
    std::uint64_t limit = 99;
    std::string error;
    JAGE_CHECK(b::detail::parse_max_variants_per_material(nullptr, limit, error) && limit == 0);
    const j::Value zero = parse_json(R"({"max_variants_per_material": 0})");
    JAGE_CHECK(!b::detail::parse_max_variants_per_material(&zero, limit, error) && error.find("build.max_variants_per_material") != std::string::npos);
    const j::Value str = parse_json(R"({"max_variants_per_material": "8"})");
    JAGE_CHECK(!b::detail::parse_max_variants_per_material(&str, limit, error));

    jage::test::TempDir td("mat-variants-mc");
    const std::string root = p::join(td.path(), "proj");
    JAGE_CHECK(s::Project::create(root, "GraphMC", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/graphs")));

    // 2 (bool) * 3 (enum) = 6 multi_compile combinations: passes limit 6, fails limit 5.
    const sg::Graph graph = make_keyword_graph(sg::KeywordDefinition::MultiCompile);
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/graphs/mc.shadergraph.json"), graph, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/mc.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "MC",
        "shader": "ShaderGraph",
        "graph": "graphs/mc.shadergraph.json",
        "properties": {}
    })"));
    write_project_settings(root, R"({"max_variants_per_material": 6})");
    scan_assets(root);

    b::MaterialVariantReport rep;
    JAGE_CHECK(b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(rep.materials.size() == 1 && rep.materials[0].variants == 6 && rep.total_variants == 6);

    write_project_settings(root, R"({"max_variants_per_material": 5})");
    error.clear();
    JAGE_CHECK(!b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(error.find("assets/materials/mc.material.json") != std::string::npos && error.find("6 variants") != std::string::npos && error.find("limit 5") != std::string::npos);
}

JAGE_TEST(material_variants, no_default_limit_allows_large_multi_compile_graph) {
    jage::test::TempDir td("mat-variants-no-default-limit");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out_dir = p::join(td.path(), "out");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "NoDefaultLimit", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/graphs")));

    sg::Graph g;
    g.name = "SevenBooleans";
    g.target.material = sg::TargetMaterial::Lit;
    for (int i = 0; i < 7; ++i) {
        sg::Keyword kw;
        kw.id = "kw_" + std::to_string(i);
        kw.name = "Flag" + std::to_string(i);
        kw.reference = "_FLAG_" + std::to_string(i);
        kw.kind = sg::KeywordKind::Boolean;
        kw.definition = sg::KeywordDefinition::MultiCompile;
        kw.scope = sg::KeywordScope::Local;
        kw.value = 0;
        g.keywords.push_back(std::move(kw));
    }
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/graphs/seven.shadergraph.json"), g, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/seven.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Seven",
        "shader": "ShaderGraph",
        "graph": "graphs/seven.shadergraph.json",
        "properties": {}
    })"));
    scan_assets(root);

    b::MaterialVariantReport rep;
    JAGE_CHECK(b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(rep.max_variants_per_material == 0);
    JAGE_CHECK(rep.materials.size() == 1 && rep.materials[0].variants == 128 && rep.total_variants == 128);

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out_dir;
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(b::build_project(o, r, error));
    JAGE_CHECK(r.max_variants_per_material == 0 && r.total_material_variants == 128);
}

JAGE_TEST(material_variants, unreadable_or_malformed_material_emits_warning) {
    jage::test::TempDir td("mat-variants-malformed");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out_dir = p::join(td.path(), "out");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "MalformedMat", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));

    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/good.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Good",
        "shader": "Lit"
    })"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/broken.material.json"), "{ not valid json"));
    scan_assets(root);

    b::MaterialVariantReport rep;
    JAGE_CHECK(b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(rep.materials.size() == 1 && rep.materials[0].material == "assets/materials/good.material.json");
    const bool warned_inspect = std::ranges::any_of(rep.warnings, [](const std::string& w) {
        return w.find("assets/materials/broken.material.json") != std::string::npos;
    });
    JAGE_CHECK(warned_inspect);

    p::ProcessResult vpr;
    const std::string_view var_args[] = {"build", "variants", root, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, var_args, vpr, 0));
    const j::Value vdoc = parse_json(vpr.stdout_text);
    const j::Value* warr = vdoc.find("warnings");
    JAGE_CHECK(warr != nullptr && warr->type() == j::Type::Array && !warr->as_array().empty());
    if (warr != nullptr && warr->type() == j::Type::Array) {
        const bool warned_cli = std::ranges::any_of(warr->as_array(), [](const j::Value& w) {
            return w.type() == j::Type::String && w.as_string().find("assets/materials/broken.material.json") != std::string::npos;
        });
        JAGE_CHECK(warned_cli);
    }

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out_dir;
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(b::build_project(o, r, error));
    const bool warned_build = std::ranges::any_of(r.warnings, [](const std::string& w) {
        return w.find("assets/materials/broken.material.json") != std::string::npos;
    });
    JAGE_CHECK(warned_build);
}

JAGE_TEST(material_variants, inspect_and_build_count_same_shipped_materials_excluding_dev_only) {
    jage::renderer::link_renderer_components();
    jage::test::TempDir td("mat-variants-dev-parity");
    const std::string root = p::join(td.path(), "proj");
    const std::string runtime = make_runtime(p::join(td.path(), "runtime"));
    const std::string out_dir = p::join(td.path(), "out");
    std::string error;
    JAGE_CHECK(s::Project::create(root, "DevParity", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));

    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/shipped.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "Shipped",
        "shader": "Lit"
    })"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/dev_only.material.json"), R"({
        "format": "jage-material",
        "version": 2,
        "name": "DevOnly",
        "shader": "Lit"
    })"));
    scan_assets(root);

    std::string shipped_id, dev_id;
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        const auto srec = db.find_path("materials/shipped.material.json");
        const auto drec = db.find_path("materials/dev_only.material.json");
        JAGE_CHECK(srec != nullptr && drec != nullptr);
        if (srec != nullptr) shipped_id = srec->id.str();
        if (drec != nullptr) dev_id = drec->id.str();
    }

    s::Project proj;
    JAGE_CHECK(proj.open(root, error));
    write_scene_material_ref(proj, "main", "MainObj", shipped_id);
    JAGE_CHECK(proj.add_document("greybox", "scene", false, false, &error));
    for (s::DocumentEntry& d : proj.documents()) {
        if (d.name == "greybox") {
            d.ship = false;
            d.ship_development = true;
        }
    }
    JAGE_CHECK(proj.save(error));
    write_scene_material_ref(proj, "greybox", "GreyboxObj", dev_id);

    b::MaterialVariantReport rep;
    JAGE_CHECK(b::inspect_material_variants(root, rep, error, true));
    JAGE_CHECK(rep.materials.size() == 1);
    JAGE_CHECK(rep.materials[0].material == "assets/materials/shipped.material.json");
    JAGE_CHECK(rep.total_variants == 1);

    b::BuildOptions o;
    o.project = root;
    o.platform = b::host_platform();
    o.out = out_dir;
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(b::build_project(o, r, error));
    JAGE_CHECK(r.material_variants.size() == rep.materials.size());
    JAGE_CHECK(r.total_material_variants == rep.total_variants);
    JAGE_CHECK(r.material_variants.size() == 1 && r.material_variants[0].material == "assets/materials/shipped.material.json");
}
