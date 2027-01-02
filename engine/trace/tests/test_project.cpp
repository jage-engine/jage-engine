#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/trace/scene_of_project.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace t = jage::trace;

namespace {
jage::core::json::Value parsed(const std::string& text) {
    jage::core::json::Value v;
    jage::core::json::ParseError error;
    JAGE_CHECK(jage::core::json::parse(text, v, error));
    return v;
}
}  // namespace

// Slabs over the ground at x = 0, 10, 20 and so on, each of another material: the sky straight up is what the material lets through.
JAGE_TEST(project, a_scene_is_read_with_its_holes_its_glass_and_its_bodies) {
    jage::renderer::link_renderer_components();
    sc::link_builtin_components();
    const jage::jobs::ScopedStart pool(3);
    const jage::test::TempDir tmp("trace-project", false);
    const std::string& dir = tmp.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "trace", error));
    for (const char* d : {"assets/models", "assets/materials"}) JAGE_CHECK(p::create_directories(p::join(dir, d)));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(dir, std::string("assets/models/") + f), bytes));
    }
    for (const auto& [name, properties] : {std::pair{"solid", R"("_BaseColor": [1, 1, 1, 1])"}, std::pair{"leaf", R"("_BaseColor": [1, 1, 1, 0.3], "_AlphaClip": true, "_Cutoff": 0.5)"},
                                           std::pair{"kept", R"("_BaseColor": [1, 1, 1, 0.7], "_AlphaClip": true, "_Cutoff": 0.5)"}, std::pair{"pane", R"("_BaseColor": [1, 1, 1, 0.25], "_Surface": "transparent")"}})
        JAGE_CHECK(p::write_text(p::join(dir, std::string("assets/materials/") + name + ".material.json"), std::string(R"({"format": "jage-material", "version": 2, "name": ")") + name + R"(", "shader": "Lit", "properties": {)" + properties + "}}\n"));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    std::string mesh;
    std::array<std::string, 4> materials;
    for (const a::AssetRecord& r : db.records()) {
        for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh = sub.id.str();
        constexpr std::array<const char*, 4> kNames{"solid", "leaf", "kept", "pane"};
        for (std::size_t i = 0; i < 4; ++i) if (r.path == std::string("materials/") + kNames[i] + ".material.json") materials[i] = r.id.str();
    }
    JAGE_CHECK(!mesh.empty());
    sc::Document doc;
    const auto slab = [&](const char* name, double x, const std::string& components) {
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = parsed("{ \"position\": [" + std::to_string(x) + ", 5, 0], \"scale\": [4, 1, 4] }");
        const jage::core::json::Value read = parsed(components);
        for (const auto& [key, value] : read.as_object()) e.components[key] = value;
    };
    const auto renderer = [&](std::size_t material, const std::string& more) { return "{ \"MeshRenderer\": { \"mesh\": \"" + mesh + "\", \"material\": \"" + materials[material] + "\"" + more + " } }"; };
    for (std::size_t i = 0; i < 4; ++i) slab("slab", 10.0 * static_cast<double>(i), renderer(i, ", \"is_static\": true"));
    slab("moves", 40, renderer(0, ""));
    slab("shadowless", 50, renderer(0, ", \"is_static\": true, \"shadow_casting_mode\": \"Off\""));
    slab("body", 60, R"({ "CsgBody": {} })");
    for (const bool all : {false, true}) {
        t::ProjectScene scene;
        const bool ok = scene.read(db, doc, all, error);
        if (!ok) std::printf("%s\n", error.c_str());
        JAGE_CHECK(ok);
        const std::array<float, 7> want{0, 1, 0, 0.75f, all ? 0.0f : 1.0f, 1, 0};
        for (std::size_t i = 0; i < want.size(); ++i) {
            const float got = scene.scene().passes({10.0 * static_cast<double>(i) + 0.1, 0, 0.15}, {0, 1, 0}, 100)[1];
            if (std::fabs(got - want[i]) > 1e-6f) std::printf("slab %zu lets %.3f through, not %.3f\n", i, static_cast<double>(got), static_cast<double>(want[i]));
            JAGE_CHECK(std::fabs(got - want[i]) < 1e-6f);
        }
        JAGE_CHECK(scene.reading().moving == (all ? 0u : 1u) && scene.reading().cutouts == 2 && scene.reading().glass == 1);
    }
}
