// source: own, manual 15 "Test scene and references"
#include "jage/renderer/preview.hpp"

namespace jage::renderer {

constinit core::Registry<PreviewView> preview_views{"preview views", "renderer", [](const PreviewView& view) noexcept { return view.name; }};
constinit core::Registry<PreviewStage> preview_stages{"preview stages", "renderer", [](const PreviewStage& stage) noexcept { return stage.name; }};

RenderSettings preview_settings() {
    RenderSettings s;
    s.metal_quad_guard = true;
    s.width = 320; s.height = 180;
    s.mesh_lod_threshold = 180.0f / 1080.0f;  // the levels of a 1080-line view
    s.shadow_lod_threshold = 0;               // the references cast from the levels the view draws; coarser casters have tests of their own (renderer.shadows)
    s.shadow_atlas = 2048;  // sun levels 1024 and 512
    s.local_shadow_resolution = 256;  // spot and point faces up to 256, the size the references were drawn at
    s.scene_clipmap = SceneClipmapTier::Off;  // the clipmap's own scenes pin it (manual 15, "Scene clipmap scenes")
    s.depth_normals_prepass = false;          // contact shadows and default prepass have their own scenes (manual 15, "Contact shadows")
    s.contact_shadows = ContactShadowsTier::Off;
    s.specular_aa = false;  // the filter has its own scene (manual 15, "Specular anti-aliasing")
    return s;
}
}  // namespace jage::renderer
