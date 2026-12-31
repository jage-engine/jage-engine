// What a Scene view that does not come to rest still waits for, printed where the limit of a wait ended it.
#pragma once
#include <cstdio>
#include <string>

#include "jage/core/json.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"

inline std::string view_waits(jage::editor::Session& s) {
    jage::editor::SceneView& v = jage::editor::scene_view(s);
    if (v.renderer() == nullptr) return "no renderer yet";
    jage::renderer::Renderer& r = *v.renderer();
    const bool clipmap_builds = r.scene_clipmap() != nullptr && r.scene_clipmap()->tier() != jage::renderer::SceneClipmapTier::Off && !r.scene_clipmap()->stats().settled;
    char text[400];
    std::snprintf(text, sizeof text, "%s, %llu frames, %zu shaders, %zu assets, %zu levels, clipmap %s, exposure %.4f of %.4f, index %llu of %llu%s, %llu releases, effects %s; world ", v.stale() ? "stale" : "at rest",
                  static_cast<unsigned long long>(v.stats().renders), static_cast<std::size_t>(r.off_frame_work().unfinished), v.assets_loading(), r.levels_left(), clipmap_builds ? "builds" : "stands",
                  static_cast<double>(r.stats().exposure_ev100), static_cast<double>(r.stats().exposure_target_ev100), static_cast<unsigned long long>(s.assets_written()),
                  static_cast<unsigned long long>(s.assets_revision()), s.writing_assets() ? ", being written" : "", static_cast<unsigned long long>(v.stats().asset_releases), s.reads_changed_effects() ? "read" : "stand");
    return text + jage::core::json::write_line(s.run("world.status").value);
}
