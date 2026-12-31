// source: own, manual 15 "Stand-in surfaces"
#include "jage/renderer/stand_in_requests.hpp"

#include <source_location>
#include <string>

#include "jage/platform/file.hpp"

namespace jage::renderer {

namespace {
using shaders::Stage;

struct Requests {
    shaders::Target target;
    std::string site;
    std::string rhi = platform::join(shaders::engine_library_path(), "rhi"), renderer = platform::join(shaders::engine_library_path(), "renderer");
    std::vector<shaders::CompileRequest> out{};
    void add(const char* file, const char* entry, Stage stage, std::string_view define = {}) {
        shaders::CompileRequest req;
        req.site = site;
        req.source_path = platform::join(renderer, file);
        req.search_paths = {rhi, renderer};
        req.entry = entry;
        req.stage = stage;
        req.target = target;
        if (!define.empty()) req.defines.emplace_back(define);
        out.push_back(std::move(req));
    }
};
}  // namespace

std::vector<shaders::CompileRequest> plain_water_requests(shaders::Target target, std::string_view shadow_define) {
    Requests all{.target = target, .site = shaders::site_of(std::source_location::current())};
    const bool low = shaders::profile_rules(shaders::slots_only(target) ? std::string(shaders::kSlotsProfile) : shaders::default_profile()).low_variant;
    all.add("water.slang", "vsMain", Stage::Vertex);
    for (const std::string_view form : {"", "JAGE_SCENE_LDR=1"}) {
        all.add("water.slang", "fsMain4", Stage::Fragment, form);
        if (shadow_define == "JAGE_SHADOW_PACKED=1") all.out.back().defines.emplace_back(shadow_define);
        if (!low) all.out.back().defines.emplace_back("JAGE_BLENDED=1");
    }
    return std::move(all.out);
}

std::vector<shaders::CompileRequest> stand_in_requests(shaders::Target target, std::string_view shadow_define) {
    struct Surface { const char *file, *vs, *fs, *dn, *shadow_vs, *shadow_fs; };
    static constexpr Surface kSurfaces[] = {{"plain_lit.slang", "vsPlain", "fsPlain", "fsPlainDepthNormals", nullptr, nullptr},
                                            {"plain_lit_terrain.slang", "vsPlainTerrain", "fsPlainTerrain", "fsPlainTerrainDepthNormals", "vsPlainTerrainShadow", "fsPlainTerrainShadow"},
                                            {"plain_lit_plants.slang", "vsPlainPlants", "fsPlainPlants", "fsPlainPlantsDepthNormals", "vsPlainPlantsShadow", "fsPlainPlantsShadow"}};
    Requests all{.target = target, .site = shaders::site_of(std::source_location::current())};
    for (const Surface& s : kSurfaces) {
        all.add(s.file, s.vs, Stage::Vertex);
        for (const std::string_view form : {"", "JAGE_FORWARD_MOTION=1", "JAGE_FORWARD_DEPTH=1", "JAGE_SCENE_LDR=1"}) {
            all.add(s.file, s.fs, Stage::Fragment, form);
            if (shadow_define == "JAGE_SHADOW_PACKED=1") all.out.back().defines.emplace_back(shadow_define);
        }
        for (const std::string_view form : {"", "JAGE_PREPASS_LAYERS=1"}) all.add(s.file, s.dn, Stage::Fragment, form);
        if (s.shadow_vs == nullptr) continue;
        all.add(s.file, s.shadow_vs, Stage::Vertex);
        all.add(s.file, s.shadow_fs, Stage::Fragment, shadow_define);
    }
    for (shaders::CompileRequest& req : plain_water_requests(target, shadow_define)) all.out.push_back(std::move(req));
    return std::move(all.out);
}

}  // namespace jage::renderer
