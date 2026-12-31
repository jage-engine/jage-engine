#pragma once
#include <span>
#include <string_view>

#include "jage/editor/session.hpp"

// What Create offers: objects with the components that make them visible (manual 14, "Creating objects").
namespace jage::editor {

struct CreateKind {
    std::string_view id, title;
    std::string_view group;  // the heading its rows stand under; empty: none
};
[[nodiscard]] std::span<const CreateKind> create_kinds() noexcept;
[[nodiscard]] std::string create_refusal(Session& s, std::string_view kind);  // why one cannot be made now, else empty

// The luminous intensity in candela that lights a white surface 2 m away up to white at `ev100`, to one digit.
[[nodiscard]] double visible_intensity(double ev100) noexcept;
// The EV100 the active scene's frame is exposed for: its main camera's, 15 without one.
[[nodiscard]] double scene_ev100(Session& s);

}  // namespace jage::editor
