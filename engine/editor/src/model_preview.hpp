// source: own, manual 14 "Project windows"
#pragma once
#include "editor_code.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/renderer/components.hpp"

namespace jage::editor {

struct ModelPreview {
    ViewInfo info;
    renderer::MeshRenderer model;
    double yaw = 25, pitch = 12;
    bool enabled = true;

    void orbit(double horizontal, double elevation);
    void describe(core::json::Value& out) const;
};

void bind_previews(Session& s, EditorCode::Window& window, core::json::Value& tree);
void place_preview(ui::Element& image, const std::shared_ptr<ModelPreview>& preview, const core::json::Value& node);

}  // namespace jage::editor
