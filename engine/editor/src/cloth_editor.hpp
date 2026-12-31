#pragma once
#include <vector>

#include "jage/editor/panels.hpp"

namespace jage::editor {
void cloth_inspector(Session& s, ui::Element& parent, const scene::Entity& entity);

struct BodySkin {
    std::uint64_t mesh = 0;
    schema::Quat bone_frame{};
};
// The skinned meshes at and below `root`, without the ones that are cloth.
std::vector<BodySkin> body_skins(const scene::Document& doc, const scene::Entity& root);
}
