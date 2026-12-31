#pragma once
// A game of cameras and meshes alone: its census asks no water, weather or particle pipelines (the water's alone take 5 GB on a software device).
#include "jage/renderer/renderer.hpp"

inline jage::renderer::ShaderCensus mesh_census() {
    jage::renderer::ShaderCensus census;
    census.content_known = true;
    census.content_components = {"Camera", "MeshRenderer"};
    return census;
}
