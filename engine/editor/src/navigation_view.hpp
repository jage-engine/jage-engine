// The navigation view the viewport paints and its link handles (manual 47, "Editor"): navigation_editor_commands.cpp.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/types.hpp"

namespace jage::editor {

// What the view draws in world space: the kept bake's polygons (the played world's meshes in play mode), links and obstacle footprints.
struct NavOverlay {
    struct Polygon {
        std::uint8_t area = 63;
        std::uint32_t first = 0, count = 0;  // corners[first, first + count), a convex fan
    };
    struct Link {
        scene::LocalId id;
        schema::Vec3 start{}, end{};
        bool start_ok = false, end_ok = false;  // a polygon within the profile's snap box
        bool selected = false;
    };
    std::string mesh = "none";  // kept, play or none
    std::vector<schema::Vec3> corners;
    std::vector<Polygon> polygons;
    std::vector<schema::Vec3> tile_lines, edge_lines, wall_lines, open_lines, obstacle_lines;  // two points a segment
    std::vector<Link> links;
    std::uint32_t tiles = 0, obstacles = 0;
};

// None when the view is off (nav.view; a bake the session keeps switches it on). The session owns it: the mesh's part is made again when
// a tile changed, links and obstacles at every call.
[[nodiscard]] const NavOverlay* navigation_overlay(Session& s, const scene::Document& doc);

// An end of a selected NavLink: its entity, which end and where it is in world space.
struct LinkHandle {
    scene::LocalId id;
    bool end = false;
    schema::Vec3 world{};
};
// The handle under a viewport point of a width x height viewport, within `tolerance` points; false while playing or with the view off.
[[nodiscard]] bool pick_link_handle(Session& s, float width, float height, float x, float y, LinkHandle& out, float tolerance = 8);
// Moves the dragged end to the viewport point on the horizontal plane through where it was grabbed; the view draws it there.
void drag_link_handle(Session& s, const LinkHandle& handle, float width, float height, float x, float y);
// Ends the drag in one nav.link.set, refused naming the reason when the end has no polygon within the profile's snap box.
CommandResult end_link_drag(Session& s);

}  // namespace jage::editor
