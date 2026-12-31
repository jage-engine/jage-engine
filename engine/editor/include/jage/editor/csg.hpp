#pragma once
#include <array>
#include <cstdint>
#include <set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/session.hpp"

// The editor's greybox preview (manual 34, "Greybox brushes"): every combine of the shown document rebuilt on the job system
// when its tree changes, the previous result kept until the new one is ready, and the brush outlines the viewport draws.
namespace jage::renderer { class Renderer; struct RenderSettings; enum class BindReads : std::uint8_t; }

namespace jage::editor {

struct CsgPreviewCombine {
    scene::LocalId combine;
    csg::Mesh mesh;                    // in the combine's frame
    csg::Mat4d world;
    std::uint64_t tree_hash = 0;       // the tree the mesh was built from
    bool building = false;             // a newer tree is on the job system
};
struct CsgPreviewBrush {
    scene::LocalId brush;
    csg::CsgBrushOp operation = csg::CsgBrushOp::Add;
    std::vector<std::array<csg::Vec3d, 2>> edges;  // feature edges in world space
};
struct CsgPreview {
    std::vector<CsgPreviewCombine> combines;
    std::vector<CsgPreviewBrush> brushes;
    double grid = 0.25;                // the viewport's snap step for brush moves and sizes (csg.snap sets it)
};

// One pass: starts rebuilds for changed trees, takes finished ones; `wait` finishes them; without `meshes` the brush outlines alone
// (the scene view's renderer draws the combines). True when the preview changed.
bool csg_preview_update(Session& s, bool wait = false, bool meshes = true);
[[nodiscard]] CsgPreview& csg_preview(Session& s JAGE_LIFETIMEBOUND);
// The slot materials a view's renderer was asked to bind, each once per state of the asset index.
struct GreyboxBinding { std::uint64_t assets = 0; std::set<std::uint64_t> tried; };
// Without a streamer: binds the slot materials of the world's combines, which no document binding collects, `scenes` as the scenes' assets.
void bind_greybox_materials(Session& s, renderer::Renderer& r, ecs::World& world, const renderer::RenderSettings* settings, bool scenes, GreyboxBinding& binding);
// The world-space vertices of every brush of `combine` but `except`: the targets of vertex snapping.
[[nodiscard]] std::vector<csg::Vec3d> csg_snap_targets(Session& s, scene::LocalId combine, scene::LocalId except);

}  // namespace jage::editor
